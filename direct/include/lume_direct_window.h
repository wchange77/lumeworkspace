/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Cross-platform single-window enumeration, filtering, selection, DPI-aware
 * coordinate mapping, and lifecycle state machine (Windows WGC, macOS
 * ScreenCaptureKit, Linux xdg-desktop-portal + PipeWire).
 */

#ifndef LUME_DIRECT_WINDOW_H
#define LUME_DIRECT_WINDOW_H

#include "lume_direct_capture.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_WINDOW_MAX_TITLE   256u
#define LUME_WINDOW_MAX_APP     128u
#define LUME_WINDOW_CATALOG_MAX 256u

typedef enum LumeWindowPlatform {
    LUME_WIN_PLAT_UNKNOWN = 0,
    LUME_WIN_PLAT_WINDOWS = 1,
    LUME_WIN_PLAT_MACOS   = 2,
    LUME_WIN_PLAT_LINUX   = 3
} LumeWindowPlatform;

typedef enum LumeWindowLifecycleState {
    LUME_WIN_STATE_ACTIVE    = 1,
    LUME_WIN_STATE_RESIZED   = 2,
    LUME_WIN_STATE_MINIMIZED = 3,
    LUME_WIN_STATE_CLOSED    = 4
} LumeWindowLifecycleState;

typedef struct LumeWindowDescriptor {
    uint64_t window_id;
    uint32_t pid;
    char title[LUME_WINDOW_MAX_TITLE];
    char app_name[LUME_WINDOW_MAX_APP];
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t dpi;
    bool visible;
    bool minimized;
    bool cloaked;
    LumeWindowPlatform platform;
} LumeWindowDescriptor;

typedef struct LumeDirectWindowTracker {
    LumeDirectSession* session;
    uint32_t tile_id;
    uint64_t window_id;
    LumeWindowPlatform platform;
    LumeWindowLifecycleState state;
    uint32_t width;
    uint32_t height;
    uint32_t dpi;
    char label[LUME_DIRECT_MAX_LABEL + 1u];
    bool attached;
    uint64_t resize_count;
    uint64_t minimize_count;
} LumeDirectWindowTracker;

/* Returns canonical lowercase platform string ("windows", "macos", "linux", "unknown"). */
const char* lume_window_platform_name(LumeWindowPlatform platform);

/*
 * Returns true if the window is eligible for single-window capture:
 * non-zero window_id, visible, not minimized, not cloaked, non-zero width & height,
 * and non-empty/non-whitespace title.
 */
bool lume_window_is_capturable(const LumeWindowDescriptor* desc);

/*
 * Copies capturable windows from `in[0..in_count)` into `out[0..out_cap)`.
 * Returns the number of windows written.
 */
size_t lume_window_filter_catalog(const LumeWindowDescriptor* in,
                                  size_t in_count,
                                  LumeWindowDescriptor* out,
                                  size_t out_cap);

/* Selects a capturable window matching exact window_id. */
LumeDirectStatus lume_window_select_by_id(const LumeWindowDescriptor* list,
                                          size_t count,
                                          uint64_t window_id,
                                          LumeWindowDescriptor* out);

/*
 * Selects a capturable window matching `title_query` (case-insensitive exact match
 * preferred; otherwise first case-insensitive substring match).
 */
LumeDirectStatus lume_window_select_by_title(const LumeWindowDescriptor* list,
                                             size_t count,
                                             const char* title_query,
                                             LumeWindowDescriptor* out);

/*
 * Selects a capturable window matching `app_query` on `app_name`
 * (case-insensitive exact match preferred; otherwise first case-insensitive substring).
 */
LumeDirectStatus lume_window_select_by_app(const LumeWindowDescriptor* list,
                                           size_t count,
                                           const char* app_query,
                                           LumeWindowDescriptor* out);

/*
 * Maps normalized tile coordinates (nx, ny) in [0.0, 1.0] into screen pixel
 * coordinates anchored to the window's bounds (DPI-aware physical pixels).
 * Rejects NaN/Inf or invalid zero-sized window bounds.
 */
LumeDirectStatus lume_window_map_normalized_input(const LumeWindowDescriptor* desc,
                                                  float nx,
                                                  float ny,
                                                  int32_t* out_x,
                                                  int32_t* out_y);

/*
 * Formats capturable windows in `list[0..count)` as a compact JSON array suitable
 * for `--list-windows` CLI output.
 */
LumeDirectStatus lume_window_format_catalog_json(const LumeWindowDescriptor* list,
                                                 size_t count,
                                                 char* out_buf,
                                                 size_t out_cap,
                                                 size_t* out_len);

/*
 * Attaches a capturable single window to `session` (`single_window = true`)
 * and initializes `tracker` in LUME_WIN_STATE_ACTIVE.
 */
LumeDirectStatus lume_direct_window_attach(LumeDirectWindowTracker* tracker,
                                           LumeDirectSession* session,
                                           uint32_t tile_id,
                                           const LumeWindowDescriptor* win,
                                           LumePixelFormat format,
                                           LumeHandleKind handle_kind,
                                           uint32_t pool_capacity,
                                           LumeDirectSurfaceHooks hooks);

/*
 * Handles single-window resize: invokes lume_direct_tile_reconfigure() (draining
 * stale-resolution frames), updates tracker state to LUME_WIN_STATE_RESIZED, and
 * optionally emits the updated Contract 3 tile.upsert NDJSON line.
 */
LumeDirectStatus lume_direct_window_on_resize(LumeDirectWindowTracker* tracker,
                                              uint32_t new_width,
                                              uint32_t new_height,
                                              uint32_t new_dpi,
                                              char* out_upsert_buf,
                                              size_t out_cap,
                                              size_t* out_len);

/*
 * Handles single-window minimize / restore: pauses the tile (LUME_DIRECT_VIS_HIDDEN)
 * while minimized, and restores LUME_DIRECT_VIS_FOCUS + LUME_WIN_STATE_ACTIVE on restore.
 */
LumeDirectStatus lume_direct_window_on_minimized(LumeDirectWindowTracker* tracker,
                                                 bool minimized);

/*
 * Handles single-window close: emits Contract 3 tile.upsert with
 * `"single_window":true,"online":false` (when `out_upsert_buf != NULL`), detaches
 * the tile from `session`, and transitions to LUME_WIN_STATE_CLOSED.
 */
LumeDirectStatus lume_direct_window_on_close(LumeDirectWindowTracker* tracker,
                                             char* out_upsert_buf,
                                             size_t out_cap,
                                             size_t* out_len);

#ifdef __cplusplus
}
#endif

#endif /* LUME_DIRECT_WINDOW_H */
