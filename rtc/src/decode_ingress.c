/* SPDX-License-Identifier: GPL-3.0-only */

#define _POSIX_C_SOURCE 200809L
#include "lume_decode_ingress.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "decode_backend.h"
#include "lume_annexb.h"
#include "lume_hist.h"
#include "lume_rtc_wire.h"

#define INGRESS_SLOTS (LUME_FRAME_POOL_MAX_IN_FLIGHT + 1u) /* pool + the frame being submitted */
#define TS_RING 64u
#define GET_FRAME_MS 20 /* also the IDR retry timer granularity */
#define ERROR_BACKOFF_US 5000u /* after a decoder error; a codec in error state fails at once */

#ifdef LUME_DECODE_INGRESS_TEST_HOOK
/* Test-only seam (never defined in product builds): runs in deliver() between
 * the visibility check and the pool submit. */
void (*lume_decode_ingress_test_hook)(uint64_t seq);
#define TEST_HOOK(seq)                              \
    do {                                            \
        if (lume_decode_ingress_test_hook != NULL) { \
            lume_decode_ingress_test_hook(seq);     \
        }                                           \
    } while (0)
#else
#define TEST_HOOK(seq) ((void)0)
#endif

typedef struct IngressSlot {
    uint64_t seq;
    void* priv;
    bool used;
} IngressSlot;

struct LumeDecodeIngress {
    const LumeDecBackend* be;
    void* dec;
    LumeFramePool* pool;
    uint32_t tile;
    uint32_t codec;
    LumeIdrRequestFn request_idr;
    void* ctx;
    pthread_t thread;
    bool thread_running;
    atomic_bool quit;
    /* Lock order ctl_mu -> mu. ctl_mu makes a visibility change (QoS state +
     * pool pause/resume) atomic with respect to deliver()'s check + submit. */
    pthread_mutex_t ctl_mu;
    pthread_mutex_t mu; /* guards everything below */
    LumeTileQos qos;
    IngressSlot slots[INGRESS_SLOTS];
    uint64_t ts_seq[TS_RING];
    uint64_t ts_val[TS_RING];
    LumeDecodeIngressStats st;
    LumeHist ready;
};

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static const LumeDecBackend* find_backend(const char* name) {
#ifdef LUME_HAVE_MEDIACODEC
    if (name != NULL && strcmp(name, lume_backend_mediacodec.name) == 0) {
        return &lume_backend_mediacodec;
    }
#else
    (void)name;
#endif
    return NULL;
}

static void sleep_us(uint64_t us) {
    struct timespec ts = {(time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L};
    nanosleep(&ts, NULL);
}

/* Pool half of the controller's actions. Caller holds ctl_mu, not mu:
 * pausing the pool runs release_cb synchronously. */
static void apply_pool(LumeDecodeIngress* in, LumeQosActions a) {
    if (a.pause_pool) {
        lume_frame_pool_pause(in->pool, NULL);
    }
    if (a.resume_pool) {
        lume_frame_pool_resume(in->pool);
    }
}

/* Key-frame half: called with no ingress lock held. */
static void apply_idr(LumeDecodeIngress* in, LumeQosActions a) {
    if (a.idr_reason != 0) {
        in->request_idr(in->ctx, in->tile, a.idr_reason, a.idr_attempt);
    }
}

/* Contract 1 release_cb: drops the frame's AHardwareBuffer reference and
 * returns the image to the decoder. Runs on whichever thread retires it.
 * outstanding stays > 0 until the backend release has finished, and its
 * decrement is the last touch of `in`: destroy() waits for outstanding == 0,
 * so it can never close the decoder or free `in` under a release in progress. */
static void ingress_release_cb(void* ctx, uint64_t seq) {
    LumeDecodeIngress* in = ctx;
    void* priv = NULL;
    pthread_mutex_lock(&in->mu);
    for (uint32_t i = 0; i < INGRESS_SLOTS; ++i) {
        if (in->slots[i].used && in->slots[i].seq == seq) {
            priv = in->slots[i].priv;
            in->slots[i].used = false;
            break;
        }
    }
    pthread_mutex_unlock(&in->mu);
    if (priv == NULL) {
        return;
    }
    in->be->release(in->dec, priv);
    pthread_mutex_lock(&in->mu);
    in->st.outstanding--;
    pthread_mutex_unlock(&in->mu);
}

static void deliver(LumeDecodeIngress* in, const LumeDecFrame* f) {
    uint64_t done = mono_us();
    int slot = -1;
    bool dup = false;
    /* ctl_mu is held from the visibility check until the pool has the frame:
     * a focus -> hidden -> focus toggle cannot slip in between and let a
     * pre-hidden frame into the resumed pool. */
    pthread_mutex_lock(&in->ctl_mu);
    pthread_mutex_lock(&in->mu);
    for (uint32_t i = 0; !dup && i < INGRESS_SLOTS; ++i) {
        if (in->slots[i].used && in->slots[i].seq == f->seq) {
            dup = true; /* would alias that frame's release_cb */
        } else if (!in->slots[i].used && slot < 0) {
            slot = (int)i;
        }
    }
    /* Hidden, or decoded from an AU before the gate reopened: never shown. */
    bool wanted = lume_tile_qos_frame_wanted(&in->qos, f->seq);
    if (dup || slot < 0 || !wanted) {
        if (dup || slot < 0) {
            in->st.dropped_invalid++;
        }
        lume_tile_qos_frame_done(&in->qos, false, done);
        pthread_mutex_unlock(&in->mu);
        pthread_mutex_unlock(&in->ctl_mu);
        in->be->release(in->dec, f->priv);
        return;
    }
    in->slots[slot].seq = f->seq;
    in->slots[slot].priv = f->priv;
    in->slots[slot].used = true;
    in->st.outstanding++;
    uint64_t ts = in->ts_seq[f->seq % TS_RING] == f->seq ? in->ts_val[f->seq % TS_RING] : done;
    pthread_mutex_unlock(&in->mu);
    TEST_HOOK(f->seq);

    LumeFrameDescriptor d;
    memset(&d, 0, sizeof d);
    d.tile_id = in->tile;
    d.frame_seq = f->seq;
    d.capture_ts_us = ts;
    d.decode_done_ts_us = done;
    d.width = f->width;
    d.height = f->height;
    d.stride[0] = f->stride[0];
    d.stride[1] = f->stride[1];
    d.offset[0] = f->offset[0];
    d.offset[1] = f->offset[1];
    d.modifier = f->modifier;
    d.format = (LumePixelFormat)f->format;
    d.handle_kind = (LumeHandleKind)f->handle_kind;
    d.native_handle = f->handle_kind == LUME_HANDLE_AHARDWAREBUFFER ? f->native_handle : f->fd;
    d.release_cb = ingress_release_cb;
    d.release_ctx = in;

    /* Not under mu: the pool may call ingress_release_cb (supersede). */
    LumePoolStatus s = lume_frame_pool_submit_direct(in->pool, &d);
    uint64_t now = mono_us();
    pthread_mutex_lock(&in->mu);
    if (s == LUME_POOL_OK) {
        in->st.frames_submitted++;
        lume_hist_add(&in->ready, now > ts ? now - ts : 0);
    } else if (s == LUME_POOL_ERR_FULL) {
        in->st.dropped_full++;
    } else if (s == LUME_POOL_ERR_PAUSED) {
        in->st.dropped_paused++;
    } else {
        in->st.dropped_invalid++;
    }
    /* Only a frame the pool accepted counts as shown (and ends a resume). */
    lume_tile_qos_frame_done(&in->qos, s == LUME_POOL_OK, now);
    pthread_mutex_unlock(&in->mu);
    pthread_mutex_unlock(&in->ctl_mu);
    if (s != LUME_POOL_OK) {
        ingress_release_cb(in, d.frame_seq); /* the pool did not take it */
    }
}

static void* output_main(void* arg) {
    LumeDecodeIngress* in = arg;
    while (!atomic_load(&in->quit)) {
        pthread_mutex_lock(&in->mu);
        LumeQosActions act = lume_tile_qos_poll(&in->qos, mono_us()); /* IDR retries */
        pthread_mutex_unlock(&in->mu);
        apply_idr(in, act);

        LumeDecFrame f;
        memset(&f, 0, sizeof f);
        int r = in->be->get_frame(in->dec, &f, GET_FRAME_MS);
        if (r > 0) {
            deliver(in, &f);
        } else if (r < 0) {
            pthread_mutex_lock(&in->mu);
            act = lume_tile_qos_on_decode_error(&in->qos, mono_us());
            pthread_mutex_unlock(&in->mu);
            apply_idr(in, act);
            sleep_us(ERROR_BACKOFF_US); /* don't spin a core on a codec stuck in error */
        }
    }
    return NULL;
}

int lume_decode_ingress_create(const LumeDecodeIngressConfig* cfg, LumeFramePool* pool, LumeDecodeIngress** out) {
    if (cfg == NULL || pool == NULL || out == NULL || cfg->request_idr == NULL ||
        (cfg->codec != LUME_CODEC_H264 && cfg->codec != LUME_CODEC_H265)) {
        return -EINVAL;
    }
    *out = NULL;
    const LumeDecBackend* be = find_backend(cfg->backend);
    if (be == NULL) {
        return -ENOTSUP;
    }
    LumeDecodeIngress* in = calloc(1, sizeof *in);
    if (in == NULL) {
        return -ENOMEM;
    }
    in->be = be;
    in->pool = pool;
    in->tile = cfg->tile_id;
    in->codec = cfg->codec;
    in->request_idr = cfg->request_idr;
    in->ctx = cfg->ctx;
    LumeDecOpts opts = {cfg->codec, cfg->width, cfg->height, 0, cfg->max_width, cfg->max_height};
    int rc = be->open(&opts, &in->dec);
    if (rc != 0) {
        free(in);
        return rc;
    }
    pthread_mutex_init(&in->ctl_mu, NULL);
    pthread_mutex_init(&in->mu, NULL);
    atomic_init(&in->quit, false);
    LumeQosActions act = lume_tile_qos_init(&in->qos, cfg->initial, mono_us());
    apply_pool(in, act); /* hidden: pause the pool before any frame can arrive */
    rc = pthread_create(&in->thread, NULL, output_main, in);
    if (rc != 0) {
        be->close(in->dec);
        pthread_mutex_destroy(&in->mu);
        pthread_mutex_destroy(&in->ctl_mu);
        free(in);
        return -rc;
    }
    in->thread_running = true;
    apply_idr(in, act); /* visible: ask for the first IDR */
    *out = in;
    return 0;
}

int lume_decode_ingress_push_au(LumeDecodeIngress* in, uint64_t seq, uint64_t capture_ts_us, const uint8_t* au,
                                size_t len) {
    if (in == NULL || au == NULL || len == 0) {
        return -EINVAL;
    }
    if (seq > LUME_DECODE_INGRESS_MAX_SEQ) {
        return -ERANGE; /* would overflow the decoder's nanosecond timestamps */
    }
    bool irap = lume_annexb_is_key(au, len, in->codec);
    LumeQosActions act;
    pthread_mutex_lock(&in->mu);
    LumeQosAuVerdict v = lume_tile_qos_on_au(&in->qos, seq, irap, mono_us(), &act);
    if (v == LUME_QOS_AU_DECODE) {
        in->ts_seq[seq % TS_RING] = seq;
        in->ts_val[seq % TS_RING] = capture_ts_us;
    }
    pthread_mutex_unlock(&in->mu);
    apply_idr(in, act); /* AU verdicts never pause or resume the pool */
    if (v != LUME_QOS_AU_DECODE) {
        return (int)v;
    }
    int rc = in->be->put_au(in->dec, au, len, seq);
    if (rc != 0) {
        /* The AU is lost to the decoder: what follows needs a new IRAP. */
        pthread_mutex_lock(&in->mu);
        in->st.decoder_rejected++;
        act = lume_tile_qos_on_decode_error(&in->qos, mono_us());
        pthread_mutex_unlock(&in->mu);
        apply_idr(in, act);
        return rc < 0 ? rc : -EIO;
    }
    return 0;
}

void lume_decode_ingress_set_visibility(LumeDecodeIngress* in, LumeTileVisibility v) {
    if (in == NULL) {
        return;
    }
    pthread_mutex_lock(&in->ctl_mu);
    pthread_mutex_lock(&in->mu);
    LumeQosActions act = lume_tile_qos_set_visibility(&in->qos, v, mono_us());
    pthread_mutex_unlock(&in->mu);
    apply_pool(in, act);
    pthread_mutex_unlock(&in->ctl_mu);
    apply_idr(in, act);
}

void lume_decode_ingress_get_stats(LumeDecodeIngress* in, LumeDecodeIngressStats* out) {
    if (in == NULL || out == NULL) {
        return;
    }
    pthread_mutex_lock(&in->mu);
    *out = in->st;
    out->qos = in->qos.st;
    out->ready_p50_us = lume_hist_pct(&in->ready, 50.0);
    out->ready_p99_us = lume_hist_pct(&in->ready, 99.0);
    out->ready_max_us = in->ready.max_us;
    pthread_mutex_unlock(&in->mu);
}

void lume_decode_ingress_stop(LumeDecodeIngress* in) {
    if (in == NULL || !in->thread_running) {
        return;
    }
    atomic_store(&in->quit, true);
    pthread_join(in->thread, NULL);
    in->thread_running = false;
}

int lume_decode_ingress_destroy(LumeDecodeIngress* in) {
    if (in == NULL) {
        return 0;
    }
    lume_decode_ingress_stop(in);
    pthread_mutex_lock(&in->mu);
    uint32_t outstanding = in->st.outstanding;
    pthread_mutex_unlock(&in->mu);
    if (outstanding != 0) {
        return -EBUSY;
    }
    in->be->close(in->dec);
    pthread_mutex_destroy(&in->mu);
    pthread_mutex_destroy(&in->ctl_mu);
    free(in);
    return 0;
}
