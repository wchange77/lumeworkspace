/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_direct_capture.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Fixed per-tile release-record ring (capacity 4 > max 3 in-flight frames) so
 * submit/release never allocate on the hot path and never collide with an
 * in-flight release_cb running outside the pool mutex.
 */
#define DIRECT_SLOT_RECORDS 4u

typedef struct DirectReleaseRecord {
    _Atomic bool in_use;
    int64_t native_handle;
    LumeDirectSurfaceHooks hooks;
} DirectReleaseRecord;

typedef struct DirectTile {
    bool active;
    uint32_t tile_id;
    uint32_t width;
    uint32_t height;
    LumePixelFormat format;
    LumeHandleKind handle_kind;
    bool single_window;
    char label[LUME_DIRECT_MAX_LABEL + 1u];
    LumeDirectSurfaceHooks hooks;
    LumeFramePool* pool;
    uint64_t next_seq;
    DirectReleaseRecord records[DIRECT_SLOT_RECORDS];
} DirectTile;

struct LumeDirectSession {
    pthread_mutex_t mu;
    DirectTile tiles[LUME_DIRECT_MAX_TILES];
};

static void direct_release_cb(void* ctx, uint64_t frame_seq)
{
    (void)frame_seq;
    DirectReleaseRecord* rec = (DirectReleaseRecord*)ctx;
    if (rec == NULL) {
        return;
    }
    int64_t handle = rec->native_handle;
    LumeDirectSurfaceHooks hooks = rec->hooks;
    atomic_store_explicit(&rec->in_use, false, memory_order_release);
    if (hooks.release_handle != NULL) {
        hooks.release_handle(hooks.ctx, handle);
    }
}

static bool valid_direct_handle_kind(LumeHandleKind kind)
{
    return kind == LUME_HANDLE_DMABUF_FD ||
           kind == LUME_HANDLE_DXGI_SHARED ||
           kind == LUME_HANDLE_IOSURFACE ||
           kind == LUME_HANDLE_CPU_SHM;
}

static bool valid_pixel_format(LumePixelFormat fmt)
{
    return fmt == LUME_FMT_NV12 ||
           fmt == LUME_FMT_P010 ||
           fmt == LUME_FMT_BGRA8 ||
           fmt == LUME_FMT_RGBA8;
}

static DirectTile* find_tile_locked(LumeDirectSession* s, uint32_t tile_id)
{
    for (size_t i = 0; i < LUME_DIRECT_MAX_TILES; ++i) {
        if (s->tiles[i].active && s->tiles[i].tile_id == tile_id) {
            return &s->tiles[i];
        }
    }
    return NULL;
}

static DirectReleaseRecord* claim_record(DirectTile* t, int64_t handle)
{
    for (size_t i = 0; i < DIRECT_SLOT_RECORDS; ++i) {
        bool expected = false;
        if (atomic_compare_exchange_strong_explicit(
                &t->records[i].in_use,
                &expected,
                true,
                memory_order_acq_rel,
                memory_order_acquire)) {
            t->records[i].native_handle = handle;
            t->records[i].hooks = t->hooks;
            return &t->records[i];
        }
    }
    return NULL;
}

static LumeDirectStatus map_pool_status(LumePoolStatus st)
{
    switch (st) {
    case LUME_POOL_OK:
        return LUME_DIRECT_OK;
    case LUME_POOL_EMPTY:
        return LUME_DIRECT_EMPTY;
    case LUME_POOL_ERR_PAUSED:
        return LUME_DIRECT_ERR_PAUSED;
    case LUME_POOL_ERR_FULL:
        return LUME_DIRECT_ERR_FULL;
    case LUME_POOL_ERR_OOM:
        return LUME_DIRECT_ERR_OOM;
    default:
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
}

LumeDirectStatus lume_direct_session_create(LumeDirectSession** out_session)
{
    if (out_session == NULL) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    *out_session = NULL;

    LumeDirectSession* s = (LumeDirectSession*)calloc(1u, sizeof(*s));
    if (s == NULL) {
        return LUME_DIRECT_ERR_OOM;
    }
    if (pthread_mutex_init(&s->mu, NULL) != 0) {
        free(s);
        return LUME_DIRECT_ERR_OOM;
    }
    *out_session = s;
    return LUME_DIRECT_OK;
}

void lume_direct_session_destroy(LumeDirectSession* session)
{
    if (session == NULL) {
        return;
    }
    LumeFramePool* pools[LUME_DIRECT_MAX_TILES] = {0};
    size_t count = 0;

    pthread_mutex_lock(&session->mu);
    for (size_t i = 0; i < LUME_DIRECT_MAX_TILES; ++i) {
        if (session->tiles[i].active) {
            pools[count++] = session->tiles[i].pool;
            session->tiles[i].pool = NULL;
            session->tiles[i].active = false;
        }
    }
    pthread_mutex_unlock(&session->mu);

    /* Destroy pools outside session->mu so release_cb hooks never deadlock. */
    for (size_t i = 0; i < count; ++i) {
        lume_frame_pool_destroy(pools[i]);
    }
    pthread_mutex_destroy(&session->mu);
    free(session);
}

LumeDirectStatus lume_direct_tile_attach(LumeDirectSession* session,
                                         const LumeDirectTileConfig* cfg)
{
    if (session == NULL || cfg == NULL || cfg->tile_id == 0u ||
        cfg->width == 0u || cfg->height == 0u ||
        !valid_pixel_format(cfg->format) ||
        !valid_direct_handle_kind(cfg->handle_kind) ||
        cfg->pool_capacity == 0u || cfg->pool_capacity > LUME_FRAME_POOL_MAX_IN_FLIGHT ||
        cfg->label == NULL || cfg->label[0] == '\0') {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    size_t label_len = strlen(cfg->label);
    if (label_len > LUME_DIRECT_MAX_LABEL) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&session->mu);
    if (find_tile_locked(session, cfg->tile_id) != NULL) {
        pthread_mutex_unlock(&session->mu);
        return LUME_DIRECT_ERR_ALREADY_EXISTS;
    }

    DirectTile* slot = NULL;
    for (size_t i = 0; i < LUME_DIRECT_MAX_TILES; ++i) {
        if (!session->tiles[i].active) {
            slot = &session->tiles[i];
            break;
        }
    }
    if (slot == NULL) {
        pthread_mutex_unlock(&session->mu);
        return LUME_DIRECT_ERR_MAX_TILES;
    }

    LumeFramePool* pool = NULL;
    LumePoolStatus pst = lume_frame_pool_create(cfg->tile_id, cfg->pool_capacity, &pool);
    if (pst != LUME_POOL_OK) {
        pthread_mutex_unlock(&session->mu);
        return map_pool_status(pst);
    }

    memset(slot, 0, sizeof(*slot));
    slot->active = true;
    slot->tile_id = cfg->tile_id;
    slot->width = cfg->width;
    slot->height = cfg->height;
    slot->format = cfg->format;
    slot->handle_kind = cfg->handle_kind;
    slot->single_window = cfg->single_window;
    memcpy(slot->label, cfg->label, label_len + 1u);
    slot->hooks = cfg->hooks;
    slot->pool = pool;
    slot->next_seq = 1u;
    for (size_t i = 0; i < DIRECT_SLOT_RECORDS; ++i) {
        atomic_init(&slot->records[i].in_use, false);
    }

    pthread_mutex_unlock(&session->mu);
    return LUME_DIRECT_OK;
}

LumeDirectStatus lume_direct_tile_detach(LumeDirectSession* session, uint32_t tile_id)
{
    if (session == NULL || tile_id == 0u) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&session->mu);
    DirectTile* t = find_tile_locked(session, tile_id);
    if (t == NULL) {
        pthread_mutex_unlock(&session->mu);
        return LUME_DIRECT_ERR_NOT_FOUND;
    }
    LumeFramePool* pool = t->pool;
    t->pool = NULL;
    t->active = false;
    pthread_mutex_unlock(&session->mu);

    lume_frame_pool_destroy(pool);
    return LUME_DIRECT_OK;
}

LumeDirectStatus lume_direct_tile_reconfigure(LumeDirectSession* session,
                                              uint32_t tile_id,
                                              uint32_t width,
                                              uint32_t height,
                                              bool single_window)
{
    if (session == NULL || tile_id == 0u || width == 0u || height == 0u) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&session->mu);
    DirectTile* t = find_tile_locked(session, tile_id);
    if (t == NULL) {
        pthread_mutex_unlock(&session->mu);
        return LUME_DIRECT_ERR_NOT_FOUND;
    }
    t->width = width;
    t->height = height;
    t->single_window = single_window;
    LumeFramePool* pool = t->pool;
    pthread_mutex_unlock(&session->mu);

    return map_pool_status(lume_frame_pool_drain(pool, NULL));
}

LumeDirectStatus lume_direct_tile_set_visibility(LumeDirectSession* session,
                                                 uint32_t tile_id,
                                                 LumeDirectVisibility visibility)
{
    if (session == NULL || tile_id == 0u) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    if (visibility != LUME_DIRECT_VIS_FOCUS &&
        visibility != LUME_DIRECT_VIS_PERIPHERAL &&
        visibility != LUME_DIRECT_VIS_HIDDEN) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&session->mu);
    DirectTile* t = find_tile_locked(session, tile_id);
    if (t == NULL) {
        pthread_mutex_unlock(&session->mu);
        return LUME_DIRECT_ERR_NOT_FOUND;
    }
    LumeFramePool* pool = t->pool;
    pthread_mutex_unlock(&session->mu);

    if (visibility == LUME_DIRECT_VIS_HIDDEN) {
        return map_pool_status(lume_frame_pool_pause(pool, NULL));
    }
    return map_pool_status(lume_frame_pool_resume(pool));
}

LumeDirectStatus lume_direct_submit_frame(LumeDirectSession* session,
                                          uint32_t tile_id,
                                          const LumeDirectFrameInput* input,
                                          uint64_t* out_frame_seq)
{
    if (session == NULL || tile_id == 0u || input == NULL ||
        input->width == 0u || input->height == 0u || input->stride[0] == 0u) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&session->mu);
    DirectTile* t = find_tile_locked(session, tile_id);
    if (t == NULL) {
        pthread_mutex_unlock(&session->mu);
        return LUME_DIRECT_ERR_NOT_FOUND;
    }
    if (lume_frame_pool_is_paused(t->pool)) {
        pthread_mutex_unlock(&session->mu);
        return LUME_DIRECT_ERR_PAUSED;
    }

    bool retained = false;
    if (t->hooks.retain_handle != NULL) {
        if (!t->hooks.retain_handle(t->hooks.ctx, input->native_handle)) {
            pthread_mutex_unlock(&session->mu);
            return LUME_DIRECT_ERR_INVALID_ARG;
        }
        retained = true;
    }

    DirectReleaseRecord* rec = claim_record(t, input->native_handle);
    if (rec == NULL) {
        LumeDirectSurfaceHooks hooks = t->hooks;
        pthread_mutex_unlock(&session->mu);
        if (retained && hooks.release_handle != NULL) {
            hooks.release_handle(hooks.ctx, input->native_handle);
        }
        return LUME_DIRECT_ERR_FULL;
    }

    uint64_t seq = t->next_seq++;
    LumeFrameDescriptor desc;
    memset(&desc, 0, sizeof(desc));
    desc.tile_id = t->tile_id;
    desc.frame_seq = seq;
    desc.capture_ts_us = input->capture_ts_us;
    desc.decode_done_ts_us = input->capture_ts_us; /* Local zero-copy: zero decode stage */
    desc.width = input->width;
    desc.height = input->height;
    desc.stride[0] = input->stride[0];
    desc.stride[1] = input->stride[1];
    desc.offset[0] = input->offset[0];
    desc.offset[1] = input->offset[1];
    desc.modifier = input->modifier;
    desc.format = t->format;
    desc.handle_kind = t->handle_kind;
    desc.native_handle = input->native_handle;
    desc.release_cb = direct_release_cb;
    desc.release_ctx = rec;

    LumeFramePool* pool = t->pool;
    LumeDirectSurfaceHooks hooks = t->hooks;
    pthread_mutex_unlock(&session->mu);

    LumePoolStatus pst = lume_frame_pool_submit_direct(pool, &desc);
    if (pst != LUME_POOL_OK) {
        atomic_store_explicit(&rec->in_use, false, memory_order_release);
        if (retained && hooks.release_handle != NULL) {
            hooks.release_handle(hooks.ctx, input->native_handle);
        }
        return map_pool_status(pst);
    }

    if (out_frame_seq != NULL) {
        *out_frame_seq = seq;
    }
    return LUME_DIRECT_OK;
}

LumeDirectStatus lume_direct_consume_latest(LumeDirectSession* session,
                                            uint32_t tile_id,
                                            LumeFrameDescriptor* out_desc,
                                            LumeFrameToken* out_token)
{
    if (session == NULL || tile_id == 0u || out_desc == NULL || out_token == NULL) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&session->mu);
    DirectTile* t = find_tile_locked(session, tile_id);
    if (t == NULL) {
        pthread_mutex_unlock(&session->mu);
        return LUME_DIRECT_ERR_NOT_FOUND;
    }
    LumeFramePool* pool = t->pool;
    pthread_mutex_unlock(&session->mu);

    return map_pool_status(lume_frame_pool_consume_latest(pool, out_desc, out_token));
}

LumeDirectStatus lume_direct_release_frame(LumeDirectSession* session,
                                           uint32_t tile_id,
                                           LumeFrameToken consume_token)
{
    if (session == NULL || tile_id == 0u) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&session->mu);
    DirectTile* t = find_tile_locked(session, tile_id);
    if (t == NULL) {
        pthread_mutex_unlock(&session->mu);
        return LUME_DIRECT_ERR_NOT_FOUND;
    }
    LumeFramePool* pool = t->pool;
    pthread_mutex_unlock(&session->mu);

    return map_pool_status(lume_frame_pool_release(pool, consume_token));
}

LumeDirectStatus lume_direct_tile_get_stats(LumeDirectSession* session,
                                            uint32_t tile_id,
                                            LumeFramePoolStats* out_stats)
{
    if (session == NULL || tile_id == 0u || out_stats == NULL) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&session->mu);
    DirectTile* t = find_tile_locked(session, tile_id);
    if (t == NULL) {
        pthread_mutex_unlock(&session->mu);
        return LUME_DIRECT_ERR_NOT_FOUND;
    }
    LumeFramePool* pool = t->pool;
    pthread_mutex_unlock(&session->mu);

    return map_pool_status(lume_frame_pool_get_stats(pool, out_stats));
}

static bool json_escape(const char* src, char* dst, size_t cap, size_t* out_len)
{
    size_t pos = 0;
    for (const unsigned char* p = (const unsigned char*)src; *p != '\0'; ++p) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') {
            if (pos + 2u >= cap) {
                return false;
            }
            dst[pos++] = '\\';
            dst[pos++] = (char)c;
        } else if (c < 0x20u) {
            if (pos + 6u >= cap) {
                return false;
            }
            int w = snprintf(dst + pos, cap - pos, "\\u%04x", (unsigned int)c);
            if (w < 0 || (size_t)w >= cap - pos) {
                return false;
            }
            pos += (size_t)w;
        } else {
            if (pos + 1u >= cap) {
                return false;
            }
            dst[pos++] = (char)c;
        }
    }
    dst[pos] = '\0';
    if (out_len != NULL) {
        *out_len = pos;
    }
    return true;
}

LumeDirectStatus lume_direct_format_tile_upsert_ndjson(LumeDirectSession* session,
                                                       uint32_t tile_id,
                                                       bool online,
                                                       char* out_buf,
                                                       size_t out_cap,
                                                       size_t* out_len)
{
    if (session == NULL || tile_id == 0u || out_buf == NULL || out_cap == 0u) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }

    uint32_t width = 0;
    uint32_t height = 0;
    bool single_window = false;
    char label_copy[LUME_DIRECT_MAX_LABEL + 1u];

    pthread_mutex_lock(&session->mu);
    const DirectTile* t = find_tile_locked(session, tile_id);
    if (t == NULL) {
        pthread_mutex_unlock(&session->mu);
        return LUME_DIRECT_ERR_NOT_FOUND;
    }
    width = t->width;
    height = t->height;
    single_window = t->single_window;
    memcpy(label_copy, t->label, sizeof(label_copy));
    pthread_mutex_unlock(&session->mu);

    char escaped[LUME_DIRECT_MAX_LABEL * 6u + 1u];
    if (!json_escape(label_copy, escaped, sizeof(escaped), NULL)) {
        return LUME_DIRECT_ERR_BUFFER_SMALL;
    }

    int written = snprintf(
        out_buf,
        out_cap,
        "{\"v\":1,\"type\":\"tile.upsert\",\"tile_id\":%u,\"kind\":\"local\","
        "\"label\":\"%s\",\"width\":%u,\"height\":%u,\"online\":%s,"
        "\"audio_active\":false,\"single_window\":%s}",
        tile_id,
        escaped,
        width,
        height,
        online ? "true" : "false",
        single_window ? "true" : "false");
    if (written < 0 || (size_t)written >= out_cap) {
        return LUME_DIRECT_ERR_BUFFER_SMALL;
    }
    if (out_len != NULL) {
        *out_len = (size_t)written;
    }
    return LUME_DIRECT_OK;
}
