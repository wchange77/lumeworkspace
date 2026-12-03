/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Header-only C11 / C++17 integration glue connecting Contract 1 producers:
 *   1. Android RK3566 MediaCodec tile (`LumeRtcTile` in rtc/include/lume_rtc_android.h)
 *   2. Direct-Plug local capture tile (`LumeDirectSession` in direct/include/lume_direct_capture.h)
 * directly to the Box spatial runtime (`LumeBoxFrameSource` in box/include/lume_box_android.h).
 *
 * Critical status-code translation note:
 *   lume_rtc_tile_consume_latest_ahb() returns  1 on frame,  0 on empty, <0 on error,
 *   whereas LumeBoxFrameSource.consume_latest() expects LumePoolStatus:
 *   LUME_POOL_OK (0) on frame, LUME_POOL_EMPTY (1) on empty, <0 on error.
 * Always bind LumeRtcTile through lume_rtc_box_source_make() instead of passing
 * lume_rtc_tile_consume_latest_ahb() directly.
 */

#ifndef LUME_ANDROID_GLUE_H
#define LUME_ANDROID_GLUE_H

#include "lume_box_android.h"
#include "lume_direct_capture.h"
#include "lume_frame_ingress.h"
#include "lume_rtc_android.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef LUME_CODEC_H264
#define LUME_CODEC_H264 1u
#endif
#ifndef LUME_CODEC_H265
#define LUME_CODEC_H265 2u
#endif

static inline LumePoolStatus lume_rtc_box_source_consume(LumeFramePool* opaque_tile,
                                                         LumeFrameDescriptor* out_desc,
                                                         LumeFrameToken* out_token) {
    if (opaque_tile == NULL || out_desc == NULL || out_token == NULL) {
        return LUME_POOL_ERR_INVALID_ARG;
    }
    LumeRtcTile* tile = (LumeRtcTile*)(void*)opaque_tile;
    int rc = lume_rtc_tile_consume_latest_ahb(tile, out_desc, out_token);
    if (rc == 1) {
        return LUME_POOL_OK;
    }
    if (rc == 0) {
        return LUME_POOL_EMPTY;
    }
    return LUME_POOL_ERR_INVALID_ARG;
}

static inline LumePoolStatus lume_rtc_box_source_release(LumeFramePool* opaque_tile,
                                                         LumeFrameToken token) {
    if (opaque_tile == NULL || token == LUME_FRAME_TOKEN_INVALID) {
        return LUME_POOL_ERR_INVALID_TOKEN;
    }
    LumeRtcTile* tile = (LumeRtcTile*)(void*)opaque_tile;
    int rc = lume_rtc_tile_release_frame(tile, token);
    return rc == 0 ? LUME_POOL_OK : LUME_POOL_ERR_INVALID_TOKEN;
}

static inline LumeBoxFrameSource lume_rtc_box_source_make(LumeRtcTile* tile) {
    LumeBoxFrameSource src;
    src.pool = (LumeFramePool*)(void*)tile;
    src.consume_latest = lume_rtc_box_source_consume;
    src.release_frame = lume_rtc_box_source_release;
    return src;
}

typedef struct LumeDirectBoxBinding {
    LumeDirectSession* session;
    uint32_t tile_id;
} LumeDirectBoxBinding;

static inline LumePoolStatus lume_direct_box_source_consume(LumeFramePool* opaque_binding,
                                                            LumeFrameDescriptor* out_desc,
                                                            LumeFrameToken* out_token) {
    if (opaque_binding == NULL || out_desc == NULL || out_token == NULL) {
        return LUME_POOL_ERR_INVALID_ARG;
    }
    LumeDirectBoxBinding* b = (LumeDirectBoxBinding*)(void*)opaque_binding;
    if (b->session == NULL || b->tile_id == 0u) {
        return LUME_POOL_ERR_INVALID_ARG;
    }
    LumeDirectStatus rc = lume_direct_consume_latest(b->session, b->tile_id, out_desc, out_token);
    if (rc == LUME_DIRECT_OK) {
        return LUME_POOL_OK;
    }
    if (rc == LUME_DIRECT_EMPTY) {
        return LUME_POOL_EMPTY;
    }
    if (rc == LUME_DIRECT_ERR_PAUSED) {
        return LUME_POOL_ERR_PAUSED;
    }
    return LUME_POOL_ERR_INVALID_ARG;
}

static inline LumePoolStatus lume_direct_box_source_release(LumeFramePool* opaque_binding,
                                                            LumeFrameToken token) {
    if (opaque_binding == NULL || token == LUME_FRAME_TOKEN_INVALID) {
        return LUME_POOL_ERR_INVALID_TOKEN;
    }
    LumeDirectBoxBinding* b = (LumeDirectBoxBinding*)(void*)opaque_binding;
    if (b->session == NULL || b->tile_id == 0u) {
        return LUME_POOL_ERR_INVALID_ARG;
    }
    LumeDirectStatus rc = lume_direct_release_frame(b->session, b->tile_id, token);
    return rc == LUME_DIRECT_OK ? LUME_POOL_OK : LUME_POOL_ERR_INVALID_TOKEN;
}

static inline LumeBoxFrameSource lume_direct_box_source_make(LumeDirectBoxBinding* binding) {
    LumeBoxFrameSource src;
    src.pool = (LumeFramePool*)(void*)binding;
    src.consume_latest = lume_direct_box_source_consume;
    src.release_frame = lume_direct_box_source_release;
    return src;
}

#ifdef __cplusplus
}
#endif

#endif /* LUME_ANDROID_GLUE_H */
