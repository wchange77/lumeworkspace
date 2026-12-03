/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_TILE_SCHEDULER_INTERNAL_H
#define LUME_TILE_SCHEDULER_INTERNAL_H

#include "lume_tile_scheduler.h"

/* Tile lifecycle hooks. */
int lume_tile_scheduler_admit(LumeTileScheduler* s, LumeRtcTile* t, uint32_t tile_id, LumeTileVisibility v);
void lume_tile_scheduler_detach(LumeTileScheduler* s, const LumeRtcTile* t);
uint64_t lume_tile_scheduler_reserve_idr(void* ctx, uint64_t now_us);
void lume_tile_scheduler_finish_idr(LumeTileScheduler* s);

#endif
