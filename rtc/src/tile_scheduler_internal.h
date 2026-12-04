/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_TILE_SCHEDULER_INTERNAL_H
#define LUME_TILE_SCHEDULER_INTERNAL_H

#include "lume_tile_scheduler.h"

/* Tile lifecycle hooks. */
int lume_tile_scheduler_admit(LumeTileScheduler* s, LumeRtcTile* t, uint32_t tile_id, uint32_t width,
                              uint32_t height, LumeTileVisibility v);
void lume_tile_scheduler_detach(LumeTileScheduler* s, const LumeRtcTile* t);
uint64_t lume_tile_scheduler_reserve_idr(void* ctx, uint64_t now_us);
void lume_tile_scheduler_finish_idr(LumeTileScheduler* s);
uint64_t lume_tile_scheduler_max_budget(const LumeTileScheduler* s);
bool lume_tile_scheduler_dims_allowed(const LumeTileScheduler* s, uint32_t width, uint32_t height);
bool lume_tile_scheduler_budget_cb(void* ctx, uint32_t tile_id, uint32_t codec, const uint8_t* au,
                                   size_t len, uint64_t now_us);

#endif
