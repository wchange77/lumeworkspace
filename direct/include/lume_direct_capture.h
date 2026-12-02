/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Direct-Plug local zero-copy display/window capture bridge -> Contract 1 FrameIngress.
 *
 * Bridges local GPU textures (macOS IOSurface, Windows DXGI shared handles, or
 * portable test handles) directly into bounded per-tile LumeFramePool instances
 * (<= 3 in-flight frames) without network encode/decode.
 */

#ifndef LUME_DIRECT_CAPTURE_H
#define LUME_DIRECT_CAPTURE_H

#include "lume_frame_ingress.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_DIRECT_MAX_TILES 6u
#define LUME_DIRECT_MAX_LABEL 128u

typedef enum LumeDirectVisibility {
    LUME_DIRECT_VIS_FOCUS = 1,
    LUME_DIRECT_VIS_PERIPHERAL = 2,
    LUME_DIRECT_VIS_HIDDEN = 3
} LumeDirectVisibility;

typedef enum LumeDirectStatus {
    LUME_DIRECT_OK = 0,
    LUME_DIRECT_EMPTY = 1,
    LUME_DIRECT_ERR_INVALID_ARG = -1,
    LUME_DIRECT_ERR_OOM = -2,
    LUME_DIRECT_ERR_MAX_TILES = -3,
    LUME_DIRECT_ERR_NOT_FOUND = -4,
    LUME_DIRECT_ERR_ALREADY_EXISTS = -5,
    LUME_DIRECT_ERR_PAUSED = -6,
    LUME_DIRECT_ERR_FULL = -7,
    LUME_DIRECT_ERR_BUFFER_SMALL = -8
} LumeDirectStatus;

/*
 * Native GPU handle ownership callbacks.
 * - retain_handle: called before submitting a frame to LumeFramePool (optional;
 *   if NULL, caller transfers an already-retained handle).
 * - release_handle: called strictly once per accepted frame inside release_cb
 *   (outside pool locks), and on immediate rejection if retain_handle ran.
 */
typedef struct LumeDirectSurfaceHooks {
    void* ctx;
    bool (*retain_handle)(void* ctx, int64_t native_handle);
    void (*release_handle)(void* ctx, int64_t native_handle);
} LumeDirectSurfaceHooks;

typedef struct LumeDirectTileConfig {
    uint32_t tile_id;
    uint32_t width;
    uint32_t height;
    LumePixelFormat format;
    LumeHandleKind handle_kind;
    uint32_t pool_capacity; /* 1..=LUME_FRAME_POOL_MAX_IN_FLIGHT (3) */
    const char* label;
    bool single_window;
    LumeDirectSurfaceHooks hooks;
} LumeDirectTileConfig;

typedef struct LumeDirectFrameInput {
    int64_t native_handle;
    uint64_t capture_ts_us;
    uint32_t width;
    uint32_t height;
    uint32_t stride[2];
    uint32_t offset[2];
    uint64_t modifier;
} LumeDirectFrameInput;

typedef struct LumeDirectSession LumeDirectSession;

/*
 * Lifecycle contract: callers must stop active submit/consume threads for a
 * tile before calling lume_direct_tile_detach(), and stop all tile threads
 * before lume_direct_session_destroy().
 */
LumeDirectStatus lume_direct_session_create(LumeDirectSession** out_session);
void lume_direct_session_destroy(LumeDirectSession* session);

LumeDirectStatus lume_direct_tile_attach(LumeDirectSession* session,
                                         const LumeDirectTileConfig* cfg);

LumeDirectStatus lume_direct_tile_detach(LumeDirectSession* session,
                                         uint32_t tile_id);

/*
 * Updates dimensions/label (e.g., virtual display resize or window resize) and
 * drains any pending stale-resolution frame cleanly.
 */
LumeDirectStatus lume_direct_tile_reconfigure(LumeDirectSession* session,
                                              uint32_t tile_id,
                                              uint32_t width,
                                              uint32_t height,
                                              bool single_window);

LumeDirectStatus lume_direct_tile_set_visibility(LumeDirectSession* session,
                                                 uint32_t tile_id,
                                                 LumeDirectVisibility visibility);

LumeDirectStatus lume_direct_submit_frame(LumeDirectSession* session,
                                          uint32_t tile_id,
                                          const LumeDirectFrameInput* input,
                                          uint64_t* out_frame_seq);

LumeDirectStatus lume_direct_consume_latest(LumeDirectSession* session,
                                            uint32_t tile_id,
                                            LumeFrameDescriptor* out_desc,
                                            LumeFrameToken* out_token);

LumeDirectStatus lume_direct_release_frame(LumeDirectSession* session,
                                           uint32_t tile_id,
                                           LumeFrameToken consume_token);

LumeDirectStatus lume_direct_tile_get_stats(LumeDirectSession* session,
                                            uint32_t tile_id,
                                            LumeFramePoolStats* out_stats);

/*
 * Formats a Contract 3 tile.upsert NDJSON line (without trailing newline) for
 * this local tile (`"kind":"local"`). Returns LUME_DIRECT_ERR_BUFFER_SMALL if
 * out_cap is insufficient.
 */
LumeDirectStatus lume_direct_format_tile_upsert_ndjson(LumeDirectSession* session,
                                                       uint32_t tile_id,
                                                       bool online,
                                                       char* out_buf,
                                                       size_t out_cap,
                                                       size_t* out_len);

#ifdef __APPLE__
/*
 * Returns Apple CoreFoundation/IOSurface hooks (CFRetain / CFRelease) for
 * zero-copy LUME_HANDLE_IOSURFACE capture tiles.
 */
LumeDirectSurfaceHooks lume_direct_iosurface_hooks(void);

/*
 * Extracts width/height/bytesPerRow from a real IOSurfaceRef and submits it
 * zero-copy into the tile's bounded LumeFramePool.
 */
LumeDirectStatus lume_direct_iosurface_submit(LumeDirectSession* session,
                                              uint32_t tile_id,
                                              void* iosurface_ref,
                                              uint64_t capture_ts_us,
                                              uint64_t* out_frame_seq);
#endif

#ifdef __cplusplus
}
#endif

#endif /* LUME_DIRECT_CAPTURE_H */
