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

typedef struct LumeTileScheduler LumeTileScheduler;

/* One scheduler per decode budget. Use the same control thread as the tiles.
 * The source provides tier-sized streams: 1080p60 focus and 720p15 peripheral. */
LUME_RTC_EXPORT int lume_tile_scheduler_create(LumeTileScheduler** out);

/* Attach before start. The initial visibility reserves its tier even before
 * start. -ENOSPC if the tier or table is full, -EEXIST for a duplicate tile ID.
 * The tile leaves the scheduler on successful destroy. */
LUME_RTC_EXPORT int lume_tile_scheduler_attach(LumeTileScheduler* s, LumeRtcTile* t);

/* Apply visibility and return the admission result. -ENOSPC leaves the old
 * visibility in effect. Stopped tiles release their admission. */
LUME_RTC_EXPORT int lume_tile_scheduler_set_visibility(LumeTileScheduler* s, LumeRtcTile* t, LumeTileVisibility v);

/* -EBUSY until all attached tiles have been destroyed. NULL is a no-op. */
LUME_RTC_EXPORT int lume_tile_scheduler_destroy(LumeTileScheduler* s);

#ifdef __cplusplus
}
#endif
#endif
