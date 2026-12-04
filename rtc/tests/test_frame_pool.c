/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Unit and concurrency tests for LumeWorkspace FrameIngress bounded ring-pool.
 */

#define _POSIX_C_SOURCE 200809L

#include "lume_frame_ingress.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Verify Contract 1 ABI constants match docs/CONTRACTS.md verbatim. */
_Static_assert(LUME_FMT_NV12 == 1, "Contract 1: LUME_FMT_NV12 must be 1");
_Static_assert(LUME_FMT_P010 == 2, "Contract 1: LUME_FMT_P010 must be 2");
_Static_assert(LUME_FMT_BGRA8 == 3, "Contract 1: LUME_FMT_BGRA8 must be 3");
_Static_assert(LUME_FMT_RGBA8 == 4, "Contract 1: LUME_FMT_RGBA8 must be 4");
_Static_assert(LUME_HANDLE_DMABUF_FD == 1, "Contract 1: DMABUF_FD must be 1");
_Static_assert(LUME_HANDLE_DXGI_SHARED == 2, "Contract 1: DXGI_SHARED must be 2");
_Static_assert(LUME_HANDLE_IOSURFACE == 3, "Contract 1: IOSURFACE must be 3");
_Static_assert(LUME_HANDLE_CPU_SHM == 4, "Contract 1: CPU_SHM must be 4");
_Static_assert(LUME_HANDLE_AHARDWAREBUFFER == 5, "Contract 1: AHARDWAREBUFFER must be 5");
_Static_assert(LUME_FRAME_INGRESS_ABI_VERSION == 2u, "Contract 1: ABI version must be 2");
_Static_assert(LUME_FRAME_POOL_MAX_IN_FLIGHT == 3u, "Contract 1: max 3 in-flight");
_Static_assert(sizeof(void*) != 8u || sizeof(LumeFrameDescriptor) == 104u,
               "Contract 1: LumeFrameDescriptor must be 104 bytes on 64-bit");
_Static_assert(sizeof(void*) != 8u || offsetof(LumeFrameDescriptor, media_pts_us) == 96u,
               "Contract 1: media_pts_us must be at offset 96 on 64-bit");

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);  \
            abort();                                                          \
        }                                                                     \
    } while (0)

typedef struct ReleaseTracker {
    _Atomic uint64_t total_calls;
    _Atomic uint64_t last_seq;
    _Atomic uint32_t* per_seq_counts;
    uint64_t max_seq;
    LumeFramePool* reentrant_pool; /* If non-NULL, query stats inside release_cb */
} ReleaseTracker;

static void tracker_release_cb(void* ctx, uint64_t frame_seq) {
    ReleaseTracker* t = (ReleaseTracker*)ctx;
    CHECK(t != NULL);
    atomic_fetch_add_explicit(&t->total_calls, 1u, memory_order_relaxed);
    atomic_store_explicit(&t->last_seq, frame_seq, memory_order_relaxed);
    if (t->per_seq_counts != NULL) {
        CHECK(frame_seq < t->max_seq);
        uint32_t prev = atomic_fetch_add_explicit(
            &t->per_seq_counts[frame_seq], 1u, memory_order_acq_rel);
        CHECK(prev == 0u); /* Must never double-release any frame_seq */
    }
    if (t->reentrant_pool != NULL) {
        LumeFramePoolStats st;
        CHECK(lume_frame_pool_get_stats(t->reentrant_pool, &st) == LUME_POOL_OK);
        CHECK(st.in_flight <= st.capacity);
    }
}

static LumeFrameDescriptor make_desc(uint32_t tile_id,
                                     uint64_t seq,
                                     LumePixelFormat fmt,
                                     ReleaseTracker* tracker) {
    LumeFrameDescriptor d;
    memset(&d, 0, sizeof(d));
    d.tile_id = tile_id;
    d.frame_seq = seq;
    d.capture_ts_us = seq * 16667u;
    d.decode_done_ts_us = seq * 16667u + 4200u;
    d.width = 1920u;
    d.height = 1080u;
    d.stride[0] = (fmt == LUME_FMT_P010) ? 3840u : 1920u;
    d.stride[1] = (fmt == LUME_FMT_NV12 || fmt == LUME_FMT_P010) ? d.stride[0] : 0u;
    d.offset[0] = 0u;
    d.offset[1] = (fmt == LUME_FMT_NV12 || fmt == LUME_FMT_P010) ? (d.stride[0] * 1088u) : 0u;
    d.modifier = 0u;
    d.format = fmt;
    d.handle_kind = LUME_HANDLE_DMABUF_FD;
    d.native_handle = (int64_t)(10 + (seq % 8u));
    d.release_cb = tracker ? tracker_release_cb : NULL;
    d.release_ctx = tracker;
    return d;
}

static void test_validation_and_contract_bounds(void) {
    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(1u, 0u, &pool) == LUME_POOL_ERR_INVALID_ARG);
    CHECK(lume_frame_pool_create(1u, 4u, &pool) == LUME_POOL_ERR_INVALID_ARG);
    CHECK(lume_frame_pool_create(1u, 3u, NULL) == LUME_POOL_ERR_INVALID_ARG);

    CHECK(lume_frame_pool_create(7u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    CHECK(pool != NULL);

    ReleaseTracker tracker = {0};
    LumeFrameDescriptor bad = make_desc(8u, 1u, LUME_FMT_NV12, &tracker); /* Wrong tile_id */
    CHECK(lume_frame_pool_submit_direct(pool, &bad) == LUME_POOL_ERR_INVALID_ARG);

    bad = make_desc(7u, 2u, LUME_FMT_NV12, &tracker);
    bad.native_handle = -1; /* Invalid DMABUF FD */
    CHECK(lume_frame_pool_submit_direct(pool, &bad) == LUME_POOL_ERR_INVALID_ARG);

    bad = make_desc(7u, 20u, LUME_FMT_NV12, &tracker);
    bad.handle_kind = LUME_HANDLE_AHARDWAREBUFFER;
    bad.native_handle = 0; /* Invalid NULL AHardwareBuffer* handle */
    CHECK(lume_frame_pool_submit_direct(pool, &bad) == LUME_POOL_ERR_INVALID_ARG);

    LumeFrameDescriptor ahb_ok = make_desc(7u, 21u, LUME_FMT_NV12, &tracker);
    ahb_ok.handle_kind = LUME_HANDLE_AHARDWAREBUFFER;
    ahb_ok.native_handle = (int64_t)0x12345678u;
    CHECK(lume_frame_pool_submit_direct(pool, &ahb_ok) == LUME_POOL_OK);
    CHECK(lume_frame_pool_drain(pool, NULL) == LUME_POOL_OK);
    CHECK(atomic_load(&tracker.total_calls) == 1u);
    atomic_store(&tracker.total_calls, 0u);

    bad = make_desc(7u, 3u, LUME_FMT_P010, &tracker);
    bad.stride[1] = 0u; /* Missing chroma stride for bi-planar format */
    CHECK(lume_frame_pool_submit_direct(pool, &bad) == LUME_POOL_ERR_INVALID_ARG);

    bad = make_desc(7u, 4u, LUME_FMT_RGBA8, &tracker);
    bad.width = 0u;
    CHECK(lume_frame_pool_submit_direct(pool, &bad) == LUME_POOL_ERR_INVALID_ARG);

    /* Rejected submissions must never invoke release_cb. */
    CHECK(atomic_load(&tracker.total_calls) == 0u);

    lume_frame_pool_destroy(pool);
    lume_frame_pool_destroy(NULL);
}

static void test_bounded_three_in_flight_and_double_release(void) {
    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(1u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);

    _Atomic uint32_t seq_counts[16] = {0};
    ReleaseTracker tracker = {
        .per_seq_counts = seq_counts,
        .max_seq = 16u,
        .reentrant_pool = pool
    };

    LumeFrameToken consumed_tokens[3];
    LumeFrameDescriptor out;
    for (uint64_t seq = 1u; seq <= 3u; ++seq) {
        LumeFrameToken slot_tok = LUME_FRAME_TOKEN_INVALID;
        CHECK(lume_frame_pool_acquire(pool, &slot_tok) == LUME_POOL_OK);
        CHECK(slot_tok != LUME_FRAME_TOKEN_INVALID);

        LumeFrameDescriptor d = make_desc(1u, seq, LUME_FMT_NV12, &tracker);
        CHECK(lume_frame_pool_submit(pool, slot_tok, &d) == LUME_POOL_OK);
        /* Submitting again with the same acquire token must fail. */
        CHECK(lume_frame_pool_submit(pool, slot_tok, &d) == LUME_POOL_ERR_INVALID_TOKEN);

        CHECK(lume_frame_pool_consume_latest(pool, &out, &consumed_tokens[seq - 1u]) == LUME_POOL_OK);
        CHECK(out.frame_seq == seq);
    }

    LumeFramePoolStats st;
    CHECK(lume_frame_pool_get_stats(pool, &st) == LUME_POOL_OK);
    CHECK(st.in_flight == 3u);
    CHECK(st.consumed == 3u);
    CHECK(st.pending == 0u);
    CHECK(st.acquired == 0u);

    /* 4th frame MUST be rejected non-blockingly while 3 frames are in GPU scanout. */
    LumeFrameToken rejected_tok = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_acquire(pool, &rejected_tok) == LUME_POOL_ERR_FULL);
    CHECK(rejected_tok == LUME_FRAME_TOKEN_INVALID);

    LumeFrameDescriptor d4 = make_desc(1u, 4u, LUME_FMT_P010, &tracker);
    CHECK(lume_frame_pool_submit_direct(pool, &d4) == LUME_POOL_ERR_FULL);
    CHECK(atomic_load(&tracker.total_calls) == 0u);

    /* Release frame 1; verify double-release is rejected without double-callback. */
    CHECK(lume_frame_pool_release(pool, consumed_tokens[0]) == LUME_POOL_OK);
    CHECK(lume_frame_pool_release(pool, consumed_tokens[0]) == LUME_POOL_ERR_INVALID_TOKEN);
    CHECK(atomic_load(&tracker.total_calls) == 1u);
    CHECK(atomic_load(&seq_counts[1]) == 1u);

    /* Now 4th frame succeeds cleanly. */
    CHECK(lume_frame_pool_submit_direct(pool, &d4) == LUME_POOL_OK);
    LumeFrameToken tok4 = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_consume_latest(pool, &out, &tok4) == LUME_POOL_OK);
    CHECK(out.frame_seq == 4u);
    CHECK(out.format == LUME_FMT_P010);

    /* Release remaining 3 consumed frames. */
    CHECK(lume_frame_pool_release(pool, consumed_tokens[1]) == LUME_POOL_OK);
    CHECK(lume_frame_pool_release(pool, consumed_tokens[2]) == LUME_POOL_OK);
    CHECK(lume_frame_pool_release(pool, tok4) == LUME_POOL_OK);

    CHECK(lume_frame_pool_get_stats(pool, &st) == LUME_POOL_OK);
    CHECK(st.in_flight == 0u);
    CHECK(st.submitted_total == 4u);
    CHECK(st.released_total == 4u);
    CHECK(st.dropped_full_total == 2u);
    CHECK(atomic_load(&tracker.total_calls) == 4u);
    for (uint64_t seq = 1u; seq <= 4u; ++seq) {
        CHECK(atomic_load(&seq_counts[seq]) == 1u);
    }

    lume_frame_pool_destroy(pool);
}

static void test_supersede_and_acquire_steal_nonblocking(void) {
    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(2u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);

    _Atomic uint32_t seq_counts[32] = {0};
    ReleaseTracker tracker = {
        .per_seq_counts = seq_counts,
        .max_seq = 32u,
        .reentrant_pool = pool /* Proves release_cb runs outside mutex */
    };

    /* Burst 5 frames without consuming: frames 1..4 must be superseded immediately. */
    for (uint64_t seq = 1u; seq <= 5u; ++seq) {
        LumeFrameDescriptor d = make_desc(2u, seq, LUME_FMT_NV12, &tracker);
        CHECK(lume_frame_pool_submit_direct(pool, &d) == LUME_POOL_OK);
    }

    LumeFramePoolStats st;
    CHECK(lume_frame_pool_get_stats(pool, &st) == LUME_POOL_OK);
    CHECK(st.in_flight == 1u);
    CHECK(st.pending == 1u);
    CHECK(st.superseded_total == 4u);
    CHECK(st.released_total == 4u);
    CHECK(atomic_load(&tracker.total_calls) == 4u);

    /* Consume must return latest frame (5), then EMPTY. */
    LumeFrameDescriptor out;
    LumeFrameToken tok5 = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_consume_latest(pool, &out, &tok5) == LUME_POOL_OK);
    CHECK(out.frame_seq == 5u);
    LumeFrameToken dummy_tok = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_consume_latest(pool, &out, &dummy_tok) == LUME_POOL_EMPTY);

    /* Fill 2 CONSUMED + 1 PENDING (exact max=3), then acquire() must steal PENDING. */
    LumeFrameDescriptor d6 = make_desc(2u, 6u, LUME_FMT_NV12, &tracker);
    CHECK(lume_frame_pool_submit_direct(pool, &d6) == LUME_POOL_OK);
    LumeFrameToken tok6 = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_consume_latest(pool, &out, &tok6) == LUME_POOL_OK);
    CHECK(out.frame_seq == 6u);

    LumeFrameDescriptor d7 = make_desc(2u, 7u, LUME_FMT_NV12, &tracker);
    CHECK(lume_frame_pool_submit_direct(pool, &d7) == LUME_POOL_OK);

    LumeFrameToken acq_tok = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_acquire(pool, &acq_tok) == LUME_POOL_OK);
    /* Frame 7 was superseded immediately when slot was reclaimed. */
    CHECK(atomic_load(&seq_counts[7]) == 1u);

    /* Cancel acquire (simulated decode error) frees slot cleanly. */
    CHECK(lume_frame_pool_cancel_acquire(pool, acq_tok) == LUME_POOL_OK);
    CHECK(lume_frame_pool_cancel_acquire(pool, acq_tok) == LUME_POOL_ERR_INVALID_TOKEN);

    CHECK(lume_frame_pool_release(pool, tok5) == LUME_POOL_OK);
    CHECK(lume_frame_pool_release(pool, tok6) == LUME_POOL_OK);

    CHECK(lume_frame_pool_get_stats(pool, &st) == LUME_POOL_OK);
    CHECK(st.in_flight == 0u);
    CHECK(st.submitted_total == 7u);
    CHECK(st.released_total == 7u);
    for (uint64_t seq = 1u; seq <= 7u; ++seq) {
        CHECK(atomic_load(&seq_counts[seq]) == 1u);
    }

    lume_frame_pool_destroy(pool);
}

static void test_pause_resume_drain_and_destroy_cleanup(void) {
    LumeFramePool* pool = NULL;
    CHECK(lume_frame_pool_create(3u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);

    _Atomic uint32_t seq_counts[32] = {0};
    ReleaseTracker tracker = {
        .per_seq_counts = seq_counts,
        .max_seq = 32u,
        .reentrant_pool = NULL
    };

    /* Put frame 1 in CONSUMED, frame 2 in PENDING, and acquire a 3rd slot. */
    LumeFrameDescriptor d1 = make_desc(3u, 1u, LUME_FMT_NV12, &tracker);
    CHECK(lume_frame_pool_submit_direct(pool, &d1) == LUME_POOL_OK);
    LumeFrameDescriptor out;
    LumeFrameToken tok1 = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_consume_latest(pool, &out, &tok1) == LUME_POOL_OK);

    LumeFrameDescriptor d2 = make_desc(3u, 2u, LUME_FMT_NV12, &tracker);
    CHECK(lume_frame_pool_submit_direct(pool, &d2) == LUME_POOL_OK);

    LumeFrameToken pre_pause_acq = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_acquire(pool, &pre_pause_acq) == LUME_POOL_OK);

    /* Transition tile to hidden: pause() drains PENDING (frame 2), preserves CONSUMED (frame 1). */
    uint32_t still_consumed = 99u;
    CHECK(lume_frame_pool_pause(pool, &still_consumed) == LUME_POOL_OK);
    CHECK(lume_frame_pool_is_paused(pool) == true);
    CHECK(still_consumed == 1u);
    CHECK(atomic_load(&seq_counts[2]) == 1u);
    CHECK(atomic_load(&seq_counts[1]) == 0u);

    /* New acquires/submits while paused MUST fail cleanly without calling release_cb. */
    LumeFrameToken tmp_tok = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_acquire(pool, &tmp_tok) == LUME_POOL_ERR_PAUSED);
    LumeFrameDescriptor d3 = make_desc(3u, 3u, LUME_FMT_NV12, &tracker);
    CHECK(lume_frame_pool_submit_direct(pool, &d3) == LUME_POOL_ERR_PAUSED);
    /* Pre-pause acquired slot also fails and automatically releases its slot reservation. */
    CHECK(lume_frame_pool_submit(pool, pre_pause_acq, &d3) == LUME_POOL_ERR_PAUSED);
    CHECK(atomic_load(&seq_counts[3]) == 0u);

    /* Renderer completes scanout of frame 1 while paused -> 0 in-flight buffers! */
    CHECK(lume_frame_pool_release(pool, tok1) == LUME_POOL_OK);
    CHECK(atomic_load(&seq_counts[1]) == 1u);

    LumeFramePoolStats st;
    CHECK(lume_frame_pool_get_stats(pool, &st) == LUME_POOL_OK);
    CHECK(st.in_flight == 0u);
    CHECK(st.paused == true);

    /* Resume and verify stale-epoch protection across acquire -> pause -> resume -> submit. */
    CHECK(lume_frame_pool_resume(pool) == LUME_POOL_OK);
    CHECK(lume_frame_pool_is_paused(pool) == false);

    LumeFrameToken old_epoch_tok = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_acquire(pool, &old_epoch_tok) == LUME_POOL_OK);
    CHECK(lume_frame_pool_pause(pool, NULL) == LUME_POOL_OK);
    CHECK(lume_frame_pool_resume(pool) == LUME_POOL_OK);

    LumeFrameDescriptor d4 = make_desc(3u, 4u, LUME_FMT_NV12, &tracker);
    CHECK(lume_frame_pool_submit(pool, old_epoch_tok, &d4) == LUME_POOL_ERR_STALE_EPOCH);
    CHECK(atomic_load(&seq_counts[4]) == 0u);

    /* Test drain() while visible (e.g., resolution change flush). */
    LumeFrameDescriptor d5 = make_desc(3u, 5u, LUME_FMT_NV12, &tracker);
    CHECK(lume_frame_pool_submit_direct(pool, &d5) == LUME_POOL_OK);
    LumeFrameToken pre_drain_acq = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_acquire(pool, &pre_drain_acq) == LUME_POOL_OK);

    CHECK(lume_frame_pool_drain(pool, &still_consumed) == LUME_POOL_OK);
    CHECK(still_consumed == 0u);
    CHECK(lume_frame_pool_is_paused(pool) == false);
    CHECK(atomic_load(&seq_counts[5]) == 1u);
    LumeFrameDescriptor d6 = make_desc(3u, 6u, LUME_FMT_NV12, &tracker);
    CHECK(lume_frame_pool_submit(pool, pre_drain_acq, &d6) == LUME_POOL_ERR_STALE_EPOCH);

    /* Leave 1 CONSUMED (frame 7) and 1 PENDING (frame 8) at destroy(): zero leaks allowed. */
    LumeFrameDescriptor d7 = make_desc(3u, 7u, LUME_FMT_NV12, &tracker);
    LumeFrameDescriptor d8 = make_desc(3u, 8u, LUME_FMT_NV12, &tracker);
    CHECK(lume_frame_pool_submit_direct(pool, &d7) == LUME_POOL_OK);
    LumeFrameToken tok7 = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_consume_latest(pool, &out, &tok7) == LUME_POOL_OK);
    CHECK(lume_frame_pool_submit_direct(pool, &d8) == LUME_POOL_OK);

    lume_frame_pool_destroy(pool);
    CHECK(atomic_load(&seq_counts[7]) == 1u);
    CHECK(atomic_load(&seq_counts[8]) == 1u);
}

/* ============================================================================
 * Multi-threaded stress test: Producer + Double-Buffered Consumer + QoS Control
 * ============================================================================ */

#define STRESS_TOTAL_ATTEMPTS 20000u

typedef struct StressContext {
    LumeFramePool* pool;
    ReleaseTracker tracker;
    _Atomic uint8_t accepted[STRESS_TOTAL_ATTEMPTS + 1u];
    _Atomic uint32_t released_counts[STRESS_TOTAL_ATTEMPTS + 1u];
    _Atomic bool producer_done;
    _Atomic uint64_t accepted_total;
    _Atomic uint64_t consumed_ok;
    _Atomic uint64_t pause_cycles;
} StressContext;

static void tiny_sleep_us(long us) {
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = us * 1000L;
    nanosleep(&ts, NULL);
}

static void* producer_thread_fn(void* arg) {
    StressContext* ctx = (StressContext*)arg;
    for (uint64_t seq = 1u; seq <= STRESS_TOTAL_ATTEMPTS; ++seq) {
        LumeFrameDescriptor d = make_desc(
            9u, seq, (seq % 5u == 0u) ? LUME_FMT_P010 : LUME_FMT_NV12, &ctx->tracker);

        LumePoolStatus st;
        if ((seq & 1u) == 0u) {
            LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
            st = lume_frame_pool_acquire(ctx->pool, &tok);
            if (st == LUME_POOL_OK) {
                st = lume_frame_pool_submit(ctx->pool, tok, &d);
            }
        } else {
            st = lume_frame_pool_submit_direct(ctx->pool, &d);
        }

        if (st == LUME_POOL_OK) {
            atomic_store_explicit(&ctx->accepted[seq], 1u, memory_order_release);
            atomic_fetch_add_explicit(&ctx->accepted_total, 1u, memory_order_relaxed);
        } else {
            CHECK(st == LUME_POOL_ERR_FULL ||
                  st == LUME_POOL_ERR_PAUSED ||
                  st == LUME_POOL_ERR_STALE_EPOCH);
        }

        if ((seq % 256u) == 0u) {
            LumeFramePoolStats stats;
            CHECK(lume_frame_pool_get_stats(ctx->pool, &stats) == LUME_POOL_OK);
            CHECK(stats.in_flight <= LUME_FRAME_POOL_MAX_IN_FLIGHT);
        }
    }

    atomic_store_explicit(&ctx->producer_done, true, memory_order_release);
    return NULL;
}

static void* consumer_thread_fn(void* arg) {
    StressContext* ctx = (StressContext*)arg;
    LumeFrameToken gpu_ring[2] = {LUME_FRAME_TOKEN_INVALID, LUME_FRAME_TOKEN_INVALID};
    size_t ring_pos = 0u;
    uint64_t last_consumed_seq = 0u;

    for (;;) {
        LumeFrameDescriptor out;
        LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
        LumePoolStatus st = lume_frame_pool_consume_latest(ctx->pool, &out, &tok);
        if (st == LUME_POOL_OK) {
            CHECK(out.frame_seq > last_consumed_seq);
            last_consumed_seq = out.frame_seq;
            atomic_fetch_add_explicit(&ctx->consumed_ok, 1u, memory_order_relaxed);

            /* Simulate double-buffered GPU scanout: retire oldest GPU slot before storing new. */
            if (gpu_ring[ring_pos] != LUME_FRAME_TOKEN_INVALID) {
                CHECK(lume_frame_pool_release(ctx->pool, gpu_ring[ring_pos]) == LUME_POOL_OK);
            }
            gpu_ring[ring_pos] = tok;
            ring_pos ^= 1u;
        } else {
            CHECK(st == LUME_POOL_EMPTY);
            if (atomic_load_explicit(&ctx->producer_done, memory_order_acquire)) {
                break;
            }
            tiny_sleep_us(20);
        }
    }

    /* Drain any frames still held in simulated GPU scanout. */
    for (size_t i = 0u; i < 2u; ++i) {
        if (gpu_ring[i] != LUME_FRAME_TOKEN_INVALID) {
            CHECK(lume_frame_pool_release(ctx->pool, gpu_ring[i]) == LUME_POOL_OK);
            gpu_ring[i] = LUME_FRAME_TOKEN_INVALID;
        }
    }
    return NULL;
}

static void* qos_control_thread_fn(void* arg) {
    StressContext* ctx = (StressContext*)arg;
    uint32_t iter = 0u;
    while (!atomic_load_explicit(&ctx->producer_done, memory_order_acquire)) {
        tiny_sleep_us(150);
        if ((iter % 3u) == 0u) {
            CHECK(lume_frame_pool_drain(ctx->pool, NULL) == LUME_POOL_OK);
        } else {
            CHECK(lume_frame_pool_pause(ctx->pool, NULL) == LUME_POOL_OK);
            tiny_sleep_us(80);
            CHECK(lume_frame_pool_resume(ctx->pool) == LUME_POOL_OK);
            atomic_fetch_add_explicit(&ctx->pause_cycles, 1u, memory_order_relaxed);
        }
        LumeFramePoolStats stats;
        CHECK(lume_frame_pool_get_stats(ctx->pool, &stats) == LUME_POOL_OK);
        CHECK(stats.in_flight <= LUME_FRAME_POOL_MAX_IN_FLIGHT);
        iter++;
    }
    return NULL;
}

static void test_concurrent_producer_consumer_and_qos(void) {
    StressContext* ctx = (StressContext*)calloc(1u, sizeof(*ctx));
    CHECK(ctx != NULL);

    CHECK(lume_frame_pool_create(9u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &ctx->pool) == LUME_POOL_OK);
    ctx->tracker.per_seq_counts = ctx->released_counts;
    ctx->tracker.max_seq = STRESS_TOTAL_ATTEMPTS + 1u;
    ctx->tracker.reentrant_pool = ctx->pool;

    pthread_t prod_th;
    pthread_t cons_th;
    pthread_t qos_th;
    CHECK(pthread_create(&prod_th, NULL, producer_thread_fn, ctx) == 0);
    CHECK(pthread_create(&cons_th, NULL, consumer_thread_fn, ctx) == 0);
    CHECK(pthread_create(&qos_th, NULL, qos_control_thread_fn, ctx) == 0);

    CHECK(pthread_join(prod_th, NULL) == 0);
    CHECK(pthread_join(qos_th, NULL) == 0);
    CHECK(pthread_join(cons_th, NULL) == 0);

    /* Ensure any final unconsumed frame is drained cleanly before accounting check. */
    uint32_t still_consumed = 99u;
    CHECK(lume_frame_pool_drain(ctx->pool, &still_consumed) == LUME_POOL_OK);
    CHECK(still_consumed == 0u);

    LumeFramePoolStats st;
    CHECK(lume_frame_pool_get_stats(ctx->pool, &st) == LUME_POOL_OK);
    CHECK(st.in_flight == 0u);
    CHECK(st.submitted_total == atomic_load(&ctx->accepted_total));
    CHECK(st.released_total == st.submitted_total);
    CHECK(atomic_load(&ctx->tracker.total_calls) == st.submitted_total);
    CHECK(st.consumed_total == atomic_load(&ctx->consumed_ok));
    CHECK(st.submitted_total > 0u);

    /* Exact 1:1 release_cb verification across every single frame sequence number. */
    for (uint64_t seq = 1u; seq <= STRESS_TOTAL_ATTEMPTS; ++seq) {
        uint8_t was_accepted = atomic_load(&ctx->accepted[seq]);
        uint32_t rel_count = atomic_load(&ctx->released_counts[seq]);
        CHECK(rel_count == (uint32_t)was_accepted);
    }

    printf("  [stress] submitted=%llu consumed=%llu superseded=%llu drained=%llu "
           "dropped_full=%llu dropped_paused=%llu pause_cycles=%llu leaks=0\n",
           (unsigned long long)st.submitted_total,
           (unsigned long long)st.consumed_total,
           (unsigned long long)st.superseded_total,
           (unsigned long long)st.drained_total,
           (unsigned long long)st.dropped_full_total,
           (unsigned long long)st.dropped_paused_total,
           (unsigned long long)atomic_load(&ctx->pause_cycles));

    lume_frame_pool_destroy(ctx->pool);
    free(ctx);
}

int main(void) {
    printf("Running lume_frame_pool unit tests...\n");
    test_validation_and_contract_bounds();
    printf("  [PASS] test_validation_and_contract_bounds\n");

    test_bounded_three_in_flight_and_double_release();
    printf("  [PASS] test_bounded_three_in_flight_and_double_release\n");

    test_supersede_and_acquire_steal_nonblocking();
    printf("  [PASS] test_supersede_and_acquire_steal_nonblocking\n");

    test_pause_resume_drain_and_destroy_cleanup();
    printf("  [PASS] test_pause_resume_drain_and_destroy_cleanup\n");

    test_concurrent_producer_consumer_and_qos();
    printf("  [PASS] test_concurrent_producer_consumer_and_qos\n");

    printf("ALL lume_frame_pool tests PASSED.\n");
    return 0;
}
