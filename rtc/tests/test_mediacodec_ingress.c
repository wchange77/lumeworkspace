/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Android decode path on the host: lume_decode_ingress + the real
 * backend_mediacodec.c, built against the fake NDK (tests/fake_ndk). Covers the
 * AHardwareBuffer lifecycle (supersede, pause, drain, errors, teardown), the
 * Contract 3 QoS behaviour (0 decode work while hidden, immediate IDR request
 * on resume, nothing shown before a clean IRAP) and resume latency.
 */

#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fake_ndk.h"
#include "wait_for.h"
#include "decode_ingress_internal.h" /* lume_decode_ingress_change_visibility */
#include "lume_decode_ingress.h"
#include "lume_frame_ingress.h"
#include "lume_rtc_wire.h"
#include "lume_tile_qos.h"

static int g_failures;

#define CHECK(expr)                                                                \
    do {                                                                           \
        if (!(expr)) {                                                             \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

#define TILE 3u
#define W 1920u
#define H 1080u
#define FEED_US 4000u   /* source cadence (compressed time) */
#define VSYNC_US 8000u  /* renderer cadence: slower than the source, so the pool supersedes */
#define IDR_DELAY_US 30000u
#define DECODE_US 3000u

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void sleep_us(uint64_t us) {
    struct timespec ts = {(time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L};
    nanosleep(&ts, NULL);
}

/* ---- synthetic Annex-B --------------------------------------------------------- */

static uint8_t g_key[1200], g_p[400];
static size_t g_key_len, g_p_len;

static void build_aus(void) {
    static const uint8_t ps[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0xAC, 0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80};
    memcpy(g_key, ps, sizeof ps);
    size_t n = sizeof ps;
    const uint8_t idr[] = {0, 0, 0, 1, 0x65, 0x88};
    memcpy(g_key + n, idr, sizeof idr);
    n += sizeof idr;
    memset(g_key + n, 0x5A, sizeof g_key - n);
    g_key_len = sizeof g_key;
    const uint8_t p[] = {0, 0, 0, 1, 0x41, 0x9A};
    memcpy(g_p, p, sizeof p);
    memset(g_p + sizeof p, 0x5A, sizeof g_p - sizeof p);
    g_p_len = sizeof g_p;
}

/* ---- sender: MiniRTC + remote encoder stand-in ------------------------------------ */

typedef struct Sender {
    pthread_mutex_t mu;
    LumeDecodeIngress* in;
    bool stop;
    bool idr_pending;      /* the encoder owes a forced IDR */
    uint64_t idr_ready_us; /* when it comes out of the encoder + network */
    bool drop_next;        /* simulate one lost AU */
    uint32_t requests[5];  /* by LumeQosIdrReason */
    uint64_t seq;
    uint64_t refused_hidden;
} Sender;

static void on_idr(void* ctx, uint32_t tile, uint32_t reason, uint32_t attempt) {
    Sender* s = ctx;
    (void)attempt;
    CHECK(tile == TILE);
    pthread_mutex_lock(&s->mu);
    if (reason < 5) {
        s->requests[reason]++;
    }
    if (!s->idr_pending) {
        s->idr_pending = true;
        s->idr_ready_us = now_us() + IDR_DELAY_US;
    }
    pthread_mutex_unlock(&s->mu);
}

static uint32_t requests(Sender* s, uint32_t reason) {
    pthread_mutex_lock(&s->mu);
    uint32_t n = s->requests[reason];
    pthread_mutex_unlock(&s->mu);
    return n;
}

static LumeDecodeIngressConfig config(Sender* s, uint32_t codec, uint32_t w, uint32_t h, LumeTileVisibility vis) {
    LumeDecodeIngressConfig c;
    memset(&c, 0, sizeof c);
    c.backend = "mediacodec";
    c.tile_id = TILE;
    c.codec = codec;
    c.width = w;
    c.height = h;
    c.initial = vis;
    c.request_idr = on_idr;
    c.ctx = s;
    return c;
}

/* Keeps sending even while the tile is hidden: the ingress must refuse it. */
static void* sender_main(void* arg) {
    Sender* s = arg;
    uint64_t next = now_us();
    for (;;) {
        sleep_us(next > now_us() ? next - now_us() : 0);
        next += FEED_US;
        pthread_mutex_lock(&s->mu);
        if (s->stop) {
            pthread_mutex_unlock(&s->mu);
            break;
        }
        bool key = s->idr_pending && now_us() >= s->idr_ready_us;
        if (key) {
            s->idr_pending = false;
        }
        bool drop = s->drop_next;
        s->drop_next = false;
        uint64_t seq = s->seq++;
        pthread_mutex_unlock(&s->mu);
        if (drop) {
            continue; /* lost on the network: the ingress sees a seq gap */
        }
        int rc = lume_decode_ingress_push_au(s->in, seq, now_us(), key ? g_key : g_p, key ? g_key_len : g_p_len);
        if (rc == LUME_QOS_AU_HIDDEN) {
            pthread_mutex_lock(&s->mu);
            s->refused_hidden++;
            pthread_mutex_unlock(&s->mu);
        }
    }
    return NULL;
}

/* ---- renderer -------------------------------------------------------------------- */

typedef struct Renderer {
    LumeFramePool* pool;
    LumeFrameToken cur, prev; /* on screen + previous (GPU may still read it) */
    uint64_t shown, bad_handle, corrupt, dead, wrong_seq, wrong_size;
    uint64_t resume_seq;      /* != 0: first seq the sender produced after the last resume */
    uint64_t stale_after_resume;
} Renderer;

static void render_vsync(Renderer* r) {
    LumeFrameDescriptor d;
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    if (lume_frame_pool_consume_latest(r->pool, &d, &tok) != LUME_POOL_OK) {
        return;
    }
    FakeAhbInfo info;
    if (d.handle_kind != LUME_HANDLE_AHARDWAREBUFFER ||
        !fake_ndk_ahb_info((const void*)(uintptr_t)d.native_handle, &info)) {
        r->bad_handle++;
    } else {
        r->dead += info.refs < 1;     /* the frame's reference must still be held */
        r->corrupt += info.corrupt;   /* never show a frame decoded without its reference */
        r->wrong_seq += info.seq != d.frame_seq;
        /* First frame after a resume: nothing from before it. Together with
         * !corrupt this means it was decoded from the post-resume IRAP onwards. */
        if (r->resume_seq != 0) {
            r->stale_after_resume += d.frame_seq < r->resume_seq;
            r->resume_seq = 0;
        }
    }
    r->wrong_size += d.width != W || d.height != H; /* crop applied, not the padded 1088 */
    r->shown++;
    if (r->prev) {
        lume_frame_pool_release(r->pool, r->prev);
    }
    r->prev = r->cur;
    r->cur = tok;
}

static void release_all(Renderer* r) {
    if (r->prev) {
        lume_frame_pool_release(r->pool, r->prev);
    }
    if (r->cur) {
        lume_frame_pool_release(r->pool, r->cur);
    }
    r->prev = r->cur = LUME_FRAME_TOKEN_INVALID;
}

/* Runs the renderer for `us`. */
static void run_for(Renderer* r, uint64_t us) {
    uint64_t end = now_us() + us;
    while (now_us() < end) {
        render_vsync(r);
        sleep_us(VSYNC_US);
    }
}

static void check_no_leaks(const char* when) {
    FakeNdkStats f;
    fake_ndk_get_stats(&f);
    if (f.ahb_live != 0 || f.images_live != 0 || f.codecs_live != 0 || f.readers_live != 0 || f.bad_calls != 0 ||
        f.ahb_acquire_calls != f.ahb_release_calls) {
        fprintf(stderr, "%s: ahb_live=%lld images_live=%lld codecs=%lld readers=%lld bad=%llu acq=%llu rel=%llu\n", when,
                (long long)f.ahb_live, (long long)f.images_live, (long long)f.codecs_live, (long long)f.readers_live,
                (unsigned long long)f.bad_calls, (unsigned long long)f.ahb_acquire_calls,
                (unsigned long long)f.ahb_release_calls);
        g_failures++;
    }
}

/* ---- scenarios --------------------------------------------------------------------- */

static void test_pipeline(void) {
    fake_ndk_reset();
    fake_ndk_set_decode_us(DECODE_US);
    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    Sender s;
    memset(&s, 0, sizeof s);
    pthread_mutex_init(&s.mu, NULL);
    s.seq = 1;
    LumeDecodeIngressConfig cfg = config(&s, LUME_CODEC_H264, W, H, LUME_TILE_FOCUS);
    int rc = lume_decode_ingress_create(&cfg, pool, &s.in);
    CHECK(rc == 0);
    if (rc != 0) {
        lume_frame_pool_destroy(pool);
        return;
    }
    CHECK(requests(&s, LUME_QOS_IDR_START) == 1); /* a new decoder asks for an IDR at once */
    Renderer r;
    memset(&r, 0, sizeof r);
    r.pool = pool;
    pthread_t th;
    CHECK(pthread_create(&th, NULL, sender_main, &s) == 0);

    run_for(&r, 400000); /* steady state; renderer slower than the source: supersede */
    CHECK(r.shown > 20);

    pthread_mutex_lock(&s.mu);
    s.drop_next = true; /* network loss */
    pthread_mutex_unlock(&s.mu);
    run_for(&r, 200000);
    CHECK(requests(&s, LUME_QOS_IDR_GAP) >= 1);

    /* Decoder failures at each stage: lost input, output error, unusable image. */
    fake_ndk_inject(FAKE_FAULT_QUEUE_INPUT, 1);
    run_for(&r, 150000);
    fake_ndk_inject(FAKE_FAULT_DEQUEUE_OUTPUT, 1);
    run_for(&r, 150000);
    fake_ndk_inject(FAKE_FAULT_GET_HWBUF, 1);
    run_for(&r, 150000);
    CHECK(requests(&s, LUME_QOS_IDR_DECODE_ERROR) >= 3);

    /* hidden <-> visible cycles */
    const LumeTileVisibility back[] = {LUME_TILE_FOCUS, LUME_TILE_PERIPHERAL, LUME_TILE_FOCUS};
    for (size_t i = 0; i < sizeof back / sizeof back[0]; ++i) {
        lume_decode_ingress_set_visibility(s.in, LUME_TILE_HIDDEN);
        release_all(&r); /* the renderer keeps a freeze-frame copy and returns every buffer */
        sleep_us(60000); /* frames still inside the decoder drain and are dropped */
        FakeNdkStats f0, f1;
        fake_ndk_get_stats(&f0);
        CHECK(f0.ahb_live == 0 && f0.images_live == 0); /* 0 buffers pinned while hidden */
        run_for(&r, 200000);
        fake_ndk_get_stats(&f1);
        CHECK(f1.inputs_decoded == f0.inputs_decoded); /* 0 decode work while hidden */
        CHECK(r.cur == LUME_FRAME_TOKEN_INVALID);       /* pool paused: nothing to show */

        uint32_t before = requests(&s, LUME_QOS_IDR_RESUME);
        pthread_mutex_lock(&s.mu);
        r.resume_seq = s.seq;
        pthread_mutex_unlock(&s.mu);
        lume_decode_ingress_set_visibility(s.in, back[i]);
        CHECK(requests(&s, LUME_QOS_IDR_RESUME) == before + 1); /* immediately, not on a timer */
        run_for(&r, 300000);
    }

    pthread_mutex_lock(&s.mu);
    s.stop = true;
    pthread_mutex_unlock(&s.mu);
    pthread_join(th, NULL);
    lume_decode_ingress_stop(s.in);

    LumeDecodeIngressStats st;
    lume_decode_ingress_get_stats(s.in, &st);
    printf("mediacodec ingress: submitted %llu, shown %llu, ready p50/p99/max %.2f/%.2f/%.2f ms, "
           "resumes %u (max %.1f ms), idr requests %llu, hidden AUs %llu, gated AUs %llu\n",
           (unsigned long long)st.frames_submitted, (unsigned long long)r.shown, st.ready_p50_us / 1e3,
           st.ready_p99_us / 1e3, st.ready_max_us / 1e3, st.qos.resumes, st.qos.resume_max_us / 1e3,
           (unsigned long long)st.qos.idr_requests, (unsigned long long)st.qos.aus_hidden,
           (unsigned long long)st.qos.aus_gated);
    CHECK(st.qos.resumes == 3 && st.qos.resumes_abandoned == 0);
    CHECK(st.qos.resumes_over_budget == 0 && st.qos.resume_max_us <= LUME_QOS_RESUME_BUDGET_US);
    CHECK(st.qos.aus_hidden > 0 && s.refused_hidden == st.qos.aus_hidden);
    CHECK(st.qos.aus_gated > 0);
    CHECK(st.decoder_rejected >= 1); /* the injected input failure (more only if a slow host times out) */
    CHECK(r.bad_handle == 0 && r.dead == 0 && r.corrupt == 0 && r.wrong_seq == 0 && r.wrong_size == 0);
    CHECK(r.stale_after_resume == 0);

    FakeNdkStats f;
    fake_ndk_get_stats(&f);
    CHECK(f.corrupt_rendered == 0); /* gating kept every broken reference out of the decoder */
    CHECK(f.images_max <= (int64_t)LUME_FRAME_POOL_MAX_IN_FLIGHT + 1);

    /* Teardown: frames still in the pool keep the ingress alive. */
    LumeFramePoolStats ps;
    lume_frame_pool_get_stats(pool, &ps);
    CHECK(ps.superseded_total > 0);
    if (st.outstanding > 0) {
        CHECK(lume_decode_ingress_destroy(s.in) == -EBUSY);
    }
    release_all(&r);
    lume_frame_pool_destroy(pool); /* drains the pending frame via release_cb */
    CHECK(lume_decode_ingress_destroy(s.in) == 0);
    pthread_mutex_destroy(&s.mu);
    check_no_leaks("pipeline");
}

static void test_start_hidden(void) {
    fake_ndk_reset();
    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    Sender s;
    memset(&s, 0, sizeof s);
    pthread_mutex_init(&s.mu, NULL);
    LumeDecodeIngressConfig cfg = config(&s, LUME_CODEC_H265, 1280, 720, LUME_TILE_HIDDEN);
    CHECK(lume_decode_ingress_create(&cfg, pool, &s.in) == 0);
    CHECK(lume_frame_pool_is_paused(pool));
    CHECK(s.requests[LUME_QOS_IDR_START] == 0); /* hidden: nothing goes upstream */
    static const uint8_t hevc_idr[] = {0, 0, 0, 1, 0x26, 0x01, 0xAF, 0x5A, 0x5A};
    CHECK(lume_decode_ingress_push_au(s.in, 1, now_us(), hevc_idr, sizeof hevc_idr) == LUME_QOS_AU_HIDDEN);
    lume_decode_ingress_set_visibility(s.in, LUME_TILE_PERIPHERAL);
    CHECK(!lume_frame_pool_is_paused(pool));
    CHECK(requests(&s, LUME_QOS_IDR_RESUME) == 1);
    CHECK(lume_decode_ingress_push_au(s.in, 2, now_us(), hevc_idr, sizeof hevc_idr) == 0);
    FakeNdkStats f;
    fake_ndk_get_stats(&f);
    CHECK(f.inputs_decoded == 1);
    lume_decode_ingress_stop(s.in);
    lume_frame_pool_destroy(pool);
    CHECK(lume_decode_ingress_destroy(s.in) == 0);
    pthread_mutex_destroy(&s.mu);
    check_no_leaks("start hidden");
}

static void test_refusals(void) {
    fake_ndk_reset();
    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    Sender s;
    memset(&s, 0, sizeof s);
    pthread_mutex_init(&s.mu, NULL);
    LumeDecodeIngress* in = NULL;
    LumeDecodeIngressConfig cfg = config(&s, LUME_CODEC_H264, W, H, LUME_TILE_FOCUS);

    /* No software fallback: an AOSP software decoder is refused. */
    fake_ndk_set_codec_name("c2.android.avc.decoder");
    CHECK(lume_decode_ingress_create(&cfg, pool, &in) == -ENODEV && in == NULL);
    fake_ndk_set_codec_name("OMX.google.h264.decoder");
    CHECK(lume_decode_ingress_create(&cfg, pool, &in) == -ENODEV);
    check_no_leaks("software codec refused");

    /* A seq the decoder's nanosecond timestamps cannot hold is refused up front. */
    LumeFramePool* p2 = NULL;
    CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &p2) == LUME_POOL_OK);
    fake_ndk_set_codec_name("c2.example.video.decoder");
    CHECK(lume_decode_ingress_create(&cfg, p2, &in) == 0);
    CHECK(lume_decode_ingress_push_au(in, LUME_DECODE_INGRESS_MAX_SEQ + 1u, now_us(), g_key, g_key_len) == -ERANGE);
    CHECK(lume_decode_ingress_push_au(in, UINT64_MAX, now_us(), g_key, g_key_len) == -ERANGE);
    lume_decode_ingress_stop(in);
    lume_frame_pool_destroy(p2);
    CHECK(lume_decode_ingress_destroy(in) == 0);
    FakeNdkStats fs;
    fake_ndk_get_stats(&fs);
    CHECK(fs.inputs_decoded == 0);
    check_no_leaks("seq range");

    LumeDecodeIngressConfig bad = cfg;
    bad.backend = "nope";
    CHECK(lume_decode_ingress_create(&bad, pool, &in) == -ENOTSUP);
    bad = cfg;
    bad.request_idr = NULL;
    CHECK(lume_decode_ingress_create(&bad, pool, &in) == -EINVAL);
    bad = cfg;
    bad.width = 0;
    CHECK(lume_decode_ingress_create(&bad, pool, &in) == -EINVAL);
    lume_frame_pool_destroy(pool);
    pthread_mutex_destroy(&s.mu);
    check_no_leaks("refusals");
}

/* ---- focused regression tests (single-threaded feeding) ------------------------- */

typedef struct Rig {
    LumeFramePool* pool;
    Sender s;
} Rig;

static bool rig_open(Rig* r, uint32_t w, uint32_t h) {
    memset(r, 0, sizeof *r);
    pthread_mutex_init(&r->s.mu, NULL);
    r->s.seq = 1;
    if (lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &r->pool) != LUME_POOL_OK) {
        return false;
    }
    LumeDecodeIngressConfig cfg = config(&r->s, LUME_CODEC_H264, w, h, LUME_TILE_FOCUS);
    if (lume_decode_ingress_create(&cfg, r->pool, &r->s.in) != 0) {
        lume_frame_pool_destroy(r->pool);
        return false;
    }
    return true;
}

static void rig_close(Rig* r, const char* name) {
    lume_decode_ingress_stop(r->s.in);
    lume_frame_pool_destroy(r->pool);
    CHECK(lume_decode_ingress_destroy(r->s.in) == 0);
    pthread_mutex_destroy(&r->s.mu);
    check_no_leaks(name);
}

static int rig_push(Rig* r, bool key) {
    return lume_decode_ingress_push_au(r->s.in, r->s.seq++, now_us(), key ? g_key : g_p, key ? g_key_len : g_p_len);
}

/* Waits up to timeout_us for a frame in the pool and takes it (renderer side). */
static bool rig_take(Rig* r, LumeFrameDescriptor* d, LumeFrameToken* tok, uint64_t timeout_us) {
    uint64_t end = now_us() + timeout_us;
    while (now_us() < end) {
        if (lume_frame_pool_consume_latest(r->pool, d, tok) == LUME_POOL_OK) {
            return true;
        }
        sleep_us(1000);
    }
    return false;
}

static LumeDecodeIngressStats rig_stats(Rig* r) {
    LumeDecodeIngressStats st;
    lume_decode_ingress_get_stats(r->s.in, &st);
    return st;
}

typedef struct Releaser {
    LumeFramePool* pool;
    LumeFrameToken tok;
} Releaser;

static void* releaser_main(void* arg) {
    Releaser* x = arg;
    lume_frame_pool_release(x->pool, x->tok); /* runs release_cb on this thread */
    return NULL;
}

/* P0-1: destroy must not free the ingress (or close the decoder) while a
 * release_cb is still inside the backend release. */
static void test_destroy_waits_for_release(void) {
    fake_ndk_reset();
    Rig r;
    CHECK(rig_open(&r, W, H));
    CHECK(rig_push(&r, true) == 0);
    LumeFrameDescriptor d;
    Releaser x = {r.pool, LUME_FRAME_TOKEN_INVALID};
    CHECK(rig_take(&r, &d, &x.tok, 500000));
    lume_decode_ingress_stop(r.s.in);

    fake_ndk_hold(FAKE_CALL_RELEASE, true);
    pthread_t th;
    CHECK(pthread_create(&th, NULL, releaser_main, &x) == 0);
    WAIT_FOR(fake_ndk_held(FAKE_CALL_RELEASE));
    CHECK(lume_decode_ingress_destroy(r.s.in) == -EBUSY); /* ... and destroy must wait for it */
    fake_ndk_hold(FAKE_CALL_RELEASE, false);
    pthread_join(th, NULL);
    rig_close(&r, "destroy vs release");
}

/* P0-2: hidden -> visible landing between deliver()'s check and its pool
 * submit must not let that (pre-hidden) frame into the resumed pool. */
extern void (*lume_decode_ingress_test_hook)(uint64_t seq);
static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    atomic_bool armed;
    bool fired, done;
    uint64_t seq;
    LumeDecodeIngress* in;
} g_toggle = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, false, false, false, 0, NULL};

static void toggle_hook(uint64_t seq) {
    if (!atomic_exchange(&g_toggle.armed, false)) {
        return;
    }
    pthread_mutex_lock(&g_toggle.mu);
    g_toggle.seq = seq;
    g_toggle.fired = true;
    pthread_cond_broadcast(&g_toggle.cv);
    uint64_t end = now_us() + 100000; /* the toggle may be (correctly) blocked behind us */
    while (!g_toggle.done && now_us() < end) {
        pthread_mutex_unlock(&g_toggle.mu);
        sleep_us(1000);
        pthread_mutex_lock(&g_toggle.mu);
    }
    pthread_mutex_unlock(&g_toggle.mu);
}

static void* toggler_main(void* arg) {
    (void)arg;
    pthread_mutex_lock(&g_toggle.mu);
    while (!g_toggle.fired) {
        pthread_cond_wait(&g_toggle.cv, &g_toggle.mu);
    }
    pthread_mutex_unlock(&g_toggle.mu);
    lume_decode_ingress_set_visibility(g_toggle.in, LUME_TILE_HIDDEN); /* focus -> hidden -> focus */
    lume_decode_ingress_set_visibility(g_toggle.in, LUME_TILE_FOCUS);
    pthread_mutex_lock(&g_toggle.mu);
    g_toggle.done = true;
    pthread_mutex_unlock(&g_toggle.mu);
    return NULL;
}

static void test_rapid_toggle_no_stale_frame(void) {
    fake_ndk_reset();
    Rig r;
    CHECK(rig_open(&r, W, H));
    CHECK(rig_push(&r, true) == 0);
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    CHECK(rig_take(&r, &d, &tok, 500000));
    lume_frame_pool_release(r.pool, tok);

    g_toggle.in = r.s.in;
    pthread_t th;
    CHECK(pthread_create(&th, NULL, toggler_main, NULL) == 0);
    atomic_store(&g_toggle.armed, true);
    CHECK(rig_push(&r, false) == 0); /* decoded while visible; the toggle hits its delivery */
    pthread_join(th, NULL);
    CHECK(g_toggle.fired);
    /* Nothing from before the resume may be on offer: the IDR has not been sent. */
    bool stale = lume_frame_pool_consume_latest(r.pool, &d, &tok) == LUME_POOL_OK;
    CHECK(!stale);
    if (stale) {
        lume_frame_pool_release(r.pool, tok);
    }
    LumeDecodeIngressStats st = rig_stats(&r);
    CHECK(st.qos.resumes == 0); /* still waiting for its first post-resume frame */
    CHECK(requests(&r.s, LUME_QOS_IDR_RESUME) == 1);
    rig_close(&r, "rapid toggle");
}

/* P0-2 (stats): a resume completes only when a frame actually enters the pool. */
static void test_resume_needs_accepted_frame(void) {
    fake_ndk_reset();
    Rig r;
    CHECK(rig_open(&r, W, H));
    LumeFrameDescriptor d;
    LumeFrameToken held[3];
    for (int i = 0; i < 3; ++i) { /* the renderer holds every pool slot */
        CHECK(rig_push(&r, i == 0) == 0);
        CHECK(rig_take(&r, &d, &held[i], 500000));
    }
    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_HIDDEN);
    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_FOCUS);
    CHECK(rig_push(&r, true) == 0); /* the resume IDR: decoded, but the pool is full */
    for (int i = 0; i < 500 && rig_stats(&r).dropped_full == 0; ++i) {
        sleep_us(1000);
    }
    LumeDecodeIngressStats st = rig_stats(&r);
    CHECK(st.dropped_full == 1);
    CHECK(st.qos.resumes == 0);
    for (int i = 0; i < 3; ++i) {
        lume_frame_pool_release(r.pool, held[i]);
    }
    CHECK(rig_push(&r, false) == 0);
    LumeFrameToken tok;
    CHECK(rig_take(&r, &d, &tok, 500000));
    lume_frame_pool_release(r.pool, tok);
    CHECK(rig_stats(&r).qos.resumes == 1);
    rig_close(&r, "resume needs accepted frame");
}

static FakeNdkStats fake_stats(void) {
    FakeNdkStats f;
    fake_ndk_get_stats(&f);
    return f;
}

/* PR #8 P2: the pool is saturated (the renderer holds all 3 frames) and the
 * renderer releases one on its own thread. Its image goes back to the reader
 * and the output thread takes the next ones at once: the backend slot must
 * already be free, or the second frame fails with a spurious decode error. */
static void test_saturated_release(void) {
    fake_ndk_reset();
    Rig r;
    CHECK(rig_open(&r, W, H));
    LumeFrameDescriptor d;
    LumeFrameToken held[3];
    for (int i = 0; i < 3; ++i) {
        CHECK(rig_push(&r, i == 0) == 0);
        CHECK(rig_take(&r, &d, &held[i], 500000));
    }
    CHECK(rig_push(&r, false) == 0); /* saturated: the pool refuses it */
    for (int i = 0; i < 500 && (rig_stats(&r).dropped_full == 0 || fake_stats().images_live != 3); ++i) {
        sleep_us(1000);
    }
    CHECK(rig_stats(&r).dropped_full == 1 && fake_stats().images_live == 3);

    fake_ndk_set_image_delete_delay_us(200000);
    Releaser x = {r.pool, held[0]};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, releaser_main, &x) == 0);
    for (int i = 0; i < 500 && fake_stats().images_live != 2; ++i) {
        sleep_us(1000); /* until held[0]'s image is back in the reader */
    }
    CHECK(fake_stats().images_live == 2);
    uint64_t last = r.s.seq + 1;
    CHECK(rig_push(&r, false) == 0); /* takes the 4th backend slot */
    CHECK(rig_push(&r, false) == 0); /* needs held[0]'s slot, released concurrently */
    for (int i = 0; i < 500 && rig_stats(&r).frames_submitted < 5; ++i) {
        sleep_us(1000);
    }
    pthread_join(th, NULL);
    fake_ndk_set_image_delete_delay_us(0);

    LumeDecodeIngressStats st = rig_stats(&r);
    CHECK(st.frames_submitted == 5);
    CHECK(st.qos.decode_errors == 0);
    CHECK(requests(&r.s, LUME_QOS_IDR_DECODE_ERROR) == 0);
    LumeFrameToken tok;
    bool got = rig_take(&r, &d, &tok, 500000);
    CHECK(got && d.frame_seq == last);
    if (got) {
        lume_frame_pool_release(r.pool, tok);
    }
    lume_frame_pool_release(r.pool, held[1]);
    lume_frame_pool_release(r.pool, held[2]);
    rig_close(&r, "saturated release");
}

/* Recover either by flushing or by reopening. Keep a GPU lease across both. */
static void test_codec_recovery(bool reopen) {
    fake_ndk_reset();
    Rig r;
    CHECK(rig_open(&r, W, H));
    CHECK(rig_push(&r, true) == 0);
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    CHECK(rig_take(&r, &d, &tok, 500000));
    LumeFrameToken held = tok;
    int64_t handle = d.native_handle;
    if (reopen) {
        fake_ndk_inject(FAKE_FAULT_FLUSH, 1);
        fake_ndk_inject(FAKE_FAULT_CONFIGURE, 1);
    }
    uint64_t fault = now_us();
    fake_ndk_inject(FAKE_FAULT_DEQUEUE_OUTPUT, 1);
    WAIT_FOR(requests(&r.s, LUME_QOS_IDR_DECODE_ERROR) == 1);
    CHECK(now_us() - fault >= (reopen ? 35000u : 5000u));
    FakeNdkStats f = fake_stats();
    CHECK(f.codec_flushes == 1 && f.codec_creates == (reopen ? 3u : 1u));
    CHECK(f.codecs_live == 1 && f.readers_live == 1);
    FakeAhbInfo info;
    CHECK(fake_ndk_ahb_info((void*)(uintptr_t)handle, &info) && info.refs >= 1 && !info.corrupt);
    CHECK(rig_push(&r, false) == LUME_QOS_AU_GATED);

    CHECK(rig_push(&r, true) == 0); /* recovers with the next IRAP */
    CHECK(rig_take(&r, &d, &tok, 500000));
    CHECK(d.frame_seq == 3);
    CHECK(fake_ndk_ahb_info((void*)(uintptr_t)d.native_handle, &info) && !info.corrupt);
    lume_frame_pool_release(r.pool, tok);
    lume_frame_pool_release(r.pool, held);
    rig_close(&r, "codec recovery");
}

static void test_error_backoff(void) {
    fake_ndk_reset();
    Rig r;
    CHECK(rig_open(&r, W, H));
    uint64_t start = now_us();
    fake_ndk_inject(FAKE_FAULT_DEQUEUE_OUTPUT, 1 << 30);
    FakeNdkStats f;
    WAIT_FOR((f = fake_stats()).codec_creates == 3 && f.codecs_live == 0);
    CHECK(now_us() - start >= 35000u);
    CHECK(f.codec_flushes == 1 && f.codec_creates == 3 && f.dequeue_output_calls <= 20);
    CHECK(rig_push(&r, true) == -EIO);
    fake_ndk_clear_faults();
    CHECK(rig_push(&r, true) == -EIO); /* an explicit hide/wake rearms the codec */
    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_HIDDEN);
    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_FOCUS);
    CHECK(rig_push(&r, true) == 0);
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    CHECK(rig_take(&r, &d, &tok, 500000));
    lume_frame_pool_release(r.pool, tok);
    rig_close(&r, "error backoff");
}

/* P1-4: opaque buffers may report stride 0; frames must still flow with a usable stride. */
static void test_opaque_stride_zero(void) {
    fake_ndk_reset();
    fake_ndk_set_stride_zero(true);
    Rig r;
    CHECK(rig_open(&r, W, H));
    CHECK(rig_push(&r, true) == 0);
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    CHECK(rig_take(&r, &d, &tok, 500000));
    CHECK(d.stride[0] == W && d.stride[1] == W);
    lume_frame_pool_release(r.pool, tok);
    CHECK(rig_stats(&r).qos.decode_errors == 0);
    rig_close(&r, "stride zero");
}

/* P1-2 (PR #24): a hide waiting for the output thread (it polls the decoder
 * with io_mu dropped) while another thread wakes the tile must neither hang
 * nor suspend the codec under the now-visible tile. */
typedef struct HideCall {
    LumeDecodeIngress* in;
    int rc;
} HideCall;

static void* hide_main(void* arg) {
    HideCall* c = arg;
    c->rc = lume_decode_ingress_change_visibility(c->in, LUME_TILE_HIDDEN);
    return NULL;
}

static void test_concurrent_hide_wake(void) {
    fake_ndk_reset();
    Rig r;
    CHECK(rig_open(&r, W, H));
    CHECK(rig_push(&r, true) == 0);
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    CHECK(rig_take(&r, &d, &tok, 500000));
    lume_frame_pool_release(r.pool, tok);

    for (unsigned i = 0; i < 64; ++i) {
        HideCall c = {r.s.in, -1};
        pthread_t th;
        CHECK(pthread_create(&th, NULL, hide_main, &c) == 0);
        sleep_us((i % 4u) * 1000u); /* mostly lands while the hide waits */
        CHECK(lume_decode_ingress_change_visibility(r.s.in, LUME_TILE_FOCUS) == 0);
        pthread_join(th, NULL);
        CHECK(c.rc == 0);
        /* The wake may have run first; end every round visible. */
        CHECK(lume_decode_ingress_change_visibility(r.s.in, LUME_TILE_FOCUS) == 0);
    }

    /* Still decoding on a live codec. */
    CHECK(rig_push(&r, true) == 0);
    bool got = rig_take(&r, &d, &tok, 500000);
    CHECK(got);
    if (got) {
        lume_frame_pool_release(r.pool, tok);
    }
    FakeNdkStats f;
    fake_ndk_get_stats(&f);
    CHECK(f.codecs_live == 1 && f.bad_calls == 0);
    rig_close(&r, "concurrent hide/wake");
}

/* P1-6: peripheral (720p) -> focus (1080p) size change without a codec error. */
static void test_upward_resize(void) {
    fake_ndk_reset();
    Rig r;
    CHECK(rig_open(&r, 1280, 720));
    CHECK(rig_push(&r, true) == 0);
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    CHECK(rig_take(&r, &d, &tok, 500000));
    CHECK(d.width == 1280 && d.height == 720);
    lume_frame_pool_release(r.pool, tok);

    fake_ndk_set_stream_size(1920, 1080); /* the sender switched to the focus tier */
    CHECK(rig_push(&r, true) == 0);
    bool got = rig_take(&r, &d, &tok, 500000);
    CHECK(got && d.width == 1920 && d.height == 1080);
    if (got) {
        lume_frame_pool_release(r.pool, tok);
    }
    FakeNdkStats f;
    fake_ndk_get_stats(&f);
    CHECK(f.codec_errors == 0);
    rig_close(&r, "upward resize");
}

/* P1-1 (PR #32): configure rejecting "low-latency" retries once without the
 * key, remembers per codec type, and still refuses software decoders on retry. */
static void test_low_latency_fallback(void) {
    fake_ndk_reset();
    fake_ndk_set_reject_low_latency(true);
    Rig r;
    CHECK(rig_open(&r, W, H));
    FakeNdkStats f = fake_stats();
    CHECK(f.codec_creates == 2 && f.codecs_live == 1);
    CHECK(f.configure_calls == 2 && f.configure_low_latency_calls == 1);
    CHECK(rig_push(&r, true) == 0);
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    CHECK(rig_take(&r, &d, &tok, 500000));
    lume_frame_pool_release(r.pool, tok);

    /* Re-opening the same codec type skips the unsupported low-latency key. */
    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_HIDDEN);
    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_FOCUS);
    f = fake_stats();
    CHECK(f.codec_creates == 3 && f.configure_calls == 3 && f.configure_low_latency_calls == 1);
    rig_close(&r, "low-latency fallback h264");

    /* H.265 has its own capability slot and probes independently. */
    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    Sender s;
    memset(&s, 0, sizeof s);
    pthread_mutex_init(&s.mu, NULL);
    LumeDecodeIngressConfig cfg = config(&s, LUME_CODEC_H265, 1280, 720, LUME_TILE_FOCUS);
    CHECK(lume_decode_ingress_create(&cfg, pool, &s.in) == 0);
    f = fake_stats();
    CHECK(f.codec_creates == 5 && f.configure_calls == 5 && f.configure_low_latency_calls == 2);
    lume_decode_ingress_stop(s.in);
    lume_frame_pool_destroy(pool);
    CHECK(lume_decode_ingress_destroy(s.in) == 0);
    pthread_mutex_destroy(&s.mu);
    check_no_leaks("low-latency fallback h265");
}

static void test_low_latency_retry_rejects_software_codec(void) {
    static const char* const k_sw[] = {"c2.android.avc.decoder", "OMX.google.h264.decoder"};
    for (size_t i = 0; i < sizeof k_sw / sizeof k_sw[0]; ++i) {
        fake_ndk_reset();
        fake_ndk_set_reject_low_latency(true);
        fake_ndk_set_codec_name("OMX.vendor.video.decoder.avc");
        fake_ndk_set_retry_codec_name(k_sw[i]);
        LumeFramePool* pool = NULL;
        CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
        Sender s;
        memset(&s, 0, sizeof s);
        pthread_mutex_init(&s.mu, NULL);
        LumeDecodeIngress* in = NULL;
        LumeDecodeIngressConfig cfg = config(&s, LUME_CODEC_H264, W, H, LUME_TILE_FOCUS);
        CHECK(lume_decode_ingress_create(&cfg, pool, &in) == -ENODEV && in == NULL);
        FakeNdkStats f = fake_stats();
        /* 2nd create returned software codec and was refused before configure. */
        CHECK(f.codec_creates == 2 && f.codecs_live == 0 && f.readers_live == 0);
        CHECK(f.configure_calls == 1 && f.configure_low_latency_calls == 1);
        check_no_leaks("low-latency retry software refused");

        /* Failed retry did not poison g_low_latency: a subsequent HW open retries cleanly. */
        fake_ndk_set_codec_name("OMX.vendor.video.decoder.avc");
        CHECK(lume_decode_ingress_create(&cfg, pool, &in) == 0 && in != NULL);
        f = fake_stats();
        CHECK(f.codec_creates == 4 && f.configure_calls == 3 && f.configure_low_latency_calls == 2);
        lume_decode_ingress_stop(in);
        lume_frame_pool_destroy(pool);
        CHECK(lume_decode_ingress_destroy(in) == 0);
        pthread_mutex_destroy(&s.mu);
        check_no_leaks("low-latency retry recovery");
    }
}

/* P1-2 (PR #32): warm-up input waits must not hold io_mu across put_au, so
 * output_main can drain output buffers (no lock inversion) and hide/stop stay
 * responsive during decoder warm-up. */
typedef struct PushCall {
    LumeDecodeIngress* in;
    uint64_t seq;
    int rc;
} PushCall;

static void* push_p_main(void* arg) {
    PushCall* c = arg;
    c->rc = lume_decode_ingress_push_au(c->in, c->seq, now_us(), g_p, g_p_len);
    return NULL;
}

static void test_warmup_no_lock_inversion(void) {
    /* Part A: 5 back-to-back AUs during warm-up with FAKE_OUT_BUFS=4 and 25 ms
     * decode latency (> 4 ms paced output poll). The 5th push_au waits for
     * output_main to drain a frame; holding io_mu would starve output_main. */
    fake_ndk_reset();
    fake_ndk_set_decode_us(25000);
    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    Sender s;
    memset(&s, 0, sizeof s);
    pthread_mutex_init(&s.mu, NULL);
    s.seq = 1;
    LumeDecodeIngressConfig cfg = config(&s, LUME_CODEC_H264, W, H, LUME_TILE_FOCUS);
    CHECK(lume_decode_ingress_create_paced(&cfg, pool, NULL, NULL, &s.in) == 0);
    for (int i = 0; i < 5; ++i) {
        CHECK(lume_decode_ingress_push_au(s.in, s.seq++, now_us(), i == 0 ? g_key : g_p,
                                          i == 0 ? g_key_len : g_p_len) == 0);
    }
    LumeDecodeIngressStats st;
    WAIT_FOR((lume_decode_ingress_get_stats(s.in, &st), st.frames_submitted == 5));
    CHECK(st.qos.decode_errors == 0 && st.decoder_rejected == 0);
    lume_decode_ingress_stop(s.in);
    lume_frame_pool_destroy(pool);
    CHECK(lume_decode_ingress_destroy(s.in) == 0);
    pthread_mutex_destroy(&s.mu);
    check_no_leaks("warmup no lock inversion");

    /* Part B: hiding while a warm-up push_au is waiting interrupts it cleanly
     * without stalling the full 50 ms warm-up window. */
    fake_ndk_reset();
    fake_ndk_set_decode_us(150000);
    pool = NULL;
    CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    memset(&s, 0, sizeof s);
    pthread_mutex_init(&s.mu, NULL);
    s.seq = 1;
    cfg = config(&s, LUME_CODEC_H264, W, H, LUME_TILE_FOCUS);
    CHECK(lume_decode_ingress_create_paced(&cfg, pool, NULL, NULL, &s.in) == 0);
    for (int i = 0; i < 4; ++i) {
        CHECK(lume_decode_ingress_push_au(s.in, s.seq++, now_us(), i == 0 ? g_key : g_p,
                                          i == 0 ? g_key_len : g_p_len) == 0);
    }
    PushCall pc = {s.in, s.seq++, -999};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, push_p_main, &pc) == 0);
    WAIT_FOR(fake_stats().dequeue_input_calls >= 5);
    uint64_t t0 = now_us();
    CHECK(lume_decode_ingress_change_visibility(s.in, LUME_TILE_HIDDEN) == 0);
    uint64_t hide_us = now_us() - t0;
    pthread_join(th, NULL);
    CHECK(pc.rc == LUME_QOS_AU_HIDDEN);
    CHECK(hide_us < 45000u);
    lume_decode_ingress_stop(s.in);
    lume_frame_pool_destroy(pool);
    CHECK(lume_decode_ingress_destroy(s.in) == 0);
    pthread_mutex_destroy(&s.mu);
    check_no_leaks("warmup hide responsive");
}

/* RK3566 OMX has 4 input buffers and stalls ~60-80 ms on in-band resolution
 * changes (e.g. AirPlay portrait <-> landscape) well after warm-up ends.
 * Steady-state -EAGAIN backpressure within the bounded retry budget must not
 * close the QoS gate or drop open-GOP P-frames. */
static void test_steady_state_backpressure_no_gate(void) {
    fake_ndk_reset();
    fake_ndk_set_decode_us(1000);
    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    Sender s;
    memset(&s, 0, sizeof s);
    pthread_mutex_init(&s.mu, NULL);
    s.seq = 1;
    LumeDecodeIngressConfig cfg = config(&s, LUME_CODEC_H264, W, H, LUME_TILE_FOCUS);
    CHECK(lume_decode_ingress_create_paced(&cfg, pool, NULL, NULL, &s.in) == 0);
    /* Push past WARMUP_INPUTS (32) so steady-state backpressure path is exercised. */
    for (int i = 0; i < 36; ++i) {
        CHECK(lume_decode_ingress_push_au(s.in, s.seq++, now_us(), i == 0 ? g_key : g_p,
                                          i == 0 ? g_key_len : g_p_len) == 0);
    }
    LumeDecodeIngressStats st;
    WAIT_FOR((lume_decode_ingress_get_stats(s.in, &st), st.frames_submitted == 36));
    uint32_t idr_before = requests(&s, LUME_QOS_IDR_DECODE_ERROR);

    /* Simulate a 35 ms RK3566 OMX stall (> 4 ms put_au slice) across FAKE_OUT_BUFS=4. */
    fake_ndk_set_decode_us(35000);
    for (int i = 0; i < 6; ++i) {
        CHECK(lume_decode_ingress_push_au(s.in, s.seq++, now_us(), g_p, g_p_len) == 0);
    }
    WAIT_FOR((lume_decode_ingress_get_stats(s.in, &st), st.frames_submitted == 42));
    CHECK(st.qos.decode_errors == 0 && st.decoder_rejected == 0);
    CHECK(requests(&s, LUME_QOS_IDR_DECODE_ERROR) == idr_before);
    lume_decode_ingress_stop(s.in);
    lume_frame_pool_destroy(pool);
    CHECK(lume_decode_ingress_destroy(s.in) == 0);
    pthread_mutex_destroy(&s.mu);
    check_no_leaks("steady state backpressure");
}

static void* delayed_request_stop_thread(void* arg) {
    LumeDecodeIngress* in = arg;
    struct timespec nap = {0, 15000000L}; /* 15 ms */
    nanosleep(&nap, NULL);
    lume_decode_ingress_request_stop(in);
    return NULL;
}

static void test_request_stop_aborts_backpressure(void) {
    fake_ndk_reset();
    fake_ndk_set_decode_us(500000); /* saturate FAKE_OUT_BUFS=4 well past 100 ms budget */
    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    Sender s;
    memset(&s, 0, sizeof s);
    pthread_mutex_init(&s.mu, NULL);
    s.seq = 1;
    LumeDecodeIngressConfig cfg = config(&s, LUME_CODEC_H264, W, H, LUME_TILE_FOCUS);
    CHECK(lume_decode_ingress_create_paced(&cfg, pool, NULL, NULL, &s.in) == 0);
    /* Fill all 4 fake input/output slots so the 5th AU hits persistent -EAGAIN. */
    for (int i = 0; i < 4; ++i) {
        CHECK(lume_decode_ingress_push_au(s.in, s.seq++, now_us(), i == 0 ? g_key : g_p,
                                          i == 0 ? g_key_len : g_p_len) == 0);
    }
    pthread_t stopper;
    CHECK(pthread_create(&stopper, NULL, delayed_request_stop_thread, s.in) == 0);
    uint64_t t0 = now_us();
    int rc = lume_decode_ingress_push_au(s.in, s.seq++, now_us(), g_p, g_p_len);
    uint64_t elapsed_us = now_us() - t0;
    pthread_join(stopper, NULL);
    CHECK(rc == -EINVAL);
    CHECK(elapsed_us < 80000u); /* exited promptly on request_stop rather than waiting 100 ms */
    fake_ndk_set_decode_us(1000);
    lume_decode_ingress_stop(s.in);
    lume_frame_pool_destroy(pool);
    CHECK(lume_decode_ingress_destroy(s.in) == 0);
    pthread_mutex_destroy(&s.mu);
    check_no_leaks("request stop aborts backpressure");
}

/* Issue #42: short-grace warm decoder retention for recently active HEVC tiles. */
extern _Atomic uint64_t lume_decode_ingress_test_warm_grace_us;

static const uint8_t k_hevc_idr[] = {0, 0, 0, 1, 0x26, 0x01, 0xAF, 0x5A, 0x5A};
static const uint8_t k_hevc_p[] = {0, 0, 0, 1, 0x02, 0x01, 0xD0, 0x5A, 0x5A};

static void on_idr_any(void* ctx, uint32_t tile, uint32_t reason, uint32_t attempt) {
    Sender* s = ctx;
    (void)tile;
    (void)attempt;
    pthread_mutex_lock(&s->mu);
    if (reason < 5) {
        s->requests[reason]++;
    }
    pthread_mutex_unlock(&s->mu);
}

static bool rig_open_codec(Rig* r, uint32_t tile_id, uint32_t codec, uint32_t w, uint32_t h, LumeTileVisibility vis) {
    memset(r, 0, sizeof *r);
    pthread_mutex_init(&r->s.mu, NULL);
    r->s.seq = 1;
    if (lume_frame_pool_create(tile_id, LUME_FRAME_POOL_MAX_IN_FLIGHT, &r->pool) != LUME_POOL_OK) {
        return false;
    }
    LumeDecodeIngressConfig cfg = config(&r->s, codec, w, h, vis);
    cfg.tile_id = tile_id;
    cfg.request_idr = on_idr_any;
    if (lume_decode_ingress_create(&cfg, r->pool, &r->s.in) != 0) {
        lume_frame_pool_destroy(r->pool);
        return false;
    }
    return true;
}

static int rig_push_hevc(Rig* r, bool key) {
    return lume_decode_ingress_push_au(r->s.in, r->s.seq++, now_us(), key ? k_hevc_idr : k_hevc_p,
                                       key ? sizeof k_hevc_idr : sizeof k_hevc_p);
}

static void test_hevc_warm_resume(void) {
    fake_ndk_reset();
    atomic_store(&lume_decode_ingress_test_warm_grace_us, 0u);
    Rig r;
    CHECK(rig_open_codec(&r, TILE, LUME_CODEC_H265, W, H, LUME_TILE_FOCUS));
    CHECK(rig_push_hevc(&r, true) == 0);
    CHECK(rig_push_hevc(&r, false) == 0);
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    CHECK(rig_take(&r, &d, &tok, 500000));
    lume_frame_pool_release(r.pool, tok);

    /* Hide: decoder stays warm (flushed), zero images/AHBs pinned, zero decode work. */
    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_HIDDEN);
    FakeNdkStats f0 = fake_stats();
    CHECK(f0.codecs_live == 1 && f0.codec_creates == 1 && f0.codec_flushes == 1);
    CHECK(f0.ahb_live == 0 && f0.images_live == 0);
    CHECK(rig_push_hevc(&r, true) == LUME_QOS_AU_HIDDEN);
    CHECK(rig_push_hevc(&r, false) == LUME_QOS_AU_HIDDEN);
    sleep_us(25000);
    FakeNdkStats f1 = fake_stats();
    CHECK(f1.inputs_decoded == f0.inputs_decoded);
    CHECK(f1.dequeue_output_calls == f0.dequeue_output_calls);
    CHECK(lume_frame_pool_consume_latest(r.pool, &d, &tok) != LUME_POOL_OK);

    /* Resume within grace: reuses warm decoder, asks for IDR, gates non-IRAP, 0 stale/corrupt. */
    uint32_t idr_before = requests(&r.s, LUME_QOS_IDR_RESUME);
    uint64_t resume_min_seq = r.s.seq;
    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_FOCUS);
    CHECK(requests(&r.s, LUME_QOS_IDR_RESUME) == idr_before + 1);
    CHECK(fake_stats().codec_creates == 1 && fake_stats().codecs_live == 1);
    CHECK(rig_push_hevc(&r, false) == LUME_QOS_AU_GATED); /* pre-IDR delta refused */
    CHECK(rig_push_hevc(&r, true) == 0);
    CHECK(rig_take(&r, &d, &tok, 500000));
    FakeAhbInfo info;
    CHECK(d.frame_seq >= resume_min_seq);
    CHECK(fake_ndk_ahb_info((void*)(uintptr_t)d.native_handle, &info) && !info.corrupt);
    lume_frame_pool_release(r.pool, tok);
    LumeDecodeIngressStats st = rig_stats(&r);
    CHECK(st.qos.resumes == 1 && st.qos.decode_errors == 0 && fake_stats().corrupt_rendered == 0);

    /* Flush error during HEVC hide falls back cleanly to suspend + cold reopen on resume. */
    fake_ndk_inject(FAKE_FAULT_FLUSH, 1);
    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_HIDDEN);
    CHECK(fake_stats().codecs_live == 0);
    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_FOCUS);
    CHECK(fake_stats().codecs_live == 1 && fake_stats().codec_creates == 2);
    CHECK(rig_push_hevc(&r, true) == 0);
    CHECK(rig_take(&r, &d, &tok, 500000));
    lume_frame_pool_release(r.pool, tok);
    rig_close(&r, "hevc warm resume");
}

static void test_hevc_warm_grace_expiry(void) {
    fake_ndk_reset();
    atomic_store(&lume_decode_ingress_test_warm_grace_us, 80000u);
    Rig r;
    CHECK(rig_open_codec(&r, TILE, LUME_CODEC_H265, W, H, LUME_TILE_FOCUS));
    CHECK(rig_push_hevc(&r, true) == 0);
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    CHECK(rig_take(&r, &d, &tok, 500000));
    lume_frame_pool_release(r.pool, tok);

    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_HIDDEN);
    CHECK(fake_stats().codecs_live == 1);
    WAIT_FOR(fake_stats().codecs_live == 0);
    CHECK(fake_stats().codecs_live == 0 && fake_stats().ahb_live == 0 && fake_stats().images_live == 0);

    /* Resume after grace expiry reopens cleanly and delivers a fresh IRAP frame. */
    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_FOCUS);
    CHECK(fake_stats().codecs_live == 1 && fake_stats().codec_creates == 2);
    CHECK(rig_push_hevc(&r, true) == 0);
    CHECK(rig_take(&r, &d, &tok, 500000));
    lume_frame_pool_release(r.pool, tok);
    atomic_store(&lume_decode_ingress_test_warm_grace_us, 0u);
    rig_close(&r, "hevc warm grace expiry");
}

typedef struct ToggleWorker {
    LumeDecodeIngress* in;
    unsigned rounds;
} ToggleWorker;

static void* toggle_worker_main(void* arg) {
    ToggleWorker* w = arg;
    for (unsigned i = 0; i < w->rounds; ++i) {
        CHECK(lume_decode_ingress_change_visibility(w->in, LUME_TILE_HIDDEN) == 0);
        sleep_us((i % 3u) * 500u);
        CHECK(lume_decode_ingress_change_visibility(w->in, LUME_TILE_FOCUS) == 0);
    }
    return NULL;
}

static void test_hevc_warm_pressure_reclaim(void) {
    fake_ndk_reset();
    atomic_store(&lume_decode_ingress_test_warm_grace_us, 0u);
    Rig a, b, c;
    CHECK(rig_open_codec(&a, 1, LUME_CODEC_H265, W, H, LUME_TILE_FOCUS));
    CHECK(rig_open_codec(&b, 2, LUME_CODEC_H265, 1280, 720, LUME_TILE_HIDDEN));
    CHECK(fake_stats().codecs_live == 1 && fake_stats().codec_creates == 1);

    /* Tile A hides -> warm. Tile B wakes cold -> must reclaim A's warm decoder first. */
    lume_decode_ingress_set_visibility(a.s.in, LUME_TILE_HIDDEN);
    CHECK(fake_stats().codecs_live == 1);
    lume_decode_ingress_set_visibility(b.s.in, LUME_TILE_PERIPHERAL);
    CHECK(fake_stats().codecs_live == 1 && fake_stats().codec_creates == 2);

    /* Both A and B active, then both hide -> warm cap stays at 1 (never pins both). */
    lume_decode_ingress_set_visibility(a.s.in, LUME_TILE_FOCUS);
    CHECK(fake_stats().codecs_live == 2 && fake_stats().codec_creates == 3);
    lume_decode_ingress_set_visibility(a.s.in, LUME_TILE_HIDDEN);
    CHECK(fake_stats().codecs_live == 2);
    lume_decode_ingress_set_visibility(b.s.in, LUME_TILE_HIDDEN);
    CHECK(fake_stats().codecs_live == 1);

    /* Starting a new visible H.264 tile also reclaims the parked warm HEVC decoder. */
    CHECK(rig_open_codec(&c, 3, LUME_CODEC_H264, 1280, 720, LUME_TILE_PERIPHERAL));
    CHECK(fake_stats().codecs_live == 1 && fake_stats().codec_creates == 4);

    /* Concurrent cross-tile hide/wake stress under sanitizers. */
    ToggleWorker wa = {a.s.in, 24}, wb = {b.s.in, 24};
    pthread_t ta, tb;
    CHECK(pthread_create(&ta, NULL, toggle_worker_main, &wa) == 0);
    CHECK(pthread_create(&tb, NULL, toggle_worker_main, &wb) == 0);
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);

    /* Hide while warm and stop/destroy cleanly: zero leaks. */
    lume_decode_ingress_set_visibility(a.s.in, LUME_TILE_HIDDEN);
    lume_decode_ingress_stop(c.s.in);
    lume_frame_pool_destroy(c.pool);
    CHECK(lume_decode_ingress_destroy(c.s.in) == 0);
    pthread_mutex_destroy(&c.s.mu);
    lume_decode_ingress_stop(b.s.in);
    lume_frame_pool_destroy(b.pool);
    CHECK(lume_decode_ingress_destroy(b.s.in) == 0);
    pthread_mutex_destroy(&b.s.mu);
    lume_decode_ingress_stop(a.s.in);
    lume_frame_pool_destroy(a.pool);
    CHECK(lume_decode_ingress_destroy(a.s.in) == 0);
    pthread_mutex_destroy(&a.s.mu);
    check_no_leaks("hevc warm pressure reclaim");
}

static void test_h264_hide_unchanged(void) {
    fake_ndk_reset();
    Rig r;
    CHECK(rig_open_codec(&r, TILE, LUME_CODEC_H264, W, H, LUME_TILE_FOCUS));
    CHECK(rig_push(&r, true) == 0);
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    CHECK(rig_take(&r, &d, &tok, 500000));
    lume_frame_pool_release(r.pool, tok);

    /* H.264 still destroys the decoder immediately on hide (not kept warm). */
    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_HIDDEN);
    FakeNdkStats f = fake_stats();
    CHECK(f.codecs_live == 0 && f.codec_flushes == 0 && f.codec_creates == 1);
    lume_decode_ingress_set_visibility(r.s.in, LUME_TILE_FOCUS);
    f = fake_stats();
    CHECK(f.codecs_live == 1 && f.codec_creates == 2);
    rig_close(&r, "h264 hide unchanged");
}

int main(void) {
    build_aus();
    lume_decode_ingress_test_hook = toggle_hook;
    test_refusals();
    test_low_latency_fallback();
    test_low_latency_retry_rejects_software_codec();
    test_warmup_no_lock_inversion();
    test_steady_state_backpressure_no_gate();
    test_request_stop_aborts_backpressure();
    test_start_hidden();
    test_hevc_warm_resume();
    test_hevc_warm_grace_expiry();
    test_hevc_warm_pressure_reclaim();
    test_h264_hide_unchanged();
    test_destroy_waits_for_release();
    test_rapid_toggle_no_stale_frame();
    test_concurrent_hide_wake();
    test_resume_needs_accepted_frame();
    test_saturated_release();
    test_codec_recovery(false);
    test_codec_recovery(true);
    test_error_backoff();
    test_opaque_stride_zero();
    test_upward_resize();
    test_pipeline();
    if (g_failures != 0) {
        fprintf(stderr, "test_mediacodec_ingress: %d check(s) failed\n", g_failures);
        return 1;
    }
    printf("test_mediacodec_ingress: all checks passed\n");
    return 0;
}
