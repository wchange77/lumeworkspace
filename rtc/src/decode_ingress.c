/* SPDX-License-Identifier: GPL-3.0-only */

#define _POSIX_C_SOURCE 200809L
#include "decode_ingress_internal.h"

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
#define GET_FRAME_MS 20 /* also the IDR retry timer granularity */
#define RECOVERY_BACKOFF_US 5000u
#define RECOVERY_ATTEMPTS 3u
#define CATCHUP_FRAME_TIMEOUT_US 80000u
#define CATCHUP_TOTAL_BUDGET_US 100000u
/* Right after start, flush, or an in-band resolution change (info-change port
 * reconfig on RK3566 OMX takes ~60-80 ms across its 4 input buffers), put_au
 * can return -EAGAIN past a single 4 ms dequeue slice. Dropping on a 4 ms miss
 * permanently gates open-GOP sources like AirPlay Mirroring. Retry -EAGAIN up
 * to a bounded budget in <= 4 ms put_au slices while releasing io_mu so
 * output_main keeps draining and hide/stop stay responsive. */
#define WARMUP_INPUTS 32u
#define WARMUP_TIMEOUT_US 100000u
#define INPUT_BACKPRESSURE_TIMEOUT_US 100000u
#define INPUT_RETRY_SLICE_US 4000u /* matches MediaCodec MC_INPUT_TIMEOUT_US */
/* Short warm-standby grace for a single recently active HEVC tile: avoids the
 * ~70-95 ms OMX.rk.video_decoder.hevc reopen cost across brief hides, while
 * reclaiming on long hide or immediately when another tile needs a decoder. */
#define HEVC_WARM_GRACE_US 3000000u

#ifdef LUME_DECODE_INGRESS_TEST_HOOK
/* Test-only seam (never defined in product builds): runs in deliver() between
 * the visibility check and the pool submit. */
void (*lume_decode_ingress_test_hook)(uint64_t seq);
/* Test-only override for HEVC_WARM_GRACE_US (0 = default). */
_Atomic uint64_t lume_decode_ingress_test_warm_grace_us;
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

typedef struct IngressPtsEntry {
    uint64_t seq;
    uint64_t capture_ts_us;
    uint64_t media_pts_us;
    bool valid;
} IngressPtsEntry;

typedef enum CodecState {
    CODEC_RUNNING,
    CODEC_RECOVERING,
    CODEC_FAILED,
} CodecState;

struct LumeDecodeIngress {
    const LumeDecBackend* be;
    bool is_mediacodec;
    bool is_cpu_shm;
    void* dec;
    LumeFramePool* pool;
    uint32_t tile;
    uint32_t codec;
    LumeIdrRequestFn request_idr;
    void* ctx;
    LumeIdrReserveFn reserve_idr;
    void* reserve_ctx;
    LumeAuBudgetFn budget_fn;
    void* budget_ctx;
    int poll_ms;
    pthread_t thread;
    bool thread_running;
    atomic_bool quit;
    /* Lock order g_warm_mu -> io_mu -> ctl_mu -> mu. Never hold two io_mu
     * locks at once. Input and output each mark themselves busy under io_mu,
     * then release it so they run concurrently without starving each other or
     * stalling hide/stop. Only reset, hide, or stop needs both sides
     * quiescent. Release callbacks only take mu. */
    pthread_mutex_t io_mu;
    pthread_cond_t io_cv; /* CLOCK_MONOTONIC where supported */
    bool output_busy;
    bool input_busy;
    bool codec_switching;
    bool catchup_active;
    bool hiding;
    unsigned input_waiters;
    uint64_t io_epoch;
    unsigned warmup_inputs;
    bool warm;
    uint64_t warm_until_us;
    CodecState codec_state;
    unsigned recovery_attempts;
    uint64_t recover_at_us;
    LumeQosActions recovery_feedback;
    LumeGopShadow* shadow; /* guarded by io_mu; NULL when disabled */
    /* Serializes visibility with deliver()'s check + submit. */
    pthread_mutex_t ctl_mu;
    pthread_mutex_t mu; /* guards everything below */
    LumeTileQos qos;
    IngressSlot slots[INGRESS_SLOTS];
    IngressPtsEntry pts_ring[LUME_DECODE_INGRESS_PTS_RING_SIZE];
    uint32_t pts_head;
    LumeDecodeIngressStats st;
    LumeHist ready;
};

static pthread_mutex_t g_warm_mu = PTHREAD_MUTEX_INITIALIZER;
static LumeDecodeIngress* g_warm_owner; /* at most one hidden HEVC decoder held warm */

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint64_t hevc_warm_grace_us(void) {
#ifdef LUME_DECODE_INGRESS_TEST_HOOK
    uint64_t override = atomic_load(&lume_decode_ingress_test_warm_grace_us);
    if (override != 0) {
        return override;
    }
#endif
    return HEVC_WARM_GRACE_US;
}

static struct timespec cv_deadline(uint64_t deadline_us) {
    struct timespec ts;
#if defined(__APPLE__)
    uint64_t now = mono_us();
    uint64_t wait = deadline_us > now ? deadline_us - now : 0;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(wait / 1000000u);
    ts.tv_nsec += (long)(wait % 1000000u) * 1000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
#else
    ts.tv_sec = (time_t)(deadline_us / 1000000u);
    ts.tv_nsec = (long)(deadline_us % 1000000u) * 1000L;
#endif
    return ts;
}

static int backend_activate(LumeDecodeIngress* in) {
#ifdef LUME_HAVE_MEDIACODEC
    if (in->is_mediacodec) {
        return lume_mediacodec_activate(in->dec);
    }
#endif
#ifdef LUME_HAVE_CPU_SHM
    if (in->is_cpu_shm) {
        return lume_cpu_shm_activate(in->dec);
    }
#endif
    (void)in;
    return -ENOTSUP;
}

static void backend_suspend(LumeDecodeIngress* in) {
#ifdef LUME_HAVE_MEDIACODEC
    if (in->is_mediacodec) {
        lume_mediacodec_suspend(in->dec);
        return;
    }
#endif
#ifdef LUME_HAVE_CPU_SHM
    if (in->is_cpu_shm) {
        lume_cpu_shm_suspend(in->dec);
        return;
    }
#endif
    (void)in;
}

static int backend_park(LumeDecodeIngress* in) {
#ifdef LUME_HAVE_MEDIACODEC
    if (in->is_mediacodec) {
        return lume_mediacodec_park(in->dec);
    }
#endif
    (void)in;
    return -ENOTSUP;
}

static int backend_recover(LumeDecodeIngress* in, bool flush) {
#ifdef LUME_HAVE_MEDIACODEC
    if (in->is_mediacodec) {
        return lume_mediacodec_recover(in->dec, flush);
    }
#endif
#ifdef LUME_HAVE_CPU_SHM
    if (in->is_cpu_shm) {
        return lume_cpu_shm_recover(in->dec, flush);
    }
#endif
    (void)in;
    (void)flush;
    return -ENOTSUP;
}

static void backend_set_codec(LumeDecodeIngress* in, uint32_t codec) {
#ifdef LUME_HAVE_MEDIACODEC
    if (in->is_mediacodec) {
        lume_mediacodec_set_codec(in->dec, codec);
        return;
    }
#endif
#ifdef LUME_HAVE_CPU_SHM
    if (in->is_cpu_shm) {
        lume_cpu_shm_set_codec(in->dec, codec);
        return;
    }
#endif
    (void)in;
    (void)codec;
}

static void backend_set_min_render_seq(LumeDecodeIngress* in, uint64_t min_seq) {
#ifdef LUME_HAVE_MEDIACODEC
    if (in->is_mediacodec) {
        lume_mediacodec_set_min_render_seq(in->dec, min_seq);
        return;
    }
#endif
#ifdef LUME_HAVE_CPU_SHM
    if (in->is_cpu_shm) {
        lume_cpu_shm_set_min_render_seq(in->dec, min_seq);
        return;
    }
#endif
    (void)in;
    (void)min_seq;
}

/* Caller holds g_warm_mu and no in->io_mu. Suspends any warm hidden decoder
 * other than `exclude` so a waking or newly started tile gets its slot. */
static void reclaim_warm_locked(const LumeDecodeIngress* exclude) {
    LumeDecodeIngress* victim = g_warm_owner;
    if (victim == NULL || victim == exclude) {
        return;
    }
    pthread_mutex_lock(&victim->io_mu);
    if (victim->warm && victim->qos.vis == LUME_TILE_HIDDEN && !atomic_load(&victim->quit)) {
        backend_suspend(victim);
        victim->warm = false;
        victim->warm_until_us = 0;
        pthread_cond_broadcast(&victim->io_cv);
    }
    if (g_warm_owner == victim) {
        g_warm_owner = NULL;
    }
    pthread_mutex_unlock(&victim->io_mu);
}

static void reclaim_warm(const LumeDecodeIngress* exclude) {
    pthread_mutex_lock(&g_warm_mu);
    reclaim_warm_locked(exclude);
    pthread_mutex_unlock(&g_warm_mu);
}

static void register_warm(LumeDecodeIngress* in, uint64_t hide_epoch, uint64_t grace_us) {
    pthread_mutex_lock(&g_warm_mu);
    reclaim_warm_locked(in);
    pthread_mutex_lock(&in->io_mu);
    if (!atomic_load(&in->quit) && in->qos.vis == LUME_TILE_HIDDEN && !in->output_busy && !in->input_busy &&
        !in->codec_switching && !in->hiding && in->io_epoch == hide_epoch && in->codec_state == CODEC_RUNNING) {
        in->warm = true;
        in->warm_until_us = mono_us() + grace_us;
        g_warm_owner = in;
        pthread_cond_broadcast(&in->io_cv);
    }
    pthread_mutex_unlock(&in->io_mu);
    pthread_mutex_unlock(&g_warm_mu);
}

static const LumeDecBackend* find_backend(const char* name, bool* is_mc, bool* is_cpu) {
    *is_mc = false;
    *is_cpu = false;
    if (name == NULL) {
        return NULL;
    }
#ifdef LUME_HAVE_MEDIACODEC
    if (strcmp(name, lume_backend_mediacodec.name) == 0) {
        *is_mc = true;
        return &lume_backend_mediacodec;
    }
#endif
#ifdef LUME_HAVE_CPU_SHM
    if (strcmp(name, lume_backend_cpu_shm.name) == 0) {
        *is_cpu = true;
        return &lume_backend_cpu_shm;
    }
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

/* Caller holds in->mu. Stores (seq -> capture_ts_us, media_pts_us) in a 32-slot
 * FIFO ring so arbitrary seq strides never suffer mod-32 aliasing. */
static void pts_ring_put(LumeDecodeIngress* in, uint64_t seq, uint64_t capture_ts_us, uint64_t media_pts_us) {
    for (uint32_t i = 0; i < LUME_DECODE_INGRESS_PTS_RING_SIZE; ++i) {
        if (in->pts_ring[i].valid && in->pts_ring[i].seq == seq) {
            in->pts_ring[i].capture_ts_us = capture_ts_us;
            in->pts_ring[i].media_pts_us = media_pts_us;
            return;
        }
    }
    IngressPtsEntry* pe = &in->pts_ring[in->pts_head];
    pe->seq = seq;
    pe->capture_ts_us = capture_ts_us;
    pe->media_pts_us = media_pts_us;
    pe->valid = true;
    in->pts_head = (in->pts_head + 1u) % LUME_DECODE_INGRESS_PTS_RING_SIZE;
}

/* Caller holds in->mu. Linear search over the 32-slot FIFO PTS map. */
static bool pts_ring_get(const LumeDecodeIngress* in, uint64_t seq, uint64_t* out_cap_ts, uint64_t* out_media_pts) {
    for (uint32_t i = 0; i < LUME_DECODE_INGRESS_PTS_RING_SIZE; ++i) {
        if (in->pts_ring[i].valid && in->pts_ring[i].seq == seq) {
            *out_cap_ts = in->pts_ring[i].capture_ts_us;
            *out_media_pts = in->pts_ring[i].media_pts_us;
            return true;
        }
    }
    return false;
}

static bool deliver(LumeDecodeIngress* in, const LumeDecFrame* f) {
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
        return false;
    }
    in->slots[slot].seq = f->seq;
    in->slots[slot].priv = f->priv;
    in->slots[slot].used = true;
    in->st.outstanding++;
    uint64_t ts = done;
    uint64_t media_pts = 0u; /* 0 = untimed on PTS map miss; never fabricate from done */
    (void)pts_ring_get(in, f->seq, &ts, &media_pts);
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
    d.media_pts_us = media_pts;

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
    return true;
}

/* io_mu held. Stop feedback until input can accept the requested IRAP. */
static LumeQosActions decode_error(LumeDecodeIngress* in, bool rejected, bool recover) {
    uint64_t now = mono_us();
    pthread_mutex_lock(&in->mu);
    in->st.decoder_rejected += rejected;
    LumeQosActions act = lume_tile_qos_on_decode_error(&in->qos, now);
    pthread_mutex_unlock(&in->mu);
    if (recover) {
        in->codec_state = CODEC_RECOVERING;
        in->recover_at_us = now + (RECOVERY_BACKOFF_US << in->recovery_attempts);
        in->recovery_feedback = act;
        act = (LumeQosActions){0};
    }
    return act;
}

/* Output thread, io_mu held. Wait for any in-flight input or 1-GOP shadow
 * catch-up before flushing, suspending, or reopening the codec. */
static void recover_codec(LumeDecodeIngress* in) {
    while ((in->input_busy || in->catchup_active) && !in->codec_switching) {
        pthread_cond_wait(&in->io_cv, &in->io_mu);
    }
    if (atomic_load(&in->quit) || in->qos.vis == LUME_TILE_HIDDEN || in->codec_state != CODEC_RECOVERING ||
        in->codec_switching || in->codec == 0) {
        return;
    }
    if (in->recovery_attempts == RECOVERY_ATTEMPTS) {
        backend_suspend(in);
        in->codec_state = CODEC_FAILED;
        in->warmup_inputs = 0;
        return;
    }
    uint64_t now = mono_us();
    if (now < in->recover_at_us) {
        uint64_t wait = in->recover_at_us - now;
        pthread_mutex_unlock(&in->io_mu);
        sleep_us(wait);
        pthread_mutex_lock(&in->io_mu);
        return;
    }
    if (in->recovery_attempts != 0) {
        pthread_mutex_unlock(&in->io_mu);
        reclaim_warm(in);
        pthread_mutex_lock(&in->io_mu);
        while ((in->input_busy || in->catchup_active) && !in->codec_switching) {
            pthread_cond_wait(&in->io_cv, &in->io_mu);
        }
        if (atomic_load(&in->quit) || in->qos.vis == LUME_TILE_HIDDEN || in->codec_state != CODEC_RECOVERING ||
            in->codec_switching || in->codec == 0) {
            return;
        }
    }
    in->io_epoch++;
    bool flush = in->recovery_attempts++ == 0;
    if (backend_recover(in, flush) == 0) {
        in->codec_state = CODEC_RUNNING;
        in->warmup_inputs = WARMUP_INPUTS;
    } else {
        in->recover_at_us = mono_us() + (RECOVERY_BACKOFF_US << in->recovery_attempts);
    }
}

static void* output_main(void* arg) {
    LumeDecodeIngress* in = arg;
    pthread_mutex_lock(&in->io_mu);
    while (!atomic_load(&in->quit)) {
        if (in->qos.vis == LUME_TILE_HIDDEN || in->codec_state == CODEC_FAILED || in->codec_switching) {
            if (in->qos.vis == LUME_TILE_HIDDEN && in->warm && !in->codec_switching) {
                if (mono_us() >= in->warm_until_us) {
                    pthread_mutex_unlock(&in->io_mu);
                    pthread_mutex_lock(&g_warm_mu);
                    pthread_mutex_lock(&in->io_mu);
                    if (!atomic_load(&in->quit) && in->qos.vis == LUME_TILE_HIDDEN && in->warm &&
                        !in->codec_switching && mono_us() >= in->warm_until_us) {
                        backend_suspend(in);
                        in->warm = false;
                        in->warm_until_us = 0;
                        if (g_warm_owner == in) {
                            g_warm_owner = NULL;
                        }
                    }
                    pthread_mutex_unlock(&g_warm_mu);
                    continue;
                }
                struct timespec ts = cv_deadline(in->warm_until_us);
                pthread_cond_timedwait(&in->io_cv, &in->io_mu, &ts);
                continue;
            }
            pthread_cond_wait(&in->io_cv, &in->io_mu);
            continue;
        }
        if (in->codec == 0) {
            pthread_mutex_lock(&in->mu);
            uint64_t now = mono_us();
            if (in->reserve_idr != NULL && lume_tile_qos_deadline_us(&in->qos) <= now) {
                in->qos.idr_deadline_us = in->reserve_idr(in->reserve_ctx, now);
            }
            LumeQosActions act = lume_tile_qos_poll(&in->qos, now);
            pthread_mutex_unlock(&in->mu);
            if (act.idr_reason != 0) {
                pthread_mutex_unlock(&in->io_mu);
                apply_idr(in, act);
                uint64_t sent_us = in->qos.idr_min_interval_us != 0 ? mono_us() : 0;
                pthread_mutex_lock(&in->io_mu);
                if (sent_us != 0) {
                    pthread_mutex_lock(&in->mu);
                    in->qos.idr_earliest_us = sent_us + in->qos.idr_min_interval_us;
                    if (in->qos.idr_deadline_us < in->qos.idr_earliest_us) {
                        in->qos.idr_deadline_us = in->qos.idr_earliest_us;
                    }
                    pthread_mutex_unlock(&in->mu);
                }
                continue;
            }
            struct timespec ts = cv_deadline(now + (uint64_t)in->poll_ms * 1000u);
            pthread_cond_timedwait(&in->io_cv, &in->io_mu, &ts);
            continue;
        }
        if (in->codec_state == CODEC_RECOVERING) {
            recover_codec(in);
            continue;
        }
        pthread_mutex_lock(&in->mu);
        uint64_t now = mono_us();
        if (in->reserve_idr != NULL && lume_tile_qos_deadline_us(&in->qos) <= now) {
            in->qos.idr_deadline_us = in->reserve_idr(in->reserve_ctx, now);
        }
        LumeQosActions act = in->recovery_feedback;
        in->recovery_feedback = (LumeQosActions){0};
        if (act.idr_reason == 0) {
            act = lume_tile_qos_poll(&in->qos, now);
        }
        pthread_mutex_unlock(&in->mu);
        in->output_busy = true;
        pthread_mutex_unlock(&in->io_mu);
        apply_idr(in, act);
        uint64_t sent_us = act.idr_reason != 0 && in->qos.idr_min_interval_us != 0 ? mono_us() : 0;

        LumeDecFrame f;
        memset(&f, 0, sizeof f);
        int r = in->be->get_frame(in->dec, &f, in->poll_ms);
        bool healthy = r > 0 && deliver(in, &f);
        pthread_mutex_lock(&in->io_mu);
        in->output_busy = false;
        if (sent_us != 0) {
            pthread_mutex_lock(&in->mu);
            in->qos.idr_earliest_us = sent_us + in->qos.idr_min_interval_us;
            if (in->qos.idr_deadline_us < in->qos.idr_earliest_us) {
                in->qos.idr_deadline_us = in->qos.idr_earliest_us;
            }
            pthread_mutex_unlock(&in->mu);
        }
        if (in->qos.vis == LUME_TILE_HIDDEN || in->codec_switching || in->hiding) {
            pthread_cond_broadcast(&in->io_cv);
        } else if (in->codec_state == CODEC_RUNNING) {
            if (r < 0) {
                (void)decode_error(in, false, true);
            } else if (healthy) {
                in->recovery_attempts = 0;
            }
        }
    }
    pthread_mutex_unlock(&in->io_mu);
    return NULL;
}

static int create_ingress(const LumeDecodeIngressConfig* cfg, LumeFramePool* pool, uint32_t idr_interval_us,
                          LumeIdrReserveFn reserve_idr, void* reserve_ctx, LumeDecodeIngress** out) {
    if (cfg == NULL || pool == NULL || out == NULL || cfg->request_idr == NULL ||
        (cfg->codec != LUME_CODEC_H264 && cfg->codec != LUME_CODEC_H265 && cfg->codec != LUME_CODEC_ANY) ||
        (cfg->initial != LUME_TILE_HIDDEN && cfg->initial != LUME_TILE_PERIPHERAL &&
         cfg->initial != LUME_TILE_FOCUS)) {
        return -EINVAL;
    }
    *out = NULL;
    bool is_mc = false;
    bool is_cpu = false;
    const LumeDecBackend* be = find_backend(cfg->backend, &is_mc, &is_cpu);
    if (be == NULL) {
        return -ENOTSUP;
    }
    if (cfg->gop_shadow_max_bytes > LUME_GOP_SHADOW_MAX_BYTES) {
        return -EINVAL;
    }
    LumeDecodeIngress* in = calloc(1, sizeof *in);
    if (in == NULL) {
        return -ENOMEM;
    }
    in->be = be;
    in->is_mediacodec = is_mc;
    in->is_cpu_shm = is_cpu;
    in->pool = pool;
    in->tile = cfg->tile_id;
    in->codec = cfg->codec == LUME_CODEC_ANY ? 0u : cfg->codec;
    in->request_idr = cfg->request_idr;
    in->ctx = cfg->ctx;
    in->reserve_idr = reserve_idr;
    in->reserve_ctx = reserve_ctx;
    in->poll_ms = idr_interval_us != 0 ? 4 : GET_FRAME_MS;
    if (cfg->enable_gop_shadow) {
        int src = lume_gop_shadow_create(cfg->gop_shadow_max_bytes, &in->shadow);
        if (src != 0) {
            free(in);
            return src;
        }
    }
    LumeDecOpts opts = {cfg->codec, cfg->width, cfg->height, 0, cfg->max_width, cfg->max_height};
    int rc = be->open(&opts, &in->dec);
    if (rc != 0) {
        lume_gop_shadow_destroy(in->shadow);
        free(in);
        return rc;
    }
    if (cfg->initial != LUME_TILE_HIDDEN && in->codec != 0) {
        if (in->is_mediacodec) {
            reclaim_warm(NULL);
        }
        if ((rc = backend_activate(in)) != 0) {
            be->close(in->dec);
            lume_gop_shadow_destroy(in->shadow);
            free(in);
            return rc;
        }
        in->warmup_inputs = WARMUP_INPUTS;
    }
    if ((rc = pthread_mutex_init(&in->io_mu, NULL)) != 0) {
        goto fail_backend;
    }
    pthread_condattr_t ca;
    rc = pthread_condattr_init(&ca);
    if (rc == 0) {
#if !defined(__APPLE__) /* macOS host tests have no pthread_condattr_setclock */
        rc = pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
#endif
        if (rc == 0) {
            rc = pthread_cond_init(&in->io_cv, &ca);
        }
        pthread_condattr_destroy(&ca);
    }
    if (rc != 0) {
        goto fail_io;
    }
    if ((rc = pthread_mutex_init(&in->ctl_mu, NULL)) != 0) {
        goto fail_cv;
    }
    if ((rc = pthread_mutex_init(&in->mu, NULL)) != 0) {
        goto fail_ctl;
    }
    atomic_init(&in->quit, false);
    LumeQosActions act = lume_tile_qos_init_paced(&in->qos, cfg->initial, mono_us(), idr_interval_us);
    rc = pthread_create(&in->thread, NULL, output_main, in);
    if (rc != 0) {
        pthread_mutex_destroy(&in->mu);
        goto fail_ctl;
    }
    in->thread_running = true;
    apply_pool(in, act);
    apply_idr(in, act); /* visible: ask for the first IDR */
    *out = in;
    return 0;

fail_ctl:
    pthread_mutex_destroy(&in->ctl_mu);
fail_cv:
    pthread_cond_destroy(&in->io_cv);
fail_io:
    pthread_mutex_destroy(&in->io_mu);
fail_backend:
    be->close(in->dec);
    lume_gop_shadow_destroy(in->shadow);
    free(in);
    return -rc;
}

int lume_decode_ingress_create(const LumeDecodeIngressConfig* cfg, LumeFramePool* pool, LumeDecodeIngress** out) {
    return create_ingress(cfg, pool, 0, NULL, NULL, out);
}

int lume_decode_ingress_create_paced(const LumeDecodeIngressConfig* cfg, LumeFramePool* pool,
                                     LumeIdrReserveFn reserve_idr, void* reserve_ctx, LumeDecodeIngress** out) {
    return create_ingress(cfg, pool, LUME_INGRESS_IDR_MIN_US, reserve_idr, reserve_ctx, out);
}

void lume_decode_ingress_set_budget_filter(LumeDecodeIngress* in, LumeAuBudgetFn filter, void* filter_ctx) {
    if (in == NULL) {
        return;
    }
    pthread_mutex_lock(&in->io_mu);
    in->budget_fn = filter;
    in->budget_ctx = filter_ctx;
    pthread_mutex_unlock(&in->io_mu);
}

int lume_decode_ingress_push_au_pts(LumeDecodeIngress* in, uint64_t seq, uint64_t capture_ts_us,
                                    uint64_t media_pts_us, const uint8_t* au, size_t len) {
    if (in == NULL || au == NULL || len == 0) {
        return -EINVAL;
    }
    if (seq > LUME_DECODE_INGRESS_MAX_SEQ) {
        return -ERANGE; /* would overflow the decoder's nanosecond timestamps */
    }
    pthread_mutex_lock(&in->io_mu);
    if (in->input_busy || in->codec_switching || in->catchup_active || in->hiding) {
        in->input_waiters++;
        while ((in->input_busy || in->codec_switching || in->catchup_active || in->hiding) &&
               !atomic_load(&in->quit)) {
            pthread_cond_wait(&in->io_cv, &in->io_mu);
        }
        in->input_waiters--;
    }
    if (atomic_load(&in->quit) || in->codec_state != CODEC_RUNNING || in->codec == 0) {
        int rc = (atomic_load(&in->quit) || in->codec == 0) ? -EINVAL
                 : in->codec_state == CODEC_FAILED          ? -EIO
                                                            : -EAGAIN;
        pthread_mutex_unlock(&in->io_mu);
        return rc;
    }
    uint64_t now = mono_us();
    bool visible = in->qos.vis != LUME_TILE_HIDDEN;
    bool irap = visible && lume_annexb_is_key(au, len, in->codec);

    /* Zero-install 1-GOP shadow buffer: keep latest GOP fresh even while hidden
     * (with zero hardware decode work while hidden). */
    if (in->shadow != NULL) {
        bool stale_for_shadow = in->qos.have_expect && seq < in->qos.expect_seq;
        if (!stale_for_shadow) {
            int s_rc = lume_gop_shadow_push(in->shadow, in->codec, seq, capture_ts_us, media_pts_us, au, len);
            if (s_rc == -ENOSPC) {
                pthread_mutex_lock(&in->mu);
                in->st.shadow_overflow_drops++;
                pthread_mutex_unlock(&in->mu);
            }
        }
    }

    /* Hardware pixels/sec budget filter for visible PERIPHERAL AUs.
     * Reference frames and opening IRAPs are always accepted (and accounted into
     * the pixel window); over-budget non-reference AUs are dropped cleanly ONLY
     * when seq is contiguous (a real packet loss gap must reach QoS to gate and
     * request an IDR). */
    if (visible && in->qos.vis == LUME_TILE_PERIPHERAL && in->budget_fn != NULL && (!in->qos.gate || irap)) {
        bool stale = in->qos.have_expect && seq < in->qos.expect_seq;
        bool gap = in->qos.have_expect && seq != in->qos.expect_seq;
        if (!stale && !gap && !in->budget_fn(in->budget_ctx, in->tile, in->codec, au, len, now)) {
            pthread_mutex_lock(&in->mu);
            lume_tile_qos_note_nonref_dropped(&in->qos, seq);
            in->st.dropped_nonref_budget++;
            pthread_mutex_unlock(&in->mu);
            if (in->input_waiters > 0) {
                pthread_cond_broadcast(&in->io_cv);
            }
            pthread_mutex_unlock(&in->io_mu);
            return LUME_QOS_AU_BUDGET_DROPPED;
        }
    }

    LumeQosActions act;
    pthread_mutex_lock(&in->mu);
    bool was_gated = in->qos.gate;
    LumeQosAuVerdict v = lume_tile_qos_on_au(&in->qos, seq, irap, now, &act);
    if (v == LUME_QOS_AU_DECODE) {
        pts_ring_put(in, seq, capture_ts_us, media_pts_us);
    }
    pthread_mutex_unlock(&in->mu);
    if (was_gated && v == LUME_QOS_AU_DECODE) {
        backend_set_min_render_seq(in, 0u); /* Live IRAP reopened QoS gate: clear any stale catch-up gate */
    }
    int rc = (int)v;
    if (v != LUME_QOS_AU_DECODE) {
        pthread_mutex_unlock(&in->io_mu);
        apply_idr(in, act);
        return rc;
    }
    bool warming = in->warmup_inputs > 0;
    if (warming) {
        in->warmup_inputs--;
    }
    uint64_t deadline = mono_us() + (warming ? WARMUP_TIMEOUT_US : INPUT_BACKPRESSURE_TIMEOUT_US);
    uint64_t epoch = in->io_epoch;
    for (;;) {
        in->input_busy = true;
        pthread_mutex_unlock(&in->io_mu);
        rc = in->be->put_au(in->dec, au, len, seq);
        pthread_mutex_lock(&in->io_mu);
        in->input_busy = false;
        bool quiesce = atomic_load(&in->quit) || in->qos.vis == LUME_TILE_HIDDEN ||
                       in->codec_state != CODEC_RUNNING || in->codec_switching;
        if (quiesce) {
            pthread_cond_broadcast(&in->io_cv);
            if (rc != 0) {
                if (atomic_load(&in->quit)) {
                    rc = -EINVAL;
                } else if (in->qos.vis == LUME_TILE_HIDDEN) {
                    rc = LUME_QOS_AU_HIDDEN;
                } else if (in->codec_state == CODEC_FAILED) {
                    rc = -EIO;
                } else {
                    rc = -EAGAIN;
                }
            }
            break;
        }
        if (in->io_epoch != epoch) {
            /* A hide->wake cycle overlapped this put_au without suspending
             * the codec; do not retry a pre-hide AU, but still recover on -EIO. */
            if (rc == -EIO) {
                act = decode_error(in, true, true);
                rc = -EAGAIN;
            } else if (rc != 0) {
                rc = -EAGAIN;
            }
            break;
        }
        if (rc == -EAGAIN) {
            uint64_t now = mono_us();
            if (now < deadline && deadline - now >= INPUT_RETRY_SLICE_US) {
                continue;
            }
        }
        if (rc != 0) {
            act = decode_error(in, true, rc == -EIO);
            if (rc == -EIO) {
                rc = -EAGAIN; /* recovery pending, caller needs a fresh IRAP */
            }
        }
        break;
    }
    if (in->input_waiters > 0) {
        pthread_cond_broadcast(&in->io_cv);
    }
    pthread_mutex_unlock(&in->io_mu);
    apply_idr(in, act);
    return rc;
}

int lume_decode_ingress_push_au(LumeDecodeIngress* in, uint64_t seq, uint64_t capture_ts_us, const uint8_t* au,
                                size_t len) {
    return lume_decode_ingress_push_au_pts(in, seq, capture_ts_us, capture_ts_us, au, len);
}

/* Replays a snapshotted 1-GOP shadow buffer in non-output fast-forward mode.
 * Caller holds io_mu with catchup_active == true; returns with io_mu released. */
static void run_shadow_catchup(LumeDecodeIngress* in, LumeGopShadowSnapshot* snap, uint64_t epoch) {
    LumeQosActions err_act = {0};
    uint64_t total_deadline = mono_us() + CATCHUP_TOTAL_BUDGET_US;
    bool completed = true;
    for (uint32_t i = 0; i < snap->count; ++i) {
        if (atomic_load(&in->quit) || in->qos.vis == LUME_TILE_HIDDEN ||
            in->codec_state != CODEC_RUNNING || in->codec_switching || in->io_epoch != epoch) {
            completed = false;
            break;
        }
        uint64_t now_loop = mono_us();
        if (now_loop >= total_deadline) {
            completed = false;
            err_act = decode_error(in, false, false);
            break;
        }
        const LumeGopShadowFrame* fr = &snap->frames[i];
        pthread_mutex_lock(&in->mu);
        pts_ring_put(in, fr->seq, fr->capture_ts_us, fr->media_pts_us);
        pthread_mutex_unlock(&in->mu);

        uint64_t deadline = now_loop + CATCHUP_FRAME_TIMEOUT_US;
        if (deadline > total_deadline) {
            deadline = total_deadline;
        }
        int put_rc = 0;
        for (;;) {
            in->input_busy = true;
            pthread_mutex_unlock(&in->io_mu);
            put_rc = in->be->put_au(in->dec, snap->data + fr->offset, fr->len, fr->seq);
            pthread_mutex_lock(&in->io_mu);
            in->input_busy = false;
            if (atomic_load(&in->quit) || in->qos.vis == LUME_TILE_HIDDEN ||
                in->codec_state != CODEC_RUNNING || in->codec_switching || in->io_epoch != epoch) {
                pthread_cond_broadcast(&in->io_cv);
                completed = false;
                goto done;
            }
            if (put_rc == -EAGAIN && mono_us() < deadline) {
                pthread_mutex_unlock(&in->io_mu);
                sleep_us(200);
                pthread_mutex_lock(&in->io_mu);
                if (atomic_load(&in->quit) || in->qos.vis == LUME_TILE_HIDDEN ||
                    in->codec_state != CODEC_RUNNING || in->codec_switching || in->io_epoch != epoch) {
                    pthread_cond_broadcast(&in->io_cv);
                    completed = false;
                    goto done;
                }
                continue;
            }
            break;
        }
        if (put_rc != 0) {
            completed = false;
            err_act = decode_error(in, true, put_rc == -EIO);
            break;
        }
    }
done:
    if (!completed) {
        backend_set_min_render_seq(in, 0u);
    }
    in->catchup_active = false;
    pthread_cond_broadcast(&in->io_cv);
    pthread_mutex_unlock(&in->io_mu);
    lume_gop_shadow_snapshot_free(snap);
    apply_idr(in, err_act);
}

int lume_decode_ingress_change_visibility(LumeDecodeIngress* in, LumeTileVisibility v) {
    if (in == NULL || (v != LUME_TILE_HIDDEN && v != LUME_TILE_FOCUS && v != LUME_TILE_PERIPHERAL)) {
        return -EINVAL;
    }
    uint64_t now = mono_us();
    if (v != LUME_TILE_HIDDEN) {
        for (;;) {
            pthread_mutex_lock(&g_warm_mu);
            pthread_mutex_lock(&in->io_mu);
            if (atomic_load(&in->quit)) {
                pthread_mutex_unlock(&in->io_mu);
                pthread_mutex_unlock(&g_warm_mu);
                return -EINVAL;
            }
            if (in->codec_switching || in->catchup_active || in->hiding) {
                pthread_mutex_unlock(&g_warm_mu);
                while ((in->codec_switching || in->catchup_active || in->hiding) && !atomic_load(&in->quit)) {
                    pthread_cond_wait(&in->io_cv, &in->io_mu);
                }
                pthread_mutex_unlock(&in->io_mu);
                continue;
            }
            if (in->qos.vis != LUME_TILE_HIDDEN) {
                pthread_mutex_unlock(&g_warm_mu);
                break;
            }
            if (in->warm) {
                /* Reuse the flushed HEVC decoder without reopening it. */
                in->warm = false;
                in->warm_until_us = 0;
                if (g_warm_owner == in) {
                    g_warm_owner = NULL;
                }
                pthread_mutex_unlock(&g_warm_mu);
                in->warmup_inputs = WARMUP_INPUTS;
                break;
            }
            /* Cold wake: free any other tile's warm slot before activating. */
            pthread_mutex_unlock(&in->io_mu);
            if (in->is_mediacodec) {
                reclaim_warm_locked(in);
            }
            pthread_mutex_unlock(&g_warm_mu);
            pthread_mutex_lock(&in->io_mu);
            if (atomic_load(&in->quit)) {
                pthread_mutex_unlock(&in->io_mu);
                return -EINVAL;
            }
            if (in->codec_switching || in->catchup_active || in->hiding) {
                while ((in->codec_switching || in->catchup_active || in->hiding) && !atomic_load(&in->quit)) {
                    pthread_cond_wait(&in->io_cv, &in->io_mu);
                }
                pthread_mutex_unlock(&in->io_mu);
                continue;
            }
            if (in->qos.vis != LUME_TILE_HIDDEN) {
                break;
            }
            if (in->warm) {
                pthread_mutex_unlock(&in->io_mu);
                continue;
            }
            if (in->codec != 0) {
                int rc = backend_activate(in);
                if (rc != 0) {
                    pthread_mutex_unlock(&in->io_mu);
                    return rc;
                }
                in->warmup_inputs = WARMUP_INPUTS;
            }
            break;
        }
    } else {
        pthread_mutex_lock(&in->io_mu);
        while ((in->codec_switching || in->hiding) && !atomic_load(&in->quit)) {
            pthread_cond_wait(&in->io_cv, &in->io_mu);
        }
        if (atomic_load(&in->quit)) {
            pthread_mutex_unlock(&in->io_mu);
            return -EINVAL;
        }
    }
    pthread_mutex_lock(&in->ctl_mu);
    pthread_mutex_lock(&in->mu);
    LumeQosActions act = lume_tile_qos_set_visibility(&in->qos, v, now);
    pthread_mutex_unlock(&in->mu);
    apply_pool(in, act);
    pthread_mutex_unlock(&in->ctl_mu);
    if (act.pause_pool) {
        in->hiding = true;
        in->io_epoch++;
        backend_set_min_render_seq(in, 0u);
        pthread_cond_broadcast(&in->io_cv); /* wake any active catch-up to abort immediately */
        /* Hold hiding=true across quiesce + park/suspend so a concurrent wake
         * cannot slip in before the codec is flushed or torn down. */
        while ((in->output_busy || in->input_busy || in->codec_switching || in->catchup_active) &&
               !atomic_load(&in->quit)) {
            pthread_cond_wait(&in->io_cv, &in->io_mu);
        }
        if (!atomic_load(&in->quit)) {
            uint64_t grace_us = hevc_warm_grace_us();
            bool try_warm = in->is_mediacodec && in->codec == LUME_CODEC_H265 &&
                            in->codec_state == CODEC_RUNNING && grace_us > 0;
            if (try_warm && backend_park(in) == 0) {
                uint64_t hide_epoch = in->io_epoch;
                in->recovery_attempts = 0;
                in->recovery_feedback = (LumeQosActions){0};
                in->warmup_inputs = 0;
                in->hiding = false;
                pthread_cond_broadcast(&in->io_cv);
                pthread_mutex_unlock(&in->io_mu);
                register_warm(in, hide_epoch, grace_us);
                apply_idr(in, act);
                return 0;
            }
            backend_suspend(in);
            in->codec_state = CODEC_RUNNING;
            in->recovery_attempts = 0;
            in->recovery_feedback = (LumeQosActions){0};
            in->warmup_inputs = 0;
        }
        in->hiding = false;
    } else if (act.resume_pool && in->shadow != NULL && lume_gop_shadow_has_gop(in->shadow) &&
               in->codec != 0 && in->codec_state == CODEC_RUNNING && !atomic_load(&in->quit)) {
        LumeGopShadowSnapshot snap;
        if (lume_gop_shadow_snapshot(in->shadow, &snap) == 0 && snap.count > 0) {
            in->catchup_active = true;
            uint64_t catchup_epoch = in->io_epoch;
            backend_set_min_render_seq(in, snap.target_seq);
            pthread_mutex_lock(&in->ctl_mu);
            pthread_mutex_lock(&in->mu);
            lume_tile_qos_begin_shadow_catchup(&in->qos, snap.target_seq);
            in->st.shadow_catchups++;
            in->st.shadow_catchup_frames += snap.count;
            pthread_mutex_unlock(&in->mu);
            pthread_mutex_unlock(&in->ctl_mu);
            pthread_cond_broadcast(&in->io_cv); /* wake output_main to drain in parallel */
            run_shadow_catchup(in, &snap, catchup_epoch);
            return 0;
        }
    }
    pthread_cond_broadcast(&in->io_cv);
    pthread_mutex_unlock(&in->io_mu);
    apply_idr(in, act);
    return 0;
}

int lume_decode_ingress_set_codec(LumeDecodeIngress* in, uint32_t codec) {
    if (in == NULL || (codec != LUME_CODEC_H264 && codec != LUME_CODEC_H265)) {
        return -EINVAL;
    }
    for (;;) {
        pthread_mutex_lock(&g_warm_mu);
        pthread_mutex_lock(&in->io_mu);
        if (atomic_load(&in->quit)) {
            pthread_mutex_unlock(&in->io_mu);
            pthread_mutex_unlock(&g_warm_mu);
            return -EINVAL;
        }
        if (in->codec_switching || in->catchup_active || in->hiding) {
            pthread_mutex_unlock(&g_warm_mu);
            while ((in->codec_switching || in->catchup_active || in->hiding) && !atomic_load(&in->quit)) {
                pthread_cond_wait(&in->io_cv, &in->io_mu);
            }
            pthread_mutex_unlock(&in->io_mu);
            continue;
        }
        if (in->codec == codec && in->codec_state != CODEC_FAILED) {
            pthread_mutex_unlock(&in->io_mu);
            pthread_mutex_unlock(&g_warm_mu);
            return 0;
        }
        in->warm = false;
        in->warm_until_us = 0;
        if (g_warm_owner == in) {
            g_warm_owner = NULL;
        }
        pthread_mutex_unlock(&in->io_mu);
        reclaim_warm_locked(in);
        pthread_mutex_unlock(&g_warm_mu);

        pthread_mutex_lock(&in->io_mu);
        if (atomic_load(&in->quit)) {
            pthread_mutex_unlock(&in->io_mu);
            return -EINVAL;
        }
        if (in->warm || in->codec_switching || in->catchup_active || in->hiding) {
            pthread_mutex_unlock(&in->io_mu);
            continue;
        }
        if (in->codec == codec && in->codec_state != CODEC_FAILED) {
            pthread_mutex_unlock(&in->io_mu);
            return 0;
        }
        in->codec_switching = true;
        break;
    }
    while ((in->output_busy || in->input_busy) && !atomic_load(&in->quit)) {
        pthread_cond_wait(&in->io_cv, &in->io_mu);
    }
    if (atomic_load(&in->quit)) {
        in->codec_switching = false;
        pthread_cond_broadcast(&in->io_cv);
        pthread_mutex_unlock(&in->io_mu);
        return -EINVAL;
    }
    in->io_epoch++;
    backend_suspend(in);
    backend_set_codec(in, codec);
    in->codec = codec;
    in->codec_state = CODEC_RUNNING;
    in->recovery_attempts = 0;
    in->recovery_feedback = (LumeQosActions){0};
    if (in->shadow != NULL) {
        lume_gop_shadow_clear(in->shadow);
    }
    int rc = 0;
    if (in->qos.vis != LUME_TILE_HIDDEN) {
        rc = backend_activate(in);
        if (rc != 0) {
            in->codec = 0;
            backend_set_codec(in, 0);
            in->warmup_inputs = 0;
        } else {
            in->warmup_inputs = WARMUP_INPUTS;
            pthread_mutex_lock(&in->mu);
            in->qos.gate = true;
            in->qos.min_out_seq = UINT64_MAX;
            pthread_mutex_unlock(&in->mu);
        }
    }
    in->codec_switching = false;
    pthread_cond_broadcast(&in->io_cv);
    pthread_mutex_unlock(&in->io_mu);
    return rc;
}

void lume_decode_ingress_set_visibility(LumeDecodeIngress* in, LumeTileVisibility v) {
    (void)lume_decode_ingress_change_visibility(in, v);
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

bool lume_decode_ingress_get_shadow_stats(LumeDecodeIngress* in, LumeGopShadowStats* out) {
    if (in == NULL || out == NULL || in->shadow == NULL) {
        return false;
    }
    pthread_mutex_lock(&in->io_mu);
    lume_gop_shadow_get_stats(in->shadow, out);
    pthread_mutex_unlock(&in->io_mu);
    return true;
}

void lume_decode_ingress_request_stop(LumeDecodeIngress* in) {
    if (in == NULL) {
        return;
    }
    pthread_mutex_lock(&in->io_mu);
    atomic_store(&in->quit, true);
    pthread_cond_broadcast(&in->io_cv);
    pthread_mutex_unlock(&in->io_mu);
}

void lume_decode_ingress_stop(LumeDecodeIngress* in) {
    if (in == NULL || !in->thread_running) {
        return;
    }
    pthread_mutex_lock(&g_warm_mu);
    pthread_mutex_lock(&in->io_mu);
    atomic_store(&in->quit, true);
    in->warm = false;
    in->warm_until_us = 0;
    if (g_warm_owner == in) {
        g_warm_owner = NULL;
    }
    pthread_cond_broadcast(&in->io_cv);
    pthread_mutex_unlock(&g_warm_mu);
    while (in->input_busy || in->codec_switching || in->catchup_active || in->hiding) {
        pthread_cond_wait(&in->io_cv, &in->io_mu);
    }
    pthread_mutex_unlock(&in->io_mu);
    pthread_join(in->thread, NULL);
    /* quit is set, output_main has exited, and no input call is in flight. */
    backend_suspend(in);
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
    lume_gop_shadow_destroy(in->shadow);
    pthread_mutex_destroy(&in->mu);
    pthread_mutex_destroy(&in->ctl_mu);
    pthread_cond_destroy(&in->io_cv);
    pthread_mutex_destroy(&in->io_mu);
    free(in);
    return 0;
}
