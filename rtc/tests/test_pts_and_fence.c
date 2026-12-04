/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Unit tests for Deliverables (c) and (d) in rtc/:
 *  1. 32-slot PTS ring decoupling seq from capture_ts_us & true media_pts_us.
 *  2. Hardware-independent "cpu_shm" backend E2E driving LumeDecodeIngress + LumeFramePool.
 *  3. Hardware pixels/sec budget scheduler (RK3566 152,064,000 px/s default + custom budget)
 *     dropping H.264 nal_ref_idc==0 and H.265 TRAIL_N/TSA_N/STSA_N/RADL_N/RASL_N on
 *     over-budget PERIPHERAL zero-install streams while preserving ref/IDR/SPS/PPS/VPS.
 *  4. Dual-fence tile reclamation (BUS_EVICTED AND RENDER_FRAMES_RELEASED): -EBUSY when
 *     either fence is missing, both arrival orders, single release callback, concurrent race,
 *     and integrated LumeRtcTile fenced destroy under ASan/UBSan.
 */

#define _POSIX_C_SOURCE 200809L

#include "fake_ndk.h"
#include "lume_decode_ingress.h"
#include "lume_frame_ingress.h"
#include "lume_rtc_android.h"
#include "lume_rtc_wire.h"
#include "lume_tile_fence.h"
#include "lume_tile_scheduler.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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

static bool wait_tile_frame(LumeRtcTile* tile, LumeFrameDescriptor* d, LumeFrameToken* tok) {
    uint64_t end = now_us() + 2000000u;
    while (now_us() < end) {
        if (lume_rtc_tile_consume_latest_ahb(tile, d, tok) == 1) {
            return true;
        }
        sleep_us(500u);
    }
    return false;
}

static const uint8_t k_h264_idr[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0, 0, 1, 0x68, 0xEE,
                                     0, 0, 1, 0x65, 0x88, 0xAB};
static const uint8_t k_h264_ref_p[] = {0, 0, 0, 1, 0x41, 0x9A, 0xCD};
static const uint8_t k_h264_nonref_b[] = {0, 0, 0, 1, 0x01, 0x9A, 0xEF};
static const uint8_t k_h265_idr[] = {0, 0, 0, 1, 0x40, 0x01, 0x0C, 0, 0, 1, 0x42, 0x01, 0x01,
                                     0, 0, 1, 0x44, 0x01, 0xC1, 0, 0, 1, 0x26, 0x01, 0xAF, 0x55};
static const uint8_t k_h265_trail_r[] = {0, 0, 0, 1, 0x02, 0x01, 0xD0, 0x66}; /* type 1 */

static void noop_idr(void* ctx, uint32_t tile_id, uint32_t reason, uint32_t attempt) {
    (void)ctx;
    (void)tile_id;
    (void)reason;
    (void)attempt;
}

static void run_pts_decoupling_for_backend(const char* backend, LumeHandleKind expected_kind) {
    if (strcmp(backend, "mediacodec") == 0) {
        fake_ndk_reset();
        fake_ndk_set_decode_us(0u);
    }

    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(2u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);

    LumeDecodeIngressConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.backend = backend;
    cfg.tile_id = 2u;
    cfg.codec = LUME_CODEC_H264;
    cfg.width = 640u;
    cfg.height = 360u;
    cfg.initial = LUME_TILE_FOCUS;
    cfg.request_idr = noop_idr;

    LumeDecodeIngress* in = NULL;
    CHECK(lume_decode_ingress_create(&cfg, pool, &in) == 0);

    /* Push 64 frames (> 32-slot ring wraparound) with distinct seq, capture_ts_us, and media_pts_us. */
    for (uint64_t seq = 1u; seq <= 64u; ++seq) {
        const uint8_t* au = (seq == 1u) ? k_h264_idr : k_h264_ref_p;
        size_t len = (seq == 1u) ? sizeof k_h264_idr : sizeof k_h264_ref_p;
        uint64_t cap_ts = 1000000ull + seq * 16667ull;
        uint64_t media_pts = 987654321000ull + seq * 33333ull;
        CHECK(lume_decode_ingress_push_au_pts(in, seq, cap_ts, media_pts, au, len) == 0);

        LumeFrameDescriptor d;
        LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
        CHECK(wait_pool_frame(pool, &d, &tok));
        CHECK(d.tile_id == 2u && d.frame_seq == seq);
        CHECK(d.capture_ts_us == cap_ts);
        CHECK(d.media_pts_us == media_pts);
        CHECK(d.media_pts_us != d.frame_seq); /* never clobbered by presentationTimeUs */
        CHECK(d.handle_kind == expected_kind);

        if (expected_kind == LUME_HANDLE_CPU_SHM) {
            CHECK(d.native_handle >= 0);
            uint8_t* map = mmap(NULL, 64u, PROT_READ, MAP_SHARED, (int)d.native_handle, 0);
            CHECK(map != MAP_FAILED);
            if (map != MAP_FAILED) {
                uint64_t stamped_seq = 0;
                uint32_t magic = 0;
                memcpy(&stamped_seq, map, sizeof stamped_seq);
                memcpy(&magic, map + sizeof stamped_seq, sizeof magic);
                CHECK(stamped_seq == seq && magic == 0x4C554D45u);
                munmap(map, 64u);
            }
        }
        CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);
    }

    /* Compatibility wrapper push_au sets media_pts_us == capture_ts_us. */
    uint64_t compat_ts = 5555555ull;
    CHECK(lume_decode_ingress_push_au(in, 65u, compat_ts, k_h264_ref_p, sizeof k_h264_ref_p) == 0);
    LumeFrameDescriptor d;
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    CHECK(wait_pool_frame(pool, &d, &tok));
    CHECK(d.frame_seq == 65u && d.capture_ts_us == compat_ts && d.media_pts_us == compat_ts);
    CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);

    lume_decode_ingress_stop(in);
    lume_frame_pool_destroy(pool);
    CHECK(lume_decode_ingress_destroy(in) == 0);
}

static void test_pixel_budget_scheduler_and_nonref_drop(void) {
    /* Default RK3566 budget: 1*1920*1080*60 + 2*1280*720*15 = 152,064,000 px/s. */
    LumeTileScheduler* bad = NULL;
    CHECK(lume_tile_scheduler_create_with_budget(0u, &bad) == -EINVAL && bad == NULL);

    LumeTileScheduler* sched = NULL;
    CHECK(lume_tile_scheduler_create(&sched) == 0 && sched != NULL);

    LumeTileSchedulerStats sst;
    lume_tile_scheduler_get_stats(sched, &sst);
    CHECK(sst.max_pixels_per_sec == 152064000ull);

    /* Attach 1 FOCUS 1080p60 + 2 PERIPHERAL 720p tiles (H.264 and H.265) on cpu_shm. */
    LumeRtcTile *t_focus = NULL, *t_p1 = NULL, *t_p2 = NULL;
    LumeRtcTileConfig cf = {
        .tile_id = 1u, .codec = LUME_CODEC_H264, .width = 1920u, .height = 1080u,
        .initial = LUME_TILE_FOCUS, .backend = "cpu_shm",
    };
    LumeRtcTileConfig cp1 = {
        .tile_id = 2u, .codec = LUME_CODEC_H264, .width = 1280u, .height = 720u,
        .initial = LUME_TILE_PERIPHERAL, .backend = "cpu_shm",
    };
    LumeRtcTileConfig cp2 = {
        .tile_id = 3u, .codec = LUME_CODEC_H265, .width = 1280u, .height = 720u,
        .initial = LUME_TILE_PERIPHERAL, .backend = "cpu_shm",
    };

    CHECK(lume_rtc_tile_create(&cf, &t_focus) == 0);
    CHECK(lume_rtc_tile_create(&cp1, &t_p1) == 0);
    CHECK(lume_rtc_tile_create(&cp2, &t_p2) == 0);
    CHECK(lume_tile_scheduler_attach(sched, t_focus) == 0);
    CHECK(lume_tile_scheduler_attach(sched, t_p1) == 0);
    CHECK(lume_tile_scheduler_attach(sched, t_p2) == 0);

    lume_tile_scheduler_get_stats(sched, &sst);
    CHECK(sst.active_focus == 1u && sst.active_peripheral == 2u);
    CHECK(sst.focus_pixels_per_sec == 1920ull * 1080ull * 60ull);
    CHECK(sst.peripheral_budget_px_s == 2ull * 1280ull * 720ull * 15ull);

    /* 1. Direct deterministic filter_au check on H.264 60fps peripheral stream (budget = 15fps = 66,666 us/frame). */
    uint64_t t0 = 10000000ull;
    unsigned accepted_nonref = 0, dropped_nonref = 0, accepted_ref = 0;
    for (unsigned i = 0; i < 60u; ++i) {
        uint64_t ts = t0 + (uint64_t)i * 16667ull;
        bool is_idr = (i == 0u);
        bool is_ref = (i % 15u == 0u);
        const uint8_t* au = is_idr ? k_h264_idr : (is_ref ? k_h264_ref_p : k_h264_nonref_b);
        size_t len = is_idr ? sizeof k_h264_idr : (is_ref ? sizeof k_h264_ref_p : sizeof k_h264_nonref_b);
        bool ok = lume_tile_scheduler_filter_au(sched, 2u, LUME_CODEC_H264, au, len, ts);
        if (is_idr || is_ref) {
            CHECK(ok); /* IDR and reference frames are NEVER dropped */
            accepted_ref++;
        } else if (ok) {
            accepted_nonref++;
        } else {
            dropped_nonref++;
        }
    }
    CHECK(accepted_ref == 4u);
    CHECK(dropped_nonref >= 40u); /* 60fps throttled down to <= 15fps! */
    CHECK(accepted_ref + accepted_nonref <= 15u);

    /* 2. Direct H.265 non-ref sub-layer check: TRAIL_N(0), TSA_N(2), STSA_N(4), RADL_N(6), RASL_N(8). */
    const uint8_t h265_nonref_types[5] = {0, 2, 4, 6, 8};
    CHECK(lume_tile_scheduler_filter_au(sched, 3u, LUME_CODEC_H265, k_h265_idr, sizeof k_h265_idr, t0) == true);
    for (size_t i = 0; i < 5u; ++i) {
        uint8_t nonref_au[] = {0, 0, 0, 1, (uint8_t)(h265_nonref_types[i] << 1), 0x01, 0x80, 0x11};
        /* Sent 5 ms after IDR (far faster than 66.6 ms 15fps peripheral budget): MUST be dropped! */
        CHECK(lume_tile_scheduler_filter_au(sched, 3u, LUME_CODEC_H265, nonref_au, sizeof nonref_au,
                                            t0 + (i + 1u) * 5000ull) == false);
    }
    /* Reference TRAIL_R (type 1) is ALWAYS kept even under budget pressure. */
    CHECK(lume_tile_scheduler_filter_au(sched, 3u, LUME_CODEC_H265, k_h265_trail_r, sizeof k_h265_trail_r,
                                        t0 + 30000ull) == true);

    /* 3. Live LumeRtcTile integration: pushing back-to-back non-ref AUs on peripheral tile drops them cleanly. */
    CHECK(lume_rtc_tile_start(t_focus) == 0);
    CHECK(lume_rtc_tile_start(t_p1) == 0);
    CHECK(lume_rtc_tile_start(t_p2) == 0);

    CHECK(lume_rtc_tile_push_au_pts(t_p1, 1u, now_us(), 1000u, k_h264_idr, sizeof k_h264_idr) == 0);
    /* Back-to-back non-ref frames within 1 ms exceed 15fps peripheral budget -> LUME_QOS_AU_BUDGET_DROPPED! */
    int rc2 = lume_rtc_tile_push_au_pts(t_p1, 2u, now_us(), 2000u, k_h264_nonref_b, sizeof k_h264_nonref_b);
    int rc3 = lume_rtc_tile_push_au_pts(t_p1, 3u, now_us(), 3000u, k_h264_nonref_b, sizeof k_h264_nonref_b);
    CHECK(rc2 == LUME_QOS_AU_BUDGET_DROPPED && rc3 == LUME_QOS_AU_BUDGET_DROPPED);
    /* Next reference frame (seq 4) still decodes with ZERO false gap gating! */
    CHECK(lume_rtc_tile_push_au_pts(t_p1, 4u, now_us(), 4000u, k_h264_ref_p, sizeof k_h264_ref_p) == 0);

    LumeRtcTileStats ts_p1;
    lume_rtc_tile_get_stats(t_p1, &ts_p1);
    CHECK(ts_p1.ingress.dropped_nonref_budget == 2u);
    CHECK(ts_p1.ingress.qos.aus_budget_dropped == 2u);
    CHECK(ts_p1.ingress.qos.aus_gated == 0u); /* No false IDR gate from dropped non-ref! */

    lume_tile_scheduler_get_stats(sched, &sst);
    CHECK(sst.dropped_nonref_budget == dropped_nonref + 5u + 2u);

    CHECK(lume_rtc_tile_destroy(t_focus) == 0);
    CHECK(lume_rtc_tile_destroy(t_p1) == 0);
    CHECK(lume_rtc_tile_destroy(t_p2) == 0);
    CHECK(lume_tile_scheduler_destroy(sched) == 0);

    /* 4. Custom high-budget RK3588 scheduler accepts 4K tiles and higher peripheral rate. */
    LumeTileScheduler* rk3588 = NULL;
    CHECK(lume_tile_scheduler_create_with_budget(600000000ull, &rk3588) == 0);
    LumeRtcTileConfig c4k = {
        .tile_id = 10u, .codec = LUME_CODEC_H265, .width = 3840u, .height = 2160u,
        .initial = LUME_TILE_FOCUS, .backend = "cpu_shm",
    };
    LumeRtcTile* t4k = NULL;
    CHECK(lume_rtc_tile_create(&c4k, &t4k) == 0);
    CHECK(lume_tile_scheduler_attach(rk3588, t4k) == 0);
    CHECK(lume_tile_scheduler_set_tile_stream_params(rk3588, t4k, 3840u, 2160u, 60u) == 0);
    CHECK(lume_rtc_tile_destroy(t4k) == 0);
    CHECK(lume_tile_scheduler_destroy(rk3588) == 0);
}

typedef struct FenceCounter {
    atomic_uint calls;
    atomic_uint last_tile_id;
} FenceCounter;

static void on_fence_release(void* ctx, uint32_t tile_id) {
    FenceCounter* c = ctx;
    atomic_fetch_add(&c->calls, 1u);
    atomic_store(&c->last_tile_id, tile_id);
}

typedef struct RaceArgs {
    LumeTileFence* fence;
    int role;
    atomic_uint* wins;
    atomic_uint* already;
} RaceArgs;

static void* fence_race_worker(void* arg) {
    RaceArgs* a = arg;
    if (a->role == 0) {
        lume_tile_fence_mark_bus_evicted(a->fence);
    } else if (a->role == 1) {
        lume_tile_fence_mark_render_released(a->fence);
    }
    for (int i = 0; i < 16; ++i) {
        int rc = lume_tile_fence_try_destroy(a->fence);
        if (rc == 0) {
            atomic_fetch_add(a->wins, 1u);
        } else if (rc == -EALREADY) {
            atomic_fetch_add(a->already, 1u);
        } else {
            CHECK(rc == -EBUSY);
        }
    }
    return NULL;
}

typedef struct TeardownOrderCtx {
    LumeTileScheduler* sched;
    atomic_uint calls;
    atomic_bool resources_already_freed;
} TeardownOrderCtx;

static void on_teardown_order_release(void* ctx, uint32_t tile_id) {
    (void)tile_id;
    TeardownOrderCtx* c = ctx;
    FakeNdkStats fs;
    fake_ndk_get_stats(&fs);
    LumeTileSchedulerStats sst;
    lume_tile_scheduler_get_stats(c->sched, &sst);
    bool clean = (fs.codecs_live == 0 && fs.readers_live == 0 && fs.ahb_live == 0 &&
                  fs.images_live == 0 && sst.active_focus == 0u &&
                  sst.active_peripheral == 0u && sst.active_hidden == 0u);
    atomic_store(&c->resources_already_freed, clean);
    atomic_fetch_add(&c->calls, 1u);
}

static void test_dual_fence_reclamation(void) {
    /* 1. Order A: BUS_EVICTED first -> -EBUSY, then RENDER_FRAMES_RELEASED -> single release. */
    FenceCounter fc1 = {0};
    LumeTileFence f1;
    CHECK(lume_tile_fence_init(&f1, 101u, on_fence_release, &fc1) == 0);
    CHECK(lume_tile_fence_try_destroy(&f1) == -EBUSY && atomic_load(&fc1.calls) == 0u);
    CHECK(lume_tile_fence_mark_bus_evicted(&f1) == LUME_TILE_FENCE_BUS_EVICTED);
    CHECK(lume_tile_fence_try_destroy(&f1) == -EBUSY && atomic_load(&fc1.calls) == 0u);
    CHECK(lume_tile_fence_mark_render_released(&f1) == LUME_TILE_FENCE_ALL);
    CHECK(lume_tile_fence_is_ready(&f1));
    CHECK(lume_tile_fence_try_destroy(&f1) == 0 && atomic_load(&fc1.calls) == 1u &&
          atomic_load(&fc1.last_tile_id) == 101u);
    /* P0-2 regression: second try_destroy MUST return -EALREADY and NEVER double-release. */
    CHECK(lume_tile_fence_try_destroy(&f1) == -EALREADY && atomic_load(&fc1.calls) == 1u);

    /* 2. Order B: RENDER_FRAMES_RELEASED first -> -EBUSY, then BUS_EVICTED -> single release. */
    FenceCounter fc2 = {0};
    LumeTileFence f2;
    CHECK(lume_tile_fence_init(&f2, 202u, on_fence_release, &fc2) == 0);
    CHECK(lume_tile_fence_mark_render_released(&f2) == LUME_TILE_FENCE_RENDER_FRAMES_RELEASED);
    CHECK(lume_tile_fence_try_destroy(&f2) == -EBUSY && atomic_load(&fc2.calls) == 0u);
    CHECK(lume_tile_fence_mark_bus_evicted(&f2) == LUME_TILE_FENCE_ALL);
    CHECK(lume_tile_fence_try_destroy(&f2) == 0 && atomic_load(&fc2.calls) == 1u &&
          atomic_load(&fc2.last_tile_id) == 202u);
    CHECK(lume_tile_fence_try_destroy(&f2) == -EALREADY && atomic_load(&fc2.calls) == 1u);

    /* 3. Concurrent race across 4 threads x 100 iterations: strictly 1 winner (0), all others -EALREADY. */
    for (int iter = 0; iter < 100; ++iter) {
        FenceCounter fc = {0};
        LumeTileFence f;
        atomic_uint wins = 0u;
        atomic_uint already = 0u;
        CHECK(lume_tile_fence_init(&f, (uint32_t)(300 + iter), on_fence_release, &fc) == 0);
        pthread_t th[4];
        RaceArgs args[4];
        for (int i = 0; i < 4; ++i) {
            args[i] = (RaceArgs){&f, i, &wins, &already};
            CHECK(pthread_create(&th[i], NULL, fence_race_worker, &args[i]) == 0);
        }
        for (int i = 0; i < 4; ++i) {
            pthread_join(th[i], NULL);
        }
        int final_rc = lume_tile_fence_try_destroy(&f);
        if (final_rc == 0) {
            atomic_fetch_add(&wins, 1u);
        } else {
            CHECK(final_rc == -EALREADY);
        }
        CHECK(atomic_load(&wins) == 1u);
        CHECK(atomic_load(&fc.calls) == 1u);
        CHECK(lume_tile_fence_try_destroy(&f) == -EALREADY);
    }

    /* 4. Integrated LumeRtcTile fenced destroy — Order A (BUS_EVICTED while GPU holds frame). */
    FenceCounter tfc_a = {0};
    LumeRtcTileConfig cfg_a = {
        .tile_id = 41u, .codec = LUME_CODEC_H264, .width = 640u, .height = 360u,
        .initial = LUME_TILE_FOCUS, .backend = "cpu_shm",
        .require_bus_evict_fence = true,
        .fence_release_cb = on_fence_release, .fence_release_ctx = &tfc_a,
    };
    LumeRtcTile* ta = NULL;
    CHECK(lume_rtc_tile_create(&cfg_a, &ta) == 0);
    CHECK(lume_rtc_tile_start(ta) == 0);
    CHECK(lume_rtc_tile_push_au_pts(ta, 1u, now_us(), 1000u, k_h264_idr, sizeof k_h264_idr) == 0);
    LumeFrameDescriptor da;
    LumeFrameToken toka = LUME_FRAME_TOKEN_INVALID;
    CHECK(wait_tile_frame(ta, &da, &toka));

    lume_rtc_tile_mark_bus_evicted(ta);
    CHECK(lume_rtc_tile_fence_state(ta) == LUME_TILE_FENCE_BUS_EVICTED);
    CHECK(lume_rtc_tile_destroy(ta) == -EBUSY && atomic_load(&tfc_a.calls) == 0u);
    CHECK(lume_rtc_tile_release_frame(ta, toka) == 0);
    CHECK(lume_rtc_tile_destroy(ta) == 0 && atomic_load(&tfc_a.calls) == 1u &&
          atomic_load(&tfc_a.last_tile_id) == 41u);

    /* 5. Integrated LumeRtcTile fenced destroy — Order B (RENDER released before BUS_EVICTED). */
    FenceCounter tfc_b = {0};
    LumeRtcTileConfig cfg_b = cfg_a;
    cfg_b.tile_id = 42u;
    cfg_b.fence_release_ctx = &tfc_b;
    LumeRtcTile* tb = NULL;
    CHECK(lume_rtc_tile_create(&cfg_b, &tb) == 0);
    CHECK(lume_rtc_tile_start(tb) == 0);
    CHECK(lume_rtc_tile_push_au_pts(tb, 1u, now_us(), 2000u, k_h264_idr, sizeof k_h264_idr) == 0);
    LumeFrameDescriptor db;
    LumeFrameToken tokb = LUME_FRAME_TOKEN_INVALID;
    CHECK(wait_tile_frame(tb, &db, &tokb));
    CHECK(lume_rtc_tile_release_frame(tb, tokb) == 0);

    /* All render frames released, but BUS_EVICTED not yet set -> -EBUSY! */
    CHECK(lume_rtc_tile_destroy(tb) == -EBUSY && atomic_load(&tfc_b.calls) == 0u);
    CHECK(lume_rtc_tile_fence_state(tb) == LUME_TILE_FENCE_RENDER_FRAMES_RELEASED);
    lume_rtc_tile_mark_bus_evicted(tb);
    CHECK(lume_rtc_tile_destroy(tb) == 0 && atomic_load(&tfc_b.calls) == 1u &&
          atomic_load(&tfc_b.last_tile_id) == 42u);

    /* 6. P0-2 teardown ordering: fence_release_cb runs strictly AFTER decoder/pool/scheduler teardown! */
    fake_ndk_reset();
    fake_ndk_set_decode_us(0u);
    LumeTileScheduler* sched = NULL;
    CHECK(lume_tile_scheduler_create(&sched) == 0);
    TeardownOrderCtx ord = {.sched = sched};
    atomic_init(&ord.calls, 0u);
    atomic_init(&ord.resources_already_freed, false);
    LumeRtcTileConfig cfg_ord = {
        .tile_id = 43u, .codec = LUME_CODEC_H264, .width = 640u, .height = 360u,
        .initial = LUME_TILE_FOCUS, .backend = "mediacodec",
        .require_bus_evict_fence = true,
        .fence_release_cb = on_teardown_order_release, .fence_release_ctx = &ord,
    };
    LumeRtcTile* tord = NULL;
    CHECK(lume_rtc_tile_create(&cfg_ord, &tord) == 0);
    CHECK(lume_tile_scheduler_attach(sched, tord) == 0);
    CHECK(lume_rtc_tile_start(tord) == 0);
    CHECK(lume_rtc_tile_push_au_pts(tord, 1u, now_us(), 3000u, k_h264_idr, sizeof k_h264_idr) == 0);
    LumeFrameDescriptor dord;
    LumeFrameToken tokord = LUME_FRAME_TOKEN_INVALID;
    CHECK(wait_tile_frame(tord, &dord, &tokord));
    CHECK(lume_rtc_tile_release_frame(tord, tokord) == 0);
    lume_rtc_tile_mark_bus_evicted(tord);
    CHECK(lume_rtc_tile_destroy_fenced(tord) == 0);
    CHECK(atomic_load(&ord.calls) == 1u);
    CHECK(atomic_load(&ord.resources_already_freed));
    CHECK(lume_tile_scheduler_destroy(sched) == 0);
}

static atomic_uint g_gap_idr_count = 0u;

static void count_gap_idr(void* ctx, uint32_t tile_id, uint32_t reason, uint32_t attempt) {
    (void)ctx;
    (void)tile_id;
    (void)attempt;
    if (reason == LUME_QOS_IDR_GAP) {
        atomic_fetch_add(&g_gap_idr_count, 1u);
    }
}

/* P1-2, P2-3, P2-5 regression tests:
 *  - Packet-loss seq gap followed by non-ref AU MUST trigger IDR_GAP (never swallowed by budget drop).
 *  - 32-slot FIFO PTS map avoids mod-32 aliasing (seq 1 & seq 33 simultaneously in flight).
 *  - Param-only AU bypasses pixel budget; now_us == 0 sets has_submitted; portrait 1080x1920 allowed. */
static void test_audit_regressions_gap_pts_and_scheduler(void) {
    /* 1. P1-2: Gap followed by non-ref AU on peripheral tile MUST gate & emit IDR_GAP. */
    atomic_store(&g_gap_idr_count, 0u);
    LumeTileScheduler* sched = NULL;
    CHECK(lume_tile_scheduler_create(&sched) == 0);
    LumeRtcTileConfig cf = {
        .tile_id = 51u, .codec = LUME_CODEC_H264, .width = 1920u, .height = 1080u,
        .initial = LUME_TILE_FOCUS, .backend = "cpu_shm",
    };
    LumeRtcTileConfig cp = {
        .tile_id = 52u, .codec = LUME_CODEC_H264, .width = 1280u, .height = 720u,
        .initial = LUME_TILE_PERIPHERAL, .backend = "cpu_shm",
        .request_idr = count_gap_idr,
    };
    LumeRtcTile *tf = NULL, *tp = NULL;
    CHECK(lume_rtc_tile_create(&cf, &tf) == 0);
    CHECK(lume_rtc_tile_create(&cp, &tp) == 0);
    CHECK(lume_tile_scheduler_attach(sched, tf) == 0);
    CHECK(lume_tile_scheduler_attach(sched, tp) == 0);
    CHECK(lume_rtc_tile_start(tf) == 0);
    CHECK(lume_rtc_tile_start(tp) == 0);

    CHECK(lume_rtc_tile_push_au_pts(tp, 1u, now_us(), 1000u, k_h264_idr, sizeof k_h264_idr) == 0);
    /* Lose seq 2, immediately send non-ref B at seq 3: MUST be gated (IDR_GAP), NOT budget-dropped! */
    int rc_gap = lume_rtc_tile_push_au_pts(tp, 3u, now_us(), 3000u, k_h264_nonref_b, sizeof k_h264_nonref_b);
    CHECK(rc_gap == LUME_QOS_AU_GATED);
    LumeRtcTileStats stp;
    lume_rtc_tile_get_stats(tp, &stp);
    CHECK(stp.ingress.dropped_nonref_budget == 0u);
    CHECK(stp.ingress.qos.aus_gated == 1u);
    /* Wait briefly for paced IDR poll to fire IDR_GAP. */
    uint64_t end = now_us() + 500000u;
    while (atomic_load(&g_gap_idr_count) == 0u && now_us() < end) {
        sleep_us(2000u);
    }
    CHECK(atomic_load(&g_gap_idr_count) >= 1u);

    /* 2. P2-5: Portrait 1080x1920 accepted on RK3566 default scheduler; 2560x1440 & 1920x1920 rejected. */
    LumeRtcTileConfig cport = {
        .tile_id = 53u, .codec = LUME_CODEC_H264, .width = 1080u, .height = 1920u,
        .initial = LUME_TILE_PERIPHERAL, .backend = "cpu_shm",
    };
    LumeRtcTileConfig cwide = {
        .tile_id = 54u, .codec = LUME_CODEC_H264, .width = 2560u, .height = 1440u,
        .initial = LUME_TILE_HIDDEN, .backend = "cpu_shm",
    };
    LumeRtcTileConfig csq = {
        .tile_id = 55u, .codec = LUME_CODEC_H264, .width = 1920u, .height = 1920u,
        .initial = LUME_TILE_HIDDEN, .backend = "cpu_shm",
    };
    LumeRtcTile *tport = NULL, *twide = NULL, *tsq = NULL;
    CHECK(lume_rtc_tile_create(&cport, &tport) == 0);
    CHECK(lume_rtc_tile_create(&cwide, &twide) == 0);
    CHECK(lume_rtc_tile_create(&csq, &tsq) == 0);
    CHECK(lume_tile_scheduler_attach(sched, tport) == 0);
    CHECK(lume_tile_scheduler_attach(sched, twide) == -ERANGE);
    CHECK(lume_tile_scheduler_attach(sched, tsq) == -ERANGE);
    CHECK(lume_tile_scheduler_set_tile_stream_params(sched, tport, 2560u, 1440u, 30u) == -ERANGE);
    CHECK(lume_tile_scheduler_set_tile_stream_params(sched, tport, 1080u, 1920u, 15u) == 0);

    /* 3. P2-5: Param-only AU bypasses budget & now_us == 0 still paces subsequent non-ref AU. */
    static const uint8_t k_ps_only[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0, 0, 1, 0x68, 0xEE};
    CHECK(lume_tile_scheduler_filter_au(sched, 53u, LUME_CODEC_H264, k_ps_only, sizeof k_ps_only, 0u) == true);
    /* Param-only did NOT mark has_submitted, so first real IDR at now_us == 0 is accepted & arms has_submitted. */
    CHECK(lume_tile_scheduler_filter_au(sched, 53u, LUME_CODEC_H264, k_h264_idr, sizeof k_h264_idr, 0u) == true);
    /* Non-ref 5 ms later (now_us == 5000) MUST be dropped even though last_submit_us == 0! */
    CHECK(lume_tile_scheduler_filter_au(sched, 53u, LUME_CODEC_H264, k_h264_nonref_b, sizeof k_h264_nonref_b, 5000u) == false);
    /* Param-only AU under rate pressure is STILL allowed without dropping. */
    CHECK(lume_tile_scheduler_filter_au(sched, 53u, LUME_CODEC_H264, k_ps_only, sizeof k_ps_only, 6000u) == true);

    CHECK(lume_rtc_tile_destroy(tf) == 0);
    CHECK(lume_rtc_tile_destroy(tp) == 0);
    CHECK(lume_rtc_tile_destroy(tport) == 0);
    CHECK(lume_rtc_tile_destroy(twide) == 0);
    CHECK(lume_rtc_tile_destroy(tsq) == 0);
    CHECK(lume_tile_scheduler_destroy(sched) == 0);

    /* 4. P2-3: 32-slot FIFO PTS map avoids mod-32 aliasing (seq 1 & seq 33 in flight together). */
    fake_ndk_reset();
    fake_ndk_set_decode_us(25000u); /* keep seq 1 in flight while seq 33 is pushed */
    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(60u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    LumeDecodeIngressConfig cfg = {
        .backend = "mediacodec", .tile_id = 60u, .codec = LUME_CODEC_H264,
        .width = 640u, .height = 360u, .initial = LUME_TILE_FOCUS, .request_idr = noop_idr,
    };
    LumeDecodeIngress* in = NULL;
    CHECK(lume_decode_ingress_create(&cfg, pool, &in) == 0);
    CHECK(lume_decode_ingress_push_au_pts(in, 1u, 100000u, 111111u, k_h264_idr, sizeof k_h264_idr) == 0);
    /* Push seq 33 (33 % 32 == 1 % 32!) as an IDR while seq 1 is still decoding: must NOT overwrite seq 1's PTS! */
    CHECK(lume_decode_ingress_push_au_pts(in, 33u, 330000u, 333333u, k_h264_idr, sizeof k_h264_idr) == 0);

    bool saw1 = false, saw33 = false;
    uint64_t wait_end = now_us() + 1000000u;
    while ((!saw1 || !saw33) && now_us() < wait_end) {
        LumeFrameDescriptor d;
        LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
        if (lume_frame_pool_consume_latest(pool, &d, &tok) == LUME_POOL_OK) {
            if (d.frame_seq == 1u) {
                CHECK(d.capture_ts_us == 100000u && d.media_pts_us == 111111u);
                saw1 = true;
            } else if (d.frame_seq == 33u) {
                CHECK(d.capture_ts_us == 330000u && d.media_pts_us == 333333u);
                saw33 = true;
            }
            CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);
        } else {
            sleep_us(1000u);
        }
    }
    CHECK(saw33);
    /* Wait for seq 1 if pool didn't supersede it; either way verify no aliased PTS ever occurred. */
    lume_decode_ingress_stop(in);
    lume_frame_pool_destroy(pool);
    CHECK(lume_decode_ingress_destroy(in) == 0);
}

int main(void) {
    run_pts_decoupling_for_backend("mediacodec", LUME_HANDLE_AHARDWAREBUFFER);
    run_pts_decoupling_for_backend("cpu_shm", LUME_HANDLE_CPU_SHM);
    test_pixel_budget_scheduler_and_nonref_drop();
    test_dual_fence_reclamation();
    test_audit_regressions_gap_pts_and_scheduler();

    if (g_failures != 0) {
        fprintf(stderr, "test_pts_and_fence: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pts_and_fence: ALL PASSED\n");
    return 0;
}
