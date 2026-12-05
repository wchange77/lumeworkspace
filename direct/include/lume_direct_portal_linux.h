/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Linux xdg-desktop-portal (org.freedesktop.portal.ScreenCast) + PipeWire
 * single-window zero-copy DMA-BUF capture state machine -> Contract 1 FrameIngress.
 *
 * Uses runtime dynamic probing (`dlopen("libpipewire-0.3.so.0")` + D-Bus session
 * env check) with zero compile-time PipeWire/D-Bus library dependency, and exposes
 * injectable `LumePortalOps` for deterministic cross-platform unit tests.
 */

#ifndef LUME_DIRECT_PORTAL_LINUX_H
#define LUME_DIRECT_PORTAL_LINUX_H

#include "lume_direct_capture.h"
#include "lume_direct_window.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_PORTAL_BUS_NAME            "org.freedesktop.portal.Desktop"
#define LUME_PORTAL_OBJECT_PATH         "/org/freedesktop/portal/desktop"
#define LUME_PORTAL_SCREENCAST_IFACE    "org.freedesktop.portal.ScreenCast"

#define LUME_PORTAL_SOURCE_TYPE_MONITOR 1u
#define LUME_PORTAL_SOURCE_TYPE_WINDOW  2u

#define LUME_PORTAL_CURSOR_MODE_HIDDEN   1u
#define LUME_PORTAL_CURSOR_MODE_EMBEDDED 2u
#define LUME_PORTAL_CURSOR_MODE_METADATA 4u

#define LUME_PORTAL_MAX_HANDLE 256u

typedef enum LumePortalState {
    LUME_PORTAL_STATE_IDLE = 0,
    LUME_PORTAL_STATE_SESSION_CREATED = 1,
    LUME_PORTAL_STATE_SOURCES_SELECTED = 2,
    LUME_PORTAL_STATE_STARTED = 3,
    LUME_PORTAL_STATE_STREAMING = 4,
    LUME_PORTAL_STATE_CLOSED = 5,
    LUME_PORTAL_STATE_ERROR = 6
} LumePortalState;

typedef struct LumePortalRuntimeProbe {
    bool pipewire_lib_available;
    bool dbus_session_available;
    bool wayland_display_available;
    char pipewire_soname[64];
} LumePortalRuntimeProbe;

typedef struct LumePortalStreamInfo {
    uint32_t node_id;
    uint32_t width;
    uint32_t height;
    LumePixelFormat format;
    uint64_t modifier;
    bool is_window;
    char label[LUME_DIRECT_MAX_LABEL + 1u];
} LumePortalStreamInfo;

/*
 * Injectable transport hooks for org.freedesktop.portal.ScreenCast & PipeWire.
 * All callbacks return 0 on success or negative errno/status on failure.
 */
typedef struct LumePortalOps {
    void* ctx;
    int (*create_session)(void* ctx, char* out_session_handle, size_t handle_cap);
    int (*select_sources)(void* ctx,
                          const char* session_handle,
                          uint32_t source_types,
                          uint32_t cursor_mode,
                          bool multiple);
    int (*start)(void* ctx,
                 const char* session_handle,
                 const char* parent_window,
                 LumePortalStreamInfo* out_stream);
    int (*open_pipewire_remote)(void* ctx, const char* session_handle, int* out_pw_fd);
    int (*connect_pipewire_stream)(void* ctx, int pw_fd, const LumePortalStreamInfo* stream);
    void (*close_session)(void* ctx, const char* session_handle, int pw_fd);
    LumeDirectSurfaceHooks dmabuf_hooks;
} LumePortalOps;

typedef struct LumePortalSession LumePortalSession;

typedef struct LumePortalStats {
    LumePortalState state;
    uint32_t tile_id;
    uint32_t node_id;
    uint32_t width;
    uint32_t height;
    int pw_fd;
    uint64_t frames_submitted;
    uint64_t resize_count;
} LumePortalStats;

/* Dynamically probes libpipewire-0.3.so.0 (via dlopen on Linux) and session D-Bus/Wayland env. */
void lume_portal_probe_runtime(LumePortalRuntimeProbe* out_probe);

/*
 * Default POSIX DMA-BUF fd ownership hooks (no-op retain for caller-transferred
 * dup'd fd, `close(fd)` on release). Useful when handing owned DMA-BUF fds to LumeFramePool.
 */
LumeDirectSurfaceHooks lume_direct_dmabuf_close_hooks(void);

LumeDirectStatus lume_portal_session_create(LumeDirectSession* direct_session,
                                            uint32_t tile_id,
                                            const LumePortalOps* ops,
                                            LumePortalSession** out_portal);

void lume_portal_session_destroy(LumePortalSession* portal);

/*
 * Executes the org.freedesktop.portal.ScreenCast negotiation sequence for a
 * single window (`types = LUME_PORTAL_SOURCE_TYPE_WINDOW`, `multiple = false`):
 *   CreateSession -> SelectSources -> Start -> OpenPipeWireRemote -> connect PipeWire
 * and attaches the tile to `LumeDirectSession` with `LUME_HANDLE_DMABUF_FD` and
 * `single_window = true`. Fails closed and cleans up on any step failure.
 */
LumeDirectStatus lume_portal_session_start_window(LumePortalSession* portal,
                                                  const char* parent_window,
                                                  uint32_t cursor_mode);

/*
 * Submits a zero-copy PipeWire DMA-BUF frame (`LUME_HANDLE_DMABUF_FD`) into
 * `LumeDirectSession`. Automatically reconfigures the tile (draining stale
 * pending frames) if width/height changed.
 */
LumeDirectStatus lume_portal_session_submit_dmabuf(LumePortalSession* portal,
                                                   int dmabuf_fd,
                                                   uint32_t width,
                                                   uint32_t height,
                                                   uint32_t stride0,
                                                   uint32_t offset0,
                                                   uint64_t modifier,
                                                   uint64_t capture_ts_us,
                                                   uint64_t* out_frame_seq);

/*
 * Handles explicit PipeWire stream format/size renegotiation; updates tile
 * dimensions via lume_direct_tile_reconfigure() and optionally writes Contract 3
 * `tile.upsert` (`"single_window":true,"online":true`).
 */
LumeDirectStatus lume_portal_session_on_resize(LumePortalSession* portal,
                                               uint32_t new_width,
                                               uint32_t new_height,
                                               char* out_upsert_buf,
                                               size_t out_cap,
                                               size_t* out_len);

/*
 * Handles window closure or PipeWire stream disconnect: writes Contract 3
 * `tile.upsert` (`"single_window":true,"online":false`) when `out_upsert_buf != NULL`,
 * detaches the tile (retiring all DMA-BUF handles 1:1), and closes the portal session.
 */
LumeDirectStatus lume_portal_session_on_stream_closed(LumePortalSession* portal,
                                                      char* out_upsert_buf,
                                                      size_t out_cap,
                                                      size_t* out_len);

LumeDirectStatus lume_portal_session_get_stats(const LumePortalSession* portal,
                                               LumePortalStats* out_stats);

#ifdef __cplusplus
}
#endif

#endif /* LUME_DIRECT_PORTAL_LINUX_H */
