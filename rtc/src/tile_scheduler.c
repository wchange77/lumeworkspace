/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L
#include "tile_scheduler_internal.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lume_annexb.h"

typedef struct TileSlot {
    LumeRtcTile* tile;
    uint32_t tile_id;
    LumeTileVisibility visibility;
    uint32_t width;
    uint32_t height;
    uint32_t declared_fps; /* 0 = tier default */
    uint64_t window_start_us;
    uint64_t window_pixels_submitted;
    uint64_t last_submit_us;
    bool has_window;
    bool has_submitted;
    uint64_t dropped_nonref_budget;
} TileSlot;

struct LumeTileScheduler {
    pthread_mutex_t mu; /* guards slots[] and budget accounting */
    uint64_t max_pixels_per_sec;
    uint64_t dropped_nonref_budget;
    TileSlot slots[LUME_TILE_SCHEDULER_MAX_TILES];
    pthread_mutex_t feedback_mu;
    uint64_t next_idr_us; /* feedback_mu */
    bool sending_idr;     /* feedback_mu */
};

static uint32_t effective_fps(const TileSlot* slot) {
    if (slot->visibility == LUME_TILE_HIDDEN) {
        return 0u;
    }
    if (slot->declared_fps != 0u) {
        return slot->declared_fps;
    }
    return slot->visibility == LUME_TILE_FOCUS ? LUME_TILE_SCHEDULER_FOCUS_DEFAULT_FPS
                                               : LUME_TILE_SCHEDULER_PERIPHERAL_DEFAULT_FPS;
}

static uint64_t slot_declared_px_s(const TileSlot* slot) {
    uint32_t fps = effective_fps(slot);
    return (uint64_t)slot->width * (uint64_t)slot->height * (uint64_t)fps;
}

int lume_tile_scheduler_create_with_budget(uint64_t max_pixels_per_sec, LumeTileScheduler** out) {
    if (out == NULL || max_pixels_per_sec == 0u) {
        return -EINVAL;
    }
    *out = NULL;
    LumeTileScheduler* s = calloc(1, sizeof *s);
    if (s == NULL) {
        return -ENOMEM;
    }
    s->max_pixels_per_sec = max_pixels_per_sec;
    int rc = pthread_mutex_init(&s->mu, NULL);
    if (rc != 0) {
        free(s);
        return -rc;
    }
    rc = pthread_mutex_init(&s->feedback_mu, NULL);
    if (rc != 0) {
        pthread_mutex_destroy(&s->mu);
        free(s);
        return -rc;
    }
    *out = s;
    return 0;
}

int lume_tile_scheduler_create(LumeTileScheduler** out) {
    return lume_tile_scheduler_create_with_budget(LUME_TILE_SCHEDULER_DEFAULT_MAX_PIXELS_PER_SEC, out);
}

uint64_t lume_tile_scheduler_max_budget(const LumeTileScheduler* s) {
    return s != NULL ? s->max_pixels_per_sec : 0u;
}

bool lume_tile_scheduler_dims_allowed(const LumeTileScheduler* s, uint32_t width, uint32_t height) {
    if (s == NULL || width == 0u || height == 0u) {
        return false;
    }
    uint32_t long_side = width >= height ? width : height;
    uint32_t short_side = width >= height ? height : width;
    if (s->max_pixels_per_sec > LUME_TILE_SCHEDULER_DEFAULT_MAX_PIXELS_PER_SEC) {
        return long_side <= 4096u && short_side <= 2160u;
    }
    return long_side <= 1920u && short_side <= 1080u;
}

int lume_tile_scheduler_admit(LumeTileScheduler* s, LumeRtcTile* t, uint32_t tile_id, uint32_t width,
                              uint32_t height, LumeTileVisibility v) {
    if (s == NULL || t == NULL) {
        return -EINVAL;
    }
    pthread_mutex_lock(&s->mu);
    TileSlot* slot = NULL;
    unsigned same_tier = 0;
    for (size_t i = 0; i < LUME_TILE_SCHEDULER_MAX_TILES; ++i) {
        TileSlot* other = &s->slots[i];
        if (other->tile == t) {
            slot = other;
        } else if (other->tile == NULL) {
            if (slot == NULL) {
                slot = other;
            }
        } else {
            if (other->tile_id == tile_id) {
                pthread_mutex_unlock(&s->mu);
                return -EEXIST;
            }
            same_tier += other->visibility == v;
        }
    }
    if (slot == NULL || (v == LUME_TILE_FOCUS && same_tier != 0) ||
        (v == LUME_TILE_PERIPHERAL && same_tier >= LUME_TILE_SCHEDULER_MAX_PERIPHERAL)) {
        pthread_mutex_unlock(&s->mu);
        return -ENOSPC;
    }
    bool existing = (slot->tile == t);
    slot->tile = t;
    slot->tile_id = tile_id;
    slot->visibility = v;
    if (!existing) {
        slot->width = width;
        slot->height = height;
        slot->declared_fps = 0u;
        slot->window_start_us = 0u;
        slot->window_pixels_submitted = 0u;
        slot->last_submit_us = 0u;
        slot->has_window = false;
        slot->has_submitted = false;
        slot->dropped_nonref_budget = 0u;
    } else if (v == LUME_TILE_HIDDEN) {
        slot->window_start_us = 0u;
        slot->window_pixels_submitted = 0u;
        slot->last_submit_us = 0u;
        slot->has_window = false;
        slot->has_submitted = false;
    }
    pthread_mutex_unlock(&s->mu);
    return 0;
}

int lume_tile_scheduler_set_tile_stream_params(LumeTileScheduler* s, LumeRtcTile* t, uint32_t width,
                                               uint32_t height, uint32_t declared_fps) {
    if (s == NULL || t == NULL || width == 0u || height == 0u || declared_fps > 240u) {
        return -EINVAL;
    }
    if (!lume_tile_scheduler_dims_allowed(s, width, height)) {
        return -ERANGE;
    }
    pthread_mutex_lock(&s->mu);
    int rc = -ENOENT;
    for (size_t i = 0; i < LUME_TILE_SCHEDULER_MAX_TILES; ++i) {
        if (s->slots[i].tile == t) {
            s->slots[i].width = width;
            s->slots[i].height = height;
            s->slots[i].declared_fps = declared_fps;
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&s->mu);
    return rc;
}

bool lume_tile_scheduler_filter_au(LumeTileScheduler* s, uint32_t tile_id, uint32_t codec, const uint8_t* au,
                                   size_t len, uint64_t now_us) {
    if (s == NULL || au == NULL || len == 0) {
        return true;
    }
    if (lume_annexb_is_param_only(au, len, codec)) {
        return true;
    }
    pthread_mutex_lock(&s->mu);
    TileSlot* target = NULL;
    uint64_t focus_px_s = 0u;
    uint32_t active_peripheral = 0u;
    for (size_t i = 0; i < LUME_TILE_SCHEDULER_MAX_TILES; ++i) {
        TileSlot* sl = &s->slots[i];
        if (sl->tile == NULL) {
            continue;
        }
        if (sl->tile_id == tile_id) {
            target = sl;
        }
        if (sl->visibility == LUME_TILE_FOCUS) {
            focus_px_s += slot_declared_px_s(sl);
        } else if (sl->visibility == LUME_TILE_PERIPHERAL) {
            active_peripheral++;
        }
    }
    if (target == NULL || target->visibility == LUME_TILE_HIDDEN) {
        pthread_mutex_unlock(&s->mu);
        return true;
    }

    uint64_t frame_px = (uint64_t)target->width * (uint64_t)target->height;
    if (frame_px == 0u) {
        pthread_mutex_unlock(&s->mu);
        return true;
    }
    if (!target->has_window || now_us < target->window_start_us ||
        now_us - target->window_start_us >= 1000000ull) {
        target->has_window = true;
        target->window_start_us = now_us;
        target->window_pixels_submitted = 0u;
    }

    if (target->visibility == LUME_TILE_PERIPHERAL) {
        uint64_t remaining_px_s = (s->max_pixels_per_sec > focus_px_s) ? (s->max_pixels_per_sec - focus_px_s) : 0u;
        uint64_t tile_budget_px_s = active_peripheral > 0u ? (remaining_px_s / active_peripheral) : 0u;

        if (lume_annexb_is_nonref(au, len, codec)) {
            bool over_window = (tile_budget_px_s == 0u) ||
                               (target->window_pixels_submitted + frame_px > tile_budget_px_s);
            uint64_t min_interval_us =
                tile_budget_px_s > 0u ? ((frame_px * 1000000ull) / tile_budget_px_s) : UINT64_MAX;
            bool over_rate = (target->has_submitted && now_us >= target->last_submit_us &&
                              (now_us - target->last_submit_us) < min_interval_us);
            if (over_window || over_rate) {
                target->dropped_nonref_budget++;
                s->dropped_nonref_budget++;
                pthread_mutex_unlock(&s->mu);
                return false;
            }
        }
    }

    target->window_pixels_submitted += frame_px;
    target->last_submit_us = now_us;
    target->has_submitted = true;
    pthread_mutex_unlock(&s->mu);
    return true;
}

bool lume_tile_scheduler_budget_cb(void* ctx, uint32_t tile_id, uint32_t codec, const uint8_t* au, size_t len,
                                   uint64_t now_us) {
    return lume_tile_scheduler_filter_au((LumeTileScheduler*)ctx, tile_id, codec, au, len, now_us);
}

void lume_tile_scheduler_get_stats(LumeTileScheduler* s, LumeTileSchedulerStats* out) {
    if (s == NULL || out == NULL) {
        return;
    }
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&s->mu);
    out->max_pixels_per_sec = s->max_pixels_per_sec;
    out->dropped_nonref_budget = s->dropped_nonref_budget;
    for (size_t i = 0; i < LUME_TILE_SCHEDULER_MAX_TILES; ++i) {
        const TileSlot* sl = &s->slots[i];
        if (sl->tile == NULL) {
            continue;
        }
        if (sl->visibility == LUME_TILE_FOCUS) {
            out->active_focus++;
            out->focus_pixels_per_sec += slot_declared_px_s(sl);
        } else if (sl->visibility == LUME_TILE_PERIPHERAL) {
            out->active_peripheral++;
            out->peripheral_declared_px_s += slot_declared_px_s(sl);
        } else {
            out->active_hidden++;
        }
    }
    uint64_t remaining = (out->max_pixels_per_sec > out->focus_pixels_per_sec)
                             ? (out->max_pixels_per_sec - out->focus_pixels_per_sec)
                             : 0u;
    out->peripheral_budget_px_s = remaining;
    uint64_t periph_alloc =
        out->peripheral_declared_px_s < remaining ? out->peripheral_declared_px_s : remaining;
    out->total_allocated_px_s = out->focus_pixels_per_sec + periph_alloc;
    pthread_mutex_unlock(&s->mu);
}

void lume_tile_scheduler_detach(LumeTileScheduler* s, const LumeRtcTile* t) {
    if (s == NULL) {
        return;
    }
    pthread_mutex_lock(&s->mu);
    for (size_t i = 0; i < LUME_TILE_SCHEDULER_MAX_TILES; ++i) {
        if (s->slots[i].tile == t) {
            s->slots[i] = (TileSlot){0};
            break;
        }
    }
    pthread_mutex_unlock(&s->mu);
}

uint64_t lume_tile_scheduler_reserve_idr(void* ctx, uint64_t now_us) {
    LumeTileScheduler* s = ctx;
    pthread_mutex_lock(&s->feedback_mu);
    uint64_t due = s->next_idr_us;
    if (s->sending_idr) {
        due = now_us + LUME_TILE_SCHEDULER_IDR_SPACING_US;
    } else if (due <= now_us) {
        due = now_us;
        s->sending_idr = true;
    }
    pthread_mutex_unlock(&s->feedback_mu);
    return due;
}

void lume_tile_scheduler_finish_idr(LumeTileScheduler* s) {
    pthread_mutex_lock(&s->feedback_mu);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    s->next_idr_us = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u +
                     LUME_TILE_SCHEDULER_IDR_SPACING_US;
    s->sending_idr = false;
    pthread_mutex_unlock(&s->feedback_mu);
}

int lume_tile_scheduler_destroy(LumeTileScheduler* s) {
    if (s == NULL) {
        return 0;
    }
    pthread_mutex_lock(&s->mu);
    for (size_t i = 0; i < LUME_TILE_SCHEDULER_MAX_TILES; ++i) {
        if (s->slots[i].tile != NULL) {
            pthread_mutex_unlock(&s->mu);
            return -EBUSY;
        }
    }
    pthread_mutex_unlock(&s->mu);
    pthread_mutex_destroy(&s->feedback_mu);
    pthread_mutex_destroy(&s->mu);
    free(s);
    return 0;
}
