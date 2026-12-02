/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L
#include "tile_scheduler_internal.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>

typedef struct TileSlot {
    LumeRtcTile* tile;
    uint32_t tile_id;
    LumeTileVisibility visibility;
} TileSlot;

struct LumeTileScheduler {
    TileSlot slots[LUME_TILE_SCHEDULER_MAX_TILES]; /* control thread */
    pthread_mutex_t feedback_mu;
    uint64_t next_idr_us; /* feedback_mu */
    bool sending_idr;     /* feedback_mu */
};

int lume_tile_scheduler_create(LumeTileScheduler** out) {
    if (out == NULL) {
        return -EINVAL;
    }
    *out = NULL;
    LumeTileScheduler* s = calloc(1, sizeof *s);
    if (s == NULL) {
        return -ENOMEM;
    }
    int rc = pthread_mutex_init(&s->feedback_mu, NULL);
    if (rc != 0) {
        free(s);
        return -rc;
    }
    *out = s;
    return 0;
}

int lume_tile_scheduler_admit(LumeTileScheduler* s, LumeRtcTile* t, uint32_t tile_id, LumeTileVisibility v) {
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
                return -EEXIST;
            }
            same_tier += other->visibility == v;
        }
    }
    if (slot == NULL || (v == LUME_TILE_FOCUS && same_tier != 0) ||
        (v == LUME_TILE_PERIPHERAL && same_tier >= LUME_TILE_SCHEDULER_MAX_PERIPHERAL)) {
        return -ENOSPC;
    }
    *slot = (TileSlot){t, tile_id, v};
    return 0;
}

void lume_tile_scheduler_detach(LumeTileScheduler* s, const LumeRtcTile* t) {
    for (size_t i = 0; s != NULL && i < LUME_TILE_SCHEDULER_MAX_TILES; ++i) {
        if (s->slots[i].tile == t) {
            s->slots[i] = (TileSlot){0};
            return;
        }
    }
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
    for (size_t i = 0; i < LUME_TILE_SCHEDULER_MAX_TILES; ++i) {
        if (s->slots[i].tile != NULL) {
            return -EBUSY;
        }
    }
    pthread_mutex_destroy(&s->feedback_mu);
    free(s);
    return 0;
}
