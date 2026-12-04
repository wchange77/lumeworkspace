/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_TILE_SCHEDULER_H
#define LUME_TILE_SCHEDULER_H

#include "lume_rtc_android.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_TILE_SCHEDULER_MAX_TILES 6u
#define LUME_TILE_SCHEDULER_MAX_PERIPHERAL 5u
#define LUME_TILE_SCHEDULER_IDR_SPACING_US 6000u
/* Default RK3566 hardware decode budget: 1*1920*1080*60 + 2*1280*720*15 = 152,064,000 px/s. */
#define LUME_TILE_SCHEDULER_DEFAULT_MAX_PIXELS_PER_SEC 152064000ull
#define LUME_TILE_SCHEDULER_FOCUS_DEFAULT_FPS 60u
#define LUME_TILE_SCHEDULER_PERIPHERAL_DEFAULT_FPS 15u

typedef struct LumeTileScheduler LumeTileScheduler;

typedef struct LumeTileSchedulerStats {
    uint64_t max_pixels_per_sec;
    uint64_t focus_pixels_per_sec;
    uint64_t peripheral_declared_px_s;
    uint64_t peripheral_budget_px_s;
    uint64_t total_allocated_px_s;
    uint64_t dropped_nonref_budget;
    uint32_t active_focus;
    uint32_t active_peripheral;
    uint32_t active_hidden;
} LumeTileSchedulerStats;

/* One scheduler per decode budget (default RK3566: 152,064,000 px/s). */
LUME_RTC_EXPORT int lume_tile_scheduler_create(LumeTileScheduler** out);

/* Creates a scheduler with an explicit hardware pixels/sec decode budget
 * (e.g., RK3588 / NUC / custom unit-test budgets). */
LUME_RTC_EXPORT int lume_tile_scheduler_create_with_budget(uint64_t max_pixels_per_sec, LumeTileScheduler** out);

/* Attach before start. The initial visibility reserves its tier even before
 * start. -ENOSPC if the tier or table is full, -EEXIST for a duplicate tile ID.
 * The tile leaves the scheduler on successful destroy. */
LUME_RTC_EXPORT int lume_tile_scheduler_attach(LumeTileScheduler* s, LumeRtcTile* t);

/* Apply visibility and return the admission result. -ENOSPC leaves the old
 * visibility in effect. Stopped tiles release their admission. */
LUME_RTC_EXPORT int lume_tile_scheduler_set_visibility(LumeTileScheduler* s, LumeRtcTile* t, LumeTileVisibility v);

/* Updates declared coded resolution and target FPS for an attached tile
 * (declared_fps == 0 uses tier defaults: 60 focus, 15 peripheral). */
LUME_RTC_EXPORT int lume_tile_scheduler_set_tile_stream_params(LumeTileScheduler* s, LumeRtcTile* t,
                                                               uint32_t width, uint32_t height,
                                                               uint32_t declared_fps);

/* Evaluates an incoming AU against the hardware pixels/sec budget.
 * Returns true to decode, false to drop a PERIPHERAL non-reference AU
 * (H.264 nal_ref_idc==0; H.265 TRAIL_N/TSA_N/STSA_N/RADL_N/RASL_N) when
 * over budget, incrementing dropped_nonref_budget. */
LUME_RTC_EXPORT bool lume_tile_scheduler_filter_au(LumeTileScheduler* s, uint32_t tile_id, uint32_t codec,
                                                   const uint8_t* au, size_t len, uint64_t now_us);

/* Captures current budget allocations and dropped_nonref_budget counter. */
LUME_RTC_EXPORT void lume_tile_scheduler_get_stats(LumeTileScheduler* s, LumeTileSchedulerStats* out);

/* -EBUSY until all attached tiles have been destroyed. NULL is a no-op. */
LUME_RTC_EXPORT int lume_tile_scheduler_destroy(LumeTileScheduler* s);

#ifdef __cplusplus
}
#endif
#endif
