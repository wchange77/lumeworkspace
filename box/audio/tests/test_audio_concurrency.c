/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Multi-threaded lock-free stress test under ASan + UBSan:
 *   - 6 concurrent producer threads pushing continuous f32 & s16 stereo audio
 *     (plus occasional NaN/Inf injection)
 *   - 1 controller thread rapidly rotating focus/mix_all/lock, changing focus,
 *     detaching/re-attaching/FIFO-evicting tiles, and ramping master volume/mute
 *   - 1 real-time consumer thread rendering 240-frame (5 ms) blocks continuously
 *
 * Verifies zero data races, zero crashes, zero NaN/Inf, zero clipping beyond
 * [-1.0f, 1.0f], and clean shutdown.
 */

#if defined(__linux__) && !defined(__ANDROID__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_audio_bus.h"

#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#define NUM_PRODUCERS  6u
#define RENDER_BLOCKS  3000u
#define BLOCK_FRAMES   240u
#define BASE_CLOCK_US  1000000ULL

typedef struct ProducerCtx {
    LumeAudioBus *bus;
    uint32_t base_tile_id;
    atomic_bool *stop_flag;
    atomic_uint_fast64_t *virtual_clock_us;
    atomic_uint_fast64_t pushes;
} ProducerCtx;

typedef struct ControllerCtx {
    LumeAudioBus *bus;
    atomic_bool *stop_flag;
    atomic_uint_fast64_t ops;
} ControllerCtx;

static void *producer_thread(void *arg) {
    ProducerCtx *ctx = (ProducerCtx *)arg;
    float f32_buf[128 * 2];
    int16_t s16_buf[128 * 2];
    uint32_t iter = 0u;

    while (!atomic_load_explicit(ctx->stop_flag, memory_order_acquire)) {
        uint32_t tile_id = ctx->base_tile_id;
        if ((iter & 31u) == 0u) {
            /* Periodically also probe high tile_ids created by FIFO eviction. */
            tile_id = ctx->base_tile_id + ((iter >> 5) % 3u) * NUM_PRODUCERS;
        }

        /*
         * Tag frames on the consumer's shared virtual CLOCK_MONOTONIC timeline
         * (matching real Contract 5 producers). Using the unthrottled spin
         * counter `iter` as a fake clock races tens of seconds ahead of
         * render_at_f32() under 1-2 vCPU scheduling and traps slots in
         * compute_slot_avsync() gross-skew hold (>250 ms ahead -> silence).
         */
        uint64_t pts_us = atomic_load_explicit(ctx->virtual_clock_us, memory_order_relaxed);
        size_t written = 0u;
        if ((iter & 1u) == 0u) {
            for (size_t i = 0u; i < 128u; i++) {
                float v = sinf((float)(iter * 128u + i) * 0.05f * (float)ctx->base_tile_id);
                f32_buf[i * 2u] = v;
                f32_buf[i * 2u + 1u] = -v;
            }
            if ((iter & 63u) == 0u) {
                f32_buf[0] = NAN;
                f32_buf[1] = INFINITY;
            }
            LumeAudioFrameF32 frame;
            frame.pts_us = pts_us;
            frame.samples_f32 = f32_buf;
            frame.frames = 128u;
            (void)lume_audio_bus_push_frame_f32(ctx->bus, tile_id, &frame, &written);
        } else {
            for (size_t i = 0u; i < 128u; i++) {
                int16_t v = (int16_t)(20000.0f * sinf((float)(iter * 128u + i) * 0.03f));
                s16_buf[i * 2u] = v;
                s16_buf[i * 2u + 1u] = v;
            }
            LumeAudioFrameS16 frame;
            frame.pts_us = pts_us;
            frame.samples_s16 = s16_buf;
            frame.frames = 128u;
            (void)lume_audio_bus_push_frame_s16(ctx->bus, tile_id, &frame, &written);
        }

        atomic_fetch_add_explicit(&ctx->pushes, 1u, memory_order_relaxed);
        iter++;
    }
    return NULL;
}

static void *controller_thread(void *arg) {
    ControllerCtx *ctx = (ControllerCtx *)arg;
    uint32_t step = 0u;

    while (!atomic_load_explicit(ctx->stop_flag, memory_order_acquire)) {
        uint32_t mode_sel = step % 3u;
        uint32_t tile = (step % NUM_PRODUCERS) + 1u;

        if (mode_sel == 0u) {
            (void)lume_audio_bus_set_route(ctx->bus, LUME_AUDIO_ROUTE_FOCUS, 0u);
            (void)lume_audio_bus_set_focused_tile(ctx->bus, tile);
        } else if (mode_sel == 1u) {
            (void)lume_audio_bus_set_route(ctx->bus, LUME_AUDIO_ROUTE_MIX_ALL, 0u);
        } else {
            (void)lume_audio_bus_set_route(ctx->bus, LUME_AUDIO_ROUTE_LOCK, tile);
            (void)lume_audio_bus_set_focused_tile(ctx->bus, (tile % NUM_PRODUCERS) + 1u);
        }

        if ((step % 17u) == 0u) {
            (void)lume_audio_bus_detach_tile(ctx->bus, tile);
            (void)lume_audio_bus_attach_tile(ctx->bus, tile);
        }
        if ((step % 29u) == 0u) {
            uint32_t newcomer = 100u + (step % 12u);
            uint32_t evicted = 0u;
            (void)lume_audio_bus_attach_tile_fifo(ctx->bus, newcomer, &evicted);
            if (evicted != 0u && evicted <= NUM_PRODUCERS) {
                (void)lume_audio_bus_detach_tile(ctx->bus, newcomer);
                (void)lume_audio_bus_attach_tile(ctx->bus, evicted);
            }
        }
        if ((step % 11u) == 0u) {
            float vol = (float)(((step / 11u) % 10u) + 1u) * 0.1f;
            (void)lume_audio_bus_set_master_volume(ctx->bus, vol);
            (void)lume_audio_bus_set_tile_latency_us(ctx->bus, tile, (step % 5u) * 10000u);
        }
        if ((step % 23u) == 0u) {
            (void)lume_audio_bus_set_mute(ctx->bus, ((step / 23u) & 1u) != 0u);
        }

        /* Exercise concurrent diagnostic reads alongside RT consumer. */
        if ((step % 19u) == 0u) {
            LumeAudioBusStats bs;
            LumeAudioTileStats ts;
            lume_audio_bus_get_stats(ctx->bus, &bs);
            (void)lume_audio_bus_get_tile_stats(ctx->bus, tile, &ts);
        }

        atomic_fetch_add_explicit(&ctx->ops, 1u, memory_order_relaxed);
        step++;
    }
    return NULL;
}

int main(void) {
    LumeAudioBus *bus = NULL;
    if (lume_audio_bus_create(NULL, &bus) != LUME_AUDIO_OK) {
        fprintf(stderr, "FAIL: lume_audio_bus_create\n");
        return 1;
    }

    for (uint32_t t = 1u; t <= NUM_PRODUCERS; t++) {
        if (lume_audio_bus_attach_tile(bus, t) != LUME_AUDIO_OK) {
            fprintf(stderr, "FAIL: attach tile %u\n", (unsigned int)t);
            lume_audio_bus_destroy(bus);
            return 1;
        }
    }
    (void)lume_audio_bus_set_focused_tile(bus, 1u);

    atomic_bool stop_flag;
    atomic_init(&stop_flag, false);
    atomic_uint_fast64_t virtual_clock_us;
    atomic_init(&virtual_clock_us, BASE_CLOCK_US);

    pthread_t prod_threads[NUM_PRODUCERS];
    ProducerCtx prod_ctx[NUM_PRODUCERS];
    for (uint32_t i = 0u; i < NUM_PRODUCERS; i++) {
        prod_ctx[i].bus = bus;
        prod_ctx[i].base_tile_id = i + 1u;
        prod_ctx[i].stop_flag = &stop_flag;
        prod_ctx[i].virtual_clock_us = &virtual_clock_us;
        atomic_init(&prod_ctx[i].pushes, 0u);
        if (pthread_create(&prod_threads[i], NULL, producer_thread, &prod_ctx[i]) != 0) {
            fprintf(stderr, "FAIL: create producer thread %u\n", (unsigned int)i);
            return 1;
        }
    }

    pthread_t ctrl_thread;
    ControllerCtx ctrl_ctx;
    ctrl_ctx.bus = bus;
    ctrl_ctx.stop_flag = &stop_flag;
    atomic_init(&ctrl_ctx.ops, 0u);
    if (pthread_create(&ctrl_thread, NULL, controller_thread, &ctrl_ctx) != 0) {
        fprintf(stderr, "FAIL: create controller thread\n");
        return 1;
    }

    /*
     * Ensure both the controller and at least one producer have started before
     * rendering so an overloaded 1-vCPU scheduler cannot finish RENDER_BLOCKS
     * empty before worker threads receive their first time slice.
     */
    while (atomic_load_explicit(&ctrl_ctx.ops, memory_order_relaxed) == 0u) {
        sched_yield();
    }
    for (;;) {
        LumeAudioBusStats init_stats;
        lume_audio_bus_get_stats(bus, &init_stats);
        if (init_stats.pushed_frames > 0u) {
            break;
        }
        sched_yield();
    }

    /* Real-time consumer renders RENDER_BLOCKS blocks of 240 frames (5 ms quanta). */
    float render_buf[BLOCK_FRAMES * 2];
    uint64_t bad_samples = 0u;
    uint64_t nonzero_samples = 0u;

    for (uint32_t b = 0u; b < RENDER_BLOCKS; b++) {
        uint64_t ts_us = BASE_CLOCK_US + ((uint64_t)b * BLOCK_FRAMES * 1000000ULL) /
                                             (uint64_t)LUME_AUDIO_SAMPLE_RATE;
        atomic_store_explicit(&virtual_clock_us, ts_us, memory_order_relaxed);
        size_t got = lume_audio_bus_render_at_f32(bus, render_buf, BLOCK_FRAMES, ts_us);
        if (got != BLOCK_FRAMES) {
            bad_samples++;
            continue;
        }
        for (size_t s = 0u; s < BLOCK_FRAMES * 2u; s++) {
            float v = render_buf[s];
            if (!isfinite(v) || v < -1.0f || v > 1.0f) {
                bad_samples++;
            } else if (v != 0.0f) {
                nonzero_samples++;
            }
        }
        if ((b & 63u) == 63u) {
            sched_yield();
        }
    }

    atomic_store_explicit(&stop_flag, true, memory_order_release);
    (void)pthread_join(ctrl_thread, NULL);
    for (uint32_t i = 0u; i < NUM_PRODUCERS; i++) {
        (void)pthread_join(prod_threads[i], NULL);
    }

    LumeAudioBusStats stats;
    lume_audio_bus_get_stats(bus, &stats);
    lume_audio_bus_destroy(bus);

    if (bad_samples != 0u) {
        fprintf(stderr, "FAIL: detected %llu bad/non-finite/clipped samples\n",
                (unsigned long long)bad_samples);
        return 1;
    }
    if (stats.rendered_frames != (uint64_t)RENDER_BLOCKS * BLOCK_FRAMES) {
        fprintf(stderr, "FAIL: rendered_frames mismatch (%llu)\n",
                (unsigned long long)stats.rendered_frames);
        return 1;
    }
    if (atomic_load_explicit(&ctrl_ctx.ops, memory_order_relaxed) == 0u ||
        nonzero_samples == 0u) {
        fprintf(stderr, "FAIL: stress test produced no activity (ops=%llu, nonzero=%llu)\n",
                (unsigned long long)atomic_load_explicit(&ctrl_ctx.ops, memory_order_relaxed),
                (unsigned long long)nonzero_samples);
        return 1;
    }

    printf("test_audio_concurrency: ALL PASSED (rendered=%llu frames, pushed=%llu, ctrl_ops=%llu, nonzero=%llu, sanitized=%llu)\n",
           (unsigned long long)stats.rendered_frames,
           (unsigned long long)stats.pushed_frames,
           (unsigned long long)atomic_load_explicit(&ctrl_ctx.ops, memory_order_relaxed),
           (unsigned long long)nonzero_samples,
           (unsigned long long)stats.sanitized_samples);
    return 0;
}
