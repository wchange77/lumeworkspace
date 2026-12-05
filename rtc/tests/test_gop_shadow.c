/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Unit and concurrency tests for zero-install 1-GOP shadow buffer (<= 4 MiB)
 * and non-output fast catch-up on hidden -> visible:
 *  1. Standalone 1-GOP shadow buffer: SPS/PPS/VPS caching, IDR overwrite,
 *     4 MiB hard cap enforcement without OOM, and gap discard.
 *  2. Fast catch-up on MediaCodec (fake NDK) with a zero-install source that
 *     ignores IDR_REQUEST: < 100 ms resume latency, 0 green/corrupt frames,
 *     0 intermediate stale frames leaked into LumeFramePool, exact media_pts_us.
 *  3. Fast catch-up on portable "cpu_shm" backend.
 *  4. Concurrent hide/resume + producer + renderer stress test under ASan/UBSan.
 */

#define _POSIX_C_SOURCE 200809L

#include "fake_ndk.h"
#include "lume_decode_ingress.h"
#include "lume_frame_ingress.h"
#include "lume_gop_shadow.h"
#include "lume_rtc_wire.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_failures = 0;

#define CHECK(expr)                                                               \
    do {                                                                          \
        if (!(expr)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            g_failures++;                                                         \
        }                                                                         \
    } while (0)

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void sleep_us(uint64_t us) {
    struct timespec ts = {(time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static bool wait_pool_frame(LumeFramePool* pool, LumeFrameDescriptor* d, LumeFrameToken* tok) {
    uint64_t end = now_us() + 2000000u;
    while (now_us() < end) {
        if (lume_frame_pool_consume_latest(pool, d, tok) == LUME_POOL_OK) {
            return true;
        }
        sleep_us(500u);
    }
    return false;
}

static const uint8_t k_h264_ps_only[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0, 0, 0, 1, 0x68, 0xEE, 0x3C};
static const uint8_t k_h264_idr_only[] = {0, 0, 0, 1, 0x65, 0x88, 0x11, 0x22, 0x33};
static const uint8_t k_h264_idr[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0, 0, 1, 0x68, 0xEE,
                                     0, 0, 1, 0x65, 0x88, 0x44, 0x55};
static const uint8_t k_h264_p[] = {0, 0, 0, 1, 0x41, 0x9A, 0x55, 0x66};
static const uint8_t k_hevc_idr[] = {0, 0, 0, 1, 0x26, 0x01, 0xAF, 0x5A, 0x5A};
static const uint8_t k_hevc_p[] = {0, 0, 0, 1, 0x02, 0x01, 0xD0, 0x5A, 0x5A};

static void noop_idr(void* ctx, uint32_t tile_id, uint32_t reason, uint32_t attempt) {
    (void)ctx;
    (void)tile_id;
    (void)reason;
    (void)attempt;
    /* Zero-install source ignores IDR requests. */
}

static void test_shadow_buffer_bounds_and_semantics(void) {
    LumeGopShadow* s = NULL;
    /* Reject > 4 MiB ceiling. */
    CHECK(lume_gop_shadow_create(LUME_GOP_SHADOW_MAX_BYTES + 1u, &s) == -EINVAL && s == NULL);
    CHECK(lume_gop_shadow_create(0u, &s) == 0 && s != NULL);

    /* Parameter-set-only AU cached and prepended to an IDR without SPS/PPS. */
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 1u, 100u, 1000u, k_h264_ps_only, sizeof k_h264_ps_only) == 0);
    CHECK(!lume_gop_shadow_has_gop(s));
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 2u, 200u, 2000u, k_h264_idr_only, sizeof k_h264_idr_only) == 0);
    CHECK(lume_gop_shadow_has_gop(s));

    LumeGopShadowSnapshot snap;
    CHECK(lume_gop_shadow_snapshot(s, &snap) == 0);
    CHECK(snap.count == 1u && snap.target_seq == 2u);
    CHECK(snap.frames[0].len == sizeof k_h264_ps_only + sizeof k_h264_idr_only);
    CHECK(memcmp(snap.data, k_h264_ps_only, sizeof k_h264_ps_only) == 0);
    lume_gop_shadow_snapshot_free(&snap);

    /* Append deltas, then overwrite cleanly with a newer IDR. */
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 3u, 300u, 3000u, k_h264_p, sizeof k_h264_p) == 0);
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 4u, 400u, 4000u, k_h264_p, sizeof k_h264_p) == 0);
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 5u, 500u, 5000u, k_h264_idr, sizeof k_h264_idr) == 0);
    LumeGopShadowStats st;
    lume_gop_shadow_get_stats(s, &st);
    CHECK(st.frame_count == 1u && st.gops_overwritten == 1u && st.bytes_used == sizeof k_h264_idr);

    /* Sequence gap discards broken GOP. */
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 9u, 900u, 9000u, k_h264_p, sizeof k_h264_p) == 0);
    CHECK(!lume_gop_shadow_has_gop(s));

    /* Hard 4 MiB memory cap: 5 x 1 MiB frames MUST overflow safely at frame 5 without OOM. */
    size_t chunk = 1024u * 1024u;
    uint8_t* big_idr = malloc(chunk);
    uint8_t* big_p = malloc(chunk);
    CHECK(big_idr != NULL && big_p != NULL);
    memset(big_idr, 0x5A, chunk);
    memcpy(big_idr, k_h264_idr, sizeof k_h264_idr);
    memset(big_p, 0x5A, chunk);
    memcpy(big_p, k_h264_p, sizeof k_h264_p);

    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 100u, 100u, 100u, big_idr, chunk) == 0);
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 101u, 101u, 101u, big_p, chunk) == 0);
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 102u, 102u, 102u, big_p, chunk) == 0);
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 103u, 103u, 103u, big_p, chunk) == 0);
    lume_gop_shadow_get_stats(s, &st);
    CHECK(st.bytes_used == LUME_GOP_SHADOW_MAX_BYTES && st.frame_count == 4u);

    /* 5th MiB exceeds 4 MiB ceiling -> -ENOSPC and GOP safely discarded! */
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 104u, 104u, 104u, big_p, chunk) == -ENOSPC);
    CHECK(!lume_gop_shadow_has_gop(s));
    lume_gop_shadow_get_stats(s, &st);
    CHECK(st.bytes_used == 0u && st.gops_overflow_dropped == 1u);

    /* Next IDR recovers immediately. */
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 105u, 105u, 105u, k_h264_idr, sizeof k_h264_idr) == 0);
    CHECK(lume_gop_shadow_has_gop(s));

    free(big_idr);
    free(big_p);
    lume_gop_shadow_destroy(s);
}

/* P1-5 regression: split VPS/SPS/PPS caching + mid-GOP param-only AU continuity. */
static void test_split_param_sets_and_mid_gop_params(void) {
    static const uint8_t h265_vps[] = {0, 0, 0, 1, 0x40, 0x01, 0xAA, 0xBB};
    static const uint8_t h265_sps[] = {0, 0, 0, 1, 0x42, 0x01, 0xCC, 0xDD};
    static const uint8_t h265_pps[] = {0, 0, 0, 1, 0x44, 0x01, 0xEE};
    static const uint8_t h265_idr_bare[] = {0, 0, 0, 1, 0x26, 0x01, 0xAF, 0x99};
    static const uint8_t h264_sps_only[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28};
    static const uint8_t h264_pps_only[] = {0, 0, 0, 1, 0x68, 0xEE, 0x3C};
    static const uint8_t h264_sps_plus_idr[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0, 0, 1, 0x65, 0x88, 0x77};

    LumeGopShadow* s = NULL;
    CHECK(lume_gop_shadow_create(0u, &s) == 0);

    /* 1. H.265 split VPS + SPS + PPS arrive in separate AUs without overwriting each other. */
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H265, 1u, 10u, 100u, h265_vps, sizeof h265_vps) == 0);
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H265, 2u, 20u, 200u, h265_sps, sizeof h265_sps) == 0);
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H265, 3u, 30u, 300u, h265_pps, sizeof h265_pps) == 0);
    CHECK(!lume_gop_shadow_has_gop(s));
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H265, 4u, 40u, 400u, h265_idr_bare, sizeof h265_idr_bare) == 0);
    CHECK(lume_gop_shadow_has_gop(s));

    LumeGopShadowSnapshot snap;
    CHECK(lume_gop_shadow_snapshot(s, &snap) == 0);
    size_t want_len = sizeof h265_vps + sizeof h265_sps + sizeof h265_pps + sizeof h265_idr_bare;
    CHECK(snap.count == 1u && snap.frames[0].len == want_len);
    size_t off = 0u;
    CHECK(memcmp(snap.data + off, h265_vps, sizeof h265_vps) == 0);
    off += sizeof h265_vps;
    CHECK(memcmp(snap.data + off, h265_sps, sizeof h265_sps) == 0);
    off += sizeof h265_sps;
    CHECK(memcmp(snap.data + off, h265_pps, sizeof h265_pps) == 0);
    off += sizeof h265_pps;
    CHECK(memcmp(snap.data + off, h265_idr_bare, sizeof h265_idr_bare) == 0);
    lume_gop_shadow_snapshot_free(&snap);

    /* 2. H.264 split SPS + PPS, then IDR carrying only SPS -> missing PPS is still prepended! */
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 10u, 100u, 1000u, h264_sps_only, sizeof h264_sps_only) == 0);
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 11u, 110u, 1100u, h264_pps_only, sizeof h264_pps_only) == 0);
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 12u, 120u, 1200u, h264_sps_plus_idr, sizeof h264_sps_plus_idr) == 0);
    CHECK(lume_gop_shadow_snapshot(s, &snap) == 0);
    CHECK(snap.frames[0].len == sizeof h264_pps_only + sizeof h264_sps_plus_idr);
    CHECK(memcmp(snap.data, h264_pps_only, sizeof h264_pps_only) == 0);
    CHECK(memcmp(snap.data + sizeof h264_pps_only, h264_sps_plus_idr, sizeof h264_sps_plus_idr) == 0);
    lume_gop_shadow_snapshot_free(&snap);

    /* 3. Mid-GOP param-only AU preserves last_seq continuity for subsequent P-frames. */
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 20u, 200u, 2000u, k_h264_idr, sizeof k_h264_idr) == 0);
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 21u, 210u, 2100u, k_h264_p, sizeof k_h264_p) == 0);
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 22u, 220u, 2200u, k_h264_ps_only, sizeof k_h264_ps_only) == 0);
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 23u, 230u, 2300u, k_h264_p, sizeof k_h264_p) == 0);
    CHECK(lume_gop_shadow_has_gop(s));
    CHECK(lume_gop_shadow_snapshot(s, &snap) == 0);
    CHECK(snap.count == 3u && snap.target_seq == 23u);
    CHECK(snap.frames[0].seq == 20u && snap.frames[1].seq == 21u && snap.frames[2].seq == 23u);
    lume_gop_shadow_snapshot_free(&snap);

    /* 4. Sequence gap before a mid-GOP param-only AU cleanly discards the broken GOP. */
    CHECK(lume_gop_shadow_push(s, LUME_CODEC_H264, 30u, 300u, 3000u, k_h264_ps_only, sizeof k_h264_ps_only) == 0);
    CHECK(!lume_gop_shadow_has_gop(s));

    lume_gop_shadow_destroy(s);
}

static void run_fast_catchup_scenario(const char* backend, LumeHandleKind expected_kind) {
    if (strcmp(backend, "mediacodec") == 0) {
        fake_ndk_reset();
        fake_ndk_set_decode_us(500u); /* 0.5 ms per frame decode */
    }

    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(4u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);

    LumeDecodeIngressConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.backend = backend;
    cfg.tile_id = 4u;
    cfg.codec = LUME_CODEC_H264;
    cfg.width = 1280u;
    cfg.height = 720u;
    cfg.initial = LUME_TILE_FOCUS;
    cfg.request_idr = noop_idr;
    cfg.enable_gop_shadow = true;

    LumeDecodeIngress* in = NULL;
    CHECK(lume_decode_ingress_create(&cfg, pool, &in) == 0);

    /* Warm up visible stream: IDR(1), P(2..4). */
    for (uint64_t seq = 1u; seq <= 4u; ++seq) {
        const uint8_t* au = (seq == 1u) ? k_h264_idr : k_h264_p;
        size_t len = (seq == 1u) ? sizeof k_h264_idr : sizeof k_h264_p;
        CHECK(lume_decode_ingress_push_au_pts(in, seq, now_us(), seq * 33333u, au, len) == 0);
    }
    LumeFrameDescriptor d;
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    CHECK(wait_pool_frame(pool, &d, &tok) && d.frame_seq >= 1u);
    CHECK(d.handle_kind == expected_kind);
    CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);

    /* Hide tile: hardware decoder stops while zero-install source keeps streaming GOP 2 (seq 5..19). */
    lume_decode_ingress_set_visibility(in, LUME_TILE_HIDDEN);
    sleep_us(15000u);
    FakeNdkStats f_before;
    if (strcmp(backend, "mediacodec") == 0) {
        fake_ndk_get_stats(&f_before);
        CHECK(f_before.codecs_live == 0 && f_before.ahb_live == 0);
    }

    uint64_t target_media_pts = 0;
    for (uint64_t seq = 5u; seq <= 19u; ++seq) {
        const uint8_t* au = (seq == 5u) ? k_h264_idr : k_h264_p;
        size_t len = (seq == 5u) ? sizeof k_h264_idr : sizeof k_h264_p;
        uint64_t mpts = 500000000ull + seq * 33333ull;
        if (seq == 19u) {
            target_media_pts = mpts;
        }
        CHECK(lume_decode_ingress_push_au_pts(in, seq, now_us(), mpts, au, len) == LUME_QOS_AU_HIDDEN);
    }

    if (strcmp(backend, "mediacodec") == 0) {
        FakeNdkStats f_hidden;
        fake_ndk_get_stats(&f_hidden);
        /* Zero hardware decode work while hidden! */
        CHECK(f_hidden.inputs_decoded == f_before.inputs_decoded);
    }

    /* hidden -> visible WITHOUT any new IDR from the source: fast catch-up replays GOP [5..19]. */
    LumeFramePoolStats ps_before;
    lume_frame_pool_get_stats(pool, &ps_before);
    uint64_t t_resume = now_us();
    lume_decode_ingress_set_visibility(in, LUME_TILE_FOCUS);

    CHECK(wait_pool_frame(pool, &d, &tok));
    uint64_t resume_elapsed_us = now_us() - t_resume;

    /* Assert < 100 ms resume latency, ZERO intermediate frames (5..18) in pool, exact target seq & PTS! */
    CHECK(resume_elapsed_us < 100000u);
    CHECK(d.frame_seq == 19u);
    CHECK(d.media_pts_us == target_media_pts);
    CHECK(d.handle_kind == expected_kind);

    LumeFramePoolStats ps_after;
    lume_frame_pool_get_stats(pool, &ps_after);
    /* Exactly ONE new frame (seq 19) entered LumeFramePool during catch-up! */
    CHECK(ps_after.submitted_total == ps_before.submitted_total + 1u);

    if (strcmp(backend, "mediacodec") == 0) {
        FakeAhbInfo info;
        CHECK(fake_ndk_ahb_info((void*)(uintptr_t)d.native_handle, &info));
        CHECK(!info.corrupt && info.seq == 19u && info.refs > 0);
        FakeNdkStats f_after;
        fake_ndk_get_stats(&f_after);
        CHECK(f_after.corrupt_rendered == 0);
        /* Non-output fast-forward decoded all 15 frames [5..19] while rendering ONLY frame 19! */
        CHECK(f_after.inputs_decoded == f_before.inputs_decoded + 15u);
        CHECK(f_after.frames_rendered == f_before.frames_rendered + 1u);
    }
    CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);

    /* Next live P-frame (seq 20) decodes cleanly right on top of caught-up reference state! */
    CHECK(lume_decode_ingress_push_au_pts(in, 20u, now_us(), 500000000ull + 20u * 33333ull,
                                          k_h264_p, sizeof k_h264_p) == 0);
    CHECK(wait_pool_frame(pool, &d, &tok) && d.frame_seq == 20u);
    CHECK(d.media_pts_us == 500000000ull + 20u * 33333ull);
    CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);

    LumeDecodeIngressStats ist;
    lume_decode_ingress_get_stats(in, &ist);
    CHECK(ist.shadow_catchups == 1u && ist.shadow_catchup_frames == 15u);
    CHECK(ist.qos.resumes == 1u && ist.qos.resume_max_us < 100000u);

    lume_decode_ingress_stop(in);
    lume_frame_pool_destroy(pool);
    CHECK(lume_decode_ingress_destroy(in) == 0);
    if (strcmp(backend, "mediacodec") == 0) {
        FakeNdkStats f_end;
        fake_ndk_get_stats(&f_end);
        CHECK(f_end.ahb_live == 0 && f_end.images_live == 0 && f_end.codecs_live == 0 &&
              f_end.readers_live == 0 && f_end.corrupt_rendered == 0 && f_end.bad_calls == 0);
    }
    printf("gop_shadow (%s): fast catch-up 15 frames in %.2f ms (zero intermediate leaks, zero corrupt)\n",
           backend, (double)resume_elapsed_us / 1e3);
}

typedef struct StressCtx {
    LumeDecodeIngress* in;
    LumeFramePool* pool;
    atomic_bool stop;
    atomic_uint_fast64_t corrupt;
    atomic_uint_fast64_t shown;
} StressCtx;

static void* stress_producer(void* arg) {
    StressCtx* c = arg;
    uint64_t seq = 1;
    while (!atomic_load(&c->stop)) {
        bool key = ((seq - 1u) % 10u) == 0u;
        const uint8_t* au = key ? k_h264_idr : k_h264_p;
        size_t len = key ? sizeof k_h264_idr : sizeof k_h264_p;
        (void)lume_decode_ingress_push_au_pts(c->in, seq, now_us(), seq * 16667u, au, len);
        seq++;
        sleep_us(1500u);
    }
    return NULL;
}

static void* stress_renderer(void* arg) {
    StressCtx* c = arg;
    while (!atomic_load(&c->stop)) {
        LumeFrameDescriptor d;
        LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
        if (lume_frame_pool_consume_latest(c->pool, &d, &tok) == LUME_POOL_OK) {
            FakeAhbInfo info;
            if (!fake_ndk_ahb_info((void*)(uintptr_t)d.native_handle, &info) || info.corrupt) {
                atomic_fetch_add(&c->corrupt, 1u);
            }
            atomic_fetch_add(&c->shown, 1u);
            lume_frame_pool_release(c->pool, tok);
        }
        sleep_us(1000u);
    }
    return NULL;
}

static void test_concurrent_hide_resume_stress(void) {
    fake_ndk_reset();
    fake_ndk_set_decode_us(200u);

    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(8u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);

    LumeDecodeIngressConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.backend = "mediacodec";
    cfg.tile_id = 8u;
    cfg.codec = LUME_CODEC_H264;
    cfg.width = 1280u;
    cfg.height = 720u;
    cfg.initial = LUME_TILE_FOCUS;
    cfg.request_idr = noop_idr;
    cfg.enable_gop_shadow = true;

    StressCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.pool = pool;
    atomic_init(&ctx.stop, false);
    atomic_init(&ctx.corrupt, 0u);
    atomic_init(&ctx.shown, 0u);
    CHECK(lume_decode_ingress_create(&cfg, pool, &ctx.in) == 0);

    pthread_t prod_th, rend_th;
    CHECK(pthread_create(&prod_th, NULL, stress_producer, &ctx) == 0);
    CHECK(pthread_create(&rend_th, NULL, stress_renderer, &ctx) == 0);

    for (int i = 0; i < 40; ++i) {
        lume_decode_ingress_set_visibility(ctx.in, LUME_TILE_HIDDEN);
        sleep_us(6000u);
        lume_decode_ingress_set_visibility(ctx.in, (i & 1) ? LUME_TILE_PERIPHERAL : LUME_TILE_FOCUS);
        sleep_us(8000u);
    }

    atomic_store(&ctx.stop, true);
    pthread_join(prod_th, NULL);
    pthread_join(rend_th, NULL);

    lume_decode_ingress_stop(ctx.in);
    lume_frame_pool_destroy(pool);
    CHECK(lume_decode_ingress_destroy(ctx.in) == 0);

    FakeNdkStats f;
    fake_ndk_get_stats(&f);
    CHECK(atomic_load(&ctx.corrupt) == 0u && atomic_load(&ctx.shown) > 0u);
    CHECK(f.corrupt_rendered == 0 && f.bad_calls == 0 && f.ahb_live == 0 &&
          f.images_live == 0 && f.codecs_live == 0 && f.readers_live == 0);
}

typedef struct AbortRaceCtx {
    LumeDecodeIngress* in;
    LumeTileVisibility target;
} AbortRaceCtx;

static void* visibility_worker(void* arg) {
    AbortRaceCtx* c = arg;
    lume_decode_ingress_set_visibility(c->in, c->target);
    return NULL;
}

/* P1-3 & P2-3 regression: concurrent FOCUS(catchup)->HIDDEN->FOCUS clears min_render_seq and
 * never lets a subsequent wake bypass codec suspend/flush. */
static void test_aborted_catchup_and_concurrent_hide_focus_race(void) {
    fake_ndk_reset();
    fake_ndk_set_decode_us(1500u);

    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(9u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);

    LumeDecodeIngressConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.backend = "mediacodec";
    cfg.tile_id = 9u;
    cfg.codec = LUME_CODEC_H264;
    cfg.width = 640u;
    cfg.height = 360u;
    cfg.initial = LUME_TILE_HIDDEN;
    cfg.request_idr = noop_idr;
    cfg.enable_gop_shadow = true;

    LumeDecodeIngress* in = NULL;
    CHECK(lume_decode_ingress_create(&cfg, pool, &in) == 0);

    uint64_t seq = 1u;
    for (int round = 0; round < 16; ++round) {
        /* Build a 12-frame shadow GOP while hidden. */
        for (int f = 0; f < 12; ++f) {
            const uint8_t* au = (f == 0) ? k_h264_idr : k_h264_p;
            size_t len = (f == 0) ? sizeof k_h264_idr : sizeof k_h264_p;
            (void)lume_decode_ingress_push_au_pts(in, seq, now_us(), seq * 33333u, au, len);
            seq++;
        }
        /* Race FOCUS (starts catch-up) against HIDDEN + FOCUS! */
        AbortRaceCtx w1 = {in, LUME_TILE_FOCUS};
        AbortRaceCtx w2 = {in, LUME_TILE_HIDDEN};
        AbortRaceCtx w3 = {in, LUME_TILE_FOCUS};
        pthread_t t1, t2, t3;
        CHECK(pthread_create(&t1, NULL, visibility_worker, &w1) == 0);
        sleep_us(500u);
        CHECK(pthread_create(&t2, NULL, visibility_worker, &w2) == 0);
        sleep_us(500u);
        CHECK(pthread_create(&t3, NULL, visibility_worker, &w3) == 0);
        pthread_join(t1, NULL);
        pthread_join(t2, NULL);
        pthread_join(t3, NULL);

        /* Ensure visible at end of round and verify a fresh live IDR is NOT swallowed by stale min_render_seq! */
        lume_decode_ingress_set_visibility(in, LUME_TILE_FOCUS);
        uint64_t live_seq = seq++;
        uint64_t live_pts = 999000000ull + live_seq * 1000u;
        CHECK(lume_decode_ingress_push_au_pts(in, live_seq, now_us(), live_pts, k_h264_idr, sizeof k_h264_idr) == 0);
        LumeFrameDescriptor d;
        LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
        bool got_live = false;
        uint64_t end = now_us() + 1000000u;
        while (now_us() < end) {
            if (lume_frame_pool_consume_latest(pool, &d, &tok) == LUME_POOL_OK) {
                FakeAhbInfo info;
                CHECK(fake_ndk_ahb_info((void*)(uintptr_t)d.native_handle, &info) && !info.corrupt);
                uint64_t got_seq = d.frame_seq;
                uint64_t got_pts = d.media_pts_us;
                CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);
                if (got_seq == live_seq) {
                    CHECK(got_pts == live_pts);
                    got_live = true;
                    break;
                }
            }
            sleep_us(500u);
        }
        CHECK(got_live);
        lume_decode_ingress_set_visibility(in, LUME_TILE_HIDDEN);
    }

    lume_decode_ingress_stop(in);
    lume_frame_pool_destroy(pool);
    CHECK(lume_decode_ingress_destroy(in) == 0);
    FakeNdkStats f;
    fake_ndk_get_stats(&f);
    CHECK(f.corrupt_rendered == 0 && f.bad_calls == 0 && f.ahb_live == 0 &&
          f.images_live == 0 && f.codecs_live == 0 && f.readers_live == 0);
}

/* RK3566 composition: low-latency configure fallback + HEVC warm grace + 1-GOP fast catch-up. */
static void test_rk3566_low_latency_fallback_with_shadow_catchup(void) {
    fake_ndk_reset();
    fake_ndk_set_reject_low_latency(true);
    fake_ndk_set_decode_us(1500u);

    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(10u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);

    LumeDecodeIngressConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.backend = "mediacodec";
    cfg.tile_id = 10u;
    cfg.codec = LUME_CODEC_H265;
    cfg.width = 1920u;
    cfg.height = 1080u;
    cfg.initial = LUME_TILE_FOCUS;
    cfg.request_idr = noop_idr;
    cfg.enable_gop_shadow = true;

    LumeDecodeIngress* in = NULL;
    CHECK(lume_decode_ingress_create(&cfg, pool, &in) == 0);

    FakeNdkStats f0;
    fake_ndk_get_stats(&f0);
    CHECK(f0.codec_creates == 2 && f0.codecs_live == 1);
    CHECK(f0.configure_calls == 2 && f0.configure_low_latency_calls == 1);

    CHECK(lume_decode_ingress_push_au_pts(in, 1u, now_us(), 100000u, k_hevc_idr, sizeof k_hevc_idr) == 0);
    LumeFrameDescriptor d;
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    CHECK(wait_pool_frame(pool, &d, &tok));
    CHECK(d.frame_seq == 1u && d.media_pts_us == 100000u);
    CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);

    /* Hide: HEVC decoder parks warm, zero frames/AHBs pinned, shadow buffers incoming GOP with 0 decode. */
    lume_decode_ingress_set_visibility(in, LUME_TILE_HIDDEN);
    FakeNdkStats f1;
    fake_ndk_get_stats(&f1);
    CHECK(f1.codecs_live == 1 && f1.codec_flushes == 1 && f1.ahb_live == 0 && f1.images_live == 0);

    for (uint64_t seq = 2u; seq <= 7u; ++seq) {
        const uint8_t* au = (seq == 2u) ? k_hevc_idr : k_hevc_p;
        size_t len = (seq == 2u) ? sizeof k_hevc_idr : sizeof k_hevc_p;
        CHECK(lume_decode_ingress_push_au_pts(in, seq, now_us(), seq * 16667u, au, len) == LUME_QOS_AU_HIDDEN);
    }
    FakeNdkStats f2;
    fake_ndk_get_stats(&f2);
    CHECK(f2.inputs_decoded == f1.inputs_decoded);

    /* Wake within warm grace: reuses warm decoder (no reopen, no second low-latency probe) and catches up. */
    lume_decode_ingress_set_visibility(in, LUME_TILE_FOCUS);
    CHECK(wait_pool_frame(pool, &d, &tok));
    FakeAhbInfo info;
    CHECK(d.frame_seq == 7u && d.media_pts_us == 7u * 16667u);
    CHECK(fake_ndk_ahb_info((void*)(uintptr_t)d.native_handle, &info) && !info.corrupt);
    CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);

    FakeNdkStats f3;
    fake_ndk_get_stats(&f3);
    CHECK(f3.codec_creates == 2 && f3.configure_calls == 2 && f3.configure_low_latency_calls == 1);

    lume_decode_ingress_stop(in);
    lume_frame_pool_destroy(pool);
    CHECK(lume_decode_ingress_destroy(in) == 0);
    FakeNdkStats f4;
    fake_ndk_get_stats(&f4);
    CHECK(f4.corrupt_rendered == 0 && f4.bad_calls == 0 && f4.ahb_live == 0 &&
          f4.images_live == 0 && f4.codecs_live == 0 && f4.readers_live == 0);
}

/* Regression: 1-GOP shadow catch-up hitting -EAGAIN back-pressure (as on RK3566 warm-up)
 * must quiesce cleanly with concurrent codec recovery (reopen / CODEC_FAILED) and hide. */
static void* inject_fault_on_eagain(void* arg) {
    atomic_bool* stop = arg;
    while (!atomic_load(stop)) {
        FakeNdkStats st;
        fake_ndk_get_stats(&st);
        if (st.dequeue_input_calls >= 5) {
            fake_ndk_inject(FAKE_FAULT_DEQUEUE_OUTPUT, 1);
            fake_ndk_inject(FAKE_FAULT_FLUSH, 1);
            fake_ndk_inject(FAKE_FAULT_CONFIGURE, 8);
            break;
        }
        sleep_us(200u);
    }
    return NULL;
}

static void test_catchup_eagain_vs_recovery_and_hide(void) {
    /* Part A: output fault arrives after frame 5 hits -EAGAIN back-pressure, driving
     * recover_codec() -> failed flush -> codec suspend (d->codec = NULL) while
     * run_shadow_catchup() is retrying -EAGAIN across sleep_us(200). */
    for (int round = 0; round < 6; ++round) {
        fake_ndk_reset();
        fake_ndk_set_reject_low_latency(true);
        fake_ndk_set_decode_us(40000u);

        LumeFramePool* pool = NULL;
        CHECK(lume_frame_pool_create(11u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);

        LumeDecodeIngressConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.backend = "mediacodec";
        cfg.tile_id = 11u;
        cfg.codec = LUME_CODEC_H264;
        cfg.width = 640u;
        cfg.height = 360u;
        cfg.initial = LUME_TILE_HIDDEN;
        cfg.request_idr = noop_idr;
        cfg.enable_gop_shadow = true;

        LumeDecodeIngress* in = NULL;
        CHECK(lume_decode_ingress_create(&cfg, pool, &in) == 0);

        for (uint64_t seq = 1u; seq <= 8u; ++seq) {
            const uint8_t* au = (seq == 1u) ? k_h264_idr : k_h264_p;
            size_t len = (seq == 1u) ? sizeof k_h264_idr : sizeof k_h264_p;
            CHECK(lume_decode_ingress_push_au_pts(in, seq, now_us(), seq * 16667u, au, len) == LUME_QOS_AU_HIDDEN);
        }

        atomic_bool stop_inj = false;
        pthread_t inj_th;
        CHECK(pthread_create(&inj_th, NULL, inject_fault_on_eagain, &stop_inj) == 0);

        lume_decode_ingress_set_visibility(in, LUME_TILE_FOCUS);
        atomic_store(&stop_inj, true);
        pthread_join(inj_th, NULL);
        sleep_us(40000u);

        /* Hide + clear faults + wake + push a fresh IDR and confirm clean recovery. */
        fake_ndk_clear_faults();
        fake_ndk_set_decode_us(500u);
        lume_decode_ingress_set_visibility(in, LUME_TILE_HIDDEN);
        lume_decode_ingress_set_visibility(in, LUME_TILE_FOCUS);
        CHECK(lume_decode_ingress_push_au_pts(in, 100u, now_us(), 1000000u, k_h264_idr, sizeof k_h264_idr) == 0);
        LumeFrameDescriptor d;
        LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
        bool got_live = false;
        uint64_t end = now_us() + 1000000u;
        while (now_us() < end) {
            if (lume_frame_pool_consume_latest(pool, &d, &tok) == LUME_POOL_OK) {
                uint64_t got_seq = d.frame_seq;
                uint64_t got_pts = d.media_pts_us;
                CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);
                if (got_seq == 100u) {
                    CHECK(got_pts == 1000000u);
                    got_live = true;
                    break;
                }
            }
            sleep_us(500u);
        }
        CHECK(got_live);

        lume_decode_ingress_stop(in);
        lume_frame_pool_destroy(pool);
        CHECK(lume_decode_ingress_destroy(in) == 0);

        FakeNdkStats f;
        fake_ndk_get_stats(&f);
        CHECK(f.corrupt_rendered == 0 && f.bad_calls == 0 && f.ahb_live == 0 &&
              f.images_live == 0 && f.codecs_live == 0 && f.readers_live == 0);
    }

    /* Part B: concurrent HIDDEN during -EAGAIN catch-up stall never decodes after hide starts. */
    for (int round = 0; round < 8; ++round) {
        fake_ndk_reset();
        fake_ndk_set_decode_us(35000u);
        LumeFramePool* pool = NULL;
        CHECK(lume_frame_pool_create(12u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
        LumeDecodeIngressConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.backend = "mediacodec";
        cfg.tile_id = 12u;
        cfg.codec = LUME_CODEC_H264;
        cfg.width = 640u;
        cfg.height = 360u;
        cfg.initial = LUME_TILE_HIDDEN;
        cfg.request_idr = noop_idr;
        cfg.enable_gop_shadow = true;

        LumeDecodeIngress* in = NULL;
        CHECK(lume_decode_ingress_create(&cfg, pool, &in) == 0);
        for (uint64_t seq = 1u; seq <= 8u; ++seq) {
            const uint8_t* au = (seq == 1u) ? k_h264_idr : k_h264_p;
            size_t len = (seq == 1u) ? sizeof k_h264_idr : sizeof k_h264_p;
            CHECK(lume_decode_ingress_push_au_pts(in, seq, now_us(), seq * 16667u, au, len) == LUME_QOS_AU_HIDDEN);
        }

        AbortRaceCtx wake_ctx = {in, LUME_TILE_FOCUS};
        pthread_t th;
        CHECK(pthread_create(&th, NULL, visibility_worker, &wake_ctx) == 0);
        uint64_t wait_end = now_us() + 500000u;
        while (now_us() < wait_end) {
            FakeNdkStats st;
            fake_ndk_get_stats(&st);
            if (st.dequeue_input_calls >= 5) {
                break;
            }
            sleep_us(200u);
        }
        lume_decode_ingress_set_visibility(in, LUME_TILE_HIDDEN);
        FakeNdkStats fh0;
        fake_ndk_get_stats(&fh0);
        pthread_join(th, NULL);
        FakeNdkStats fh1;
        fake_ndk_get_stats(&fh1);
        CHECK(fh1.inputs_decoded == fh0.inputs_decoded && fh1.codecs_live == 0);

        lume_decode_ingress_stop(in);
        lume_frame_pool_destroy(pool);
        CHECK(lume_decode_ingress_destroy(in) == 0);
        FakeNdkStats f;
        fake_ndk_get_stats(&f);
        CHECK(f.corrupt_rendered == 0 && f.bad_calls == 0 && f.ahb_live == 0 &&
              f.images_live == 0 && f.codecs_live == 0 && f.readers_live == 0);
    }
}

int main(void) {
    test_shadow_buffer_bounds_and_semantics();
    test_split_param_sets_and_mid_gop_params();
    run_fast_catchup_scenario("mediacodec", LUME_HANDLE_AHARDWAREBUFFER);
    run_fast_catchup_scenario("cpu_shm", LUME_HANDLE_CPU_SHM);
    test_concurrent_hide_resume_stress();
    test_aborted_catchup_and_concurrent_hide_focus_race();
    test_rk3566_low_latency_fallback_with_shadow_catchup();
    test_catchup_eagain_vs_recovery_and_hide();

    if (g_failures != 0) {
        fprintf(stderr, "test_gop_shadow: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_gop_shadow: ALL PASSED\n");
    return 0;
}
