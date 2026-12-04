/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Capture backend abstraction (Linux V4L2 UVC, RK3588 native HDMI-RX MPLANE,
 * and deterministic Virtual/Mock backend), Contract 1 FrameIngress v0.3
 * zero-copy DMA-BUF egress, D2 dual-condition reclamation fence
 * (BUS_EVICTED && RENDER_FRAMES_RELEASED), and optional encoded H.264 egress
 * (D2 SOCK_SEQPACKET+memfd with LAU1 TCP fallback).
 */

#ifndef LUME_CAPTURE_BACKEND_H
#define LUME_CAPTURE_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lume_frame_ingress.h"
#include "lume_tile_fence.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_CAPTURE_MAX_BUFFERS          4u
#define LUME_CAPTURE_MAX_DEVICES          32u
#define LUME_CAPTURE_DEV_PATH_MAX         128u
#define LUME_CAPTURE_DEV_NAME_MAX         96u
#define LUME_CAPTURE_VIRTUAL_FRAME_MAGIC  0x4C434150u /* "LCAP" */

typedef enum LumeCaptureBackendKind {
    LUME_CAPTURE_BACKEND_VIRTUAL       = 1, /* Always available (Linux & macOS CI / ASan) */
    LUME_CAPTURE_BACKEND_V4L2_UVC      = 2, /* Linux /dev/video* single-plane V4L2 UVC */
    LUME_CAPTURE_BACKEND_RK3588_HDMIRX = 3  /* Linux RK3588 rk_hdmirx MPLANE + DV timings */
} LumeCaptureBackendKind;

typedef enum LumeCapturePixFmt {
    LUME_CAPTURE_PIXFMT_NV12  = 1,
    LUME_CAPTURE_PIXFMT_YUYV  = 2,
    LUME_CAPTURE_PIXFMT_RGBA8 = 3,
    LUME_CAPTURE_PIXFMT_H264  = 4
} LumeCapturePixFmt;

typedef enum LumeCaptureEgressMode {
    LUME_CAPTURE_EGRESS_NONE      = 0,
    LUME_CAPTURE_EGRESS_LOCAL_SHM = 1, /* D2 AF_UNIX SOCK_SEQPACKET+memfd (macOS: SOCK_STREAM+shm) */
    LUME_CAPTURE_EGRESS_LAU1_TCP  = 2  /* Fallback 44-byte LAU1 framed TCP */
} LumeCaptureEgressMode;

typedef struct LumeCaptureDeviceInfo {
    char dev_path[LUME_CAPTURE_DEV_PATH_MAX];
    char driver[32];
    char card[LUME_CAPTURE_DEV_NAME_MAX];
    char bus_info[64];
    bool is_hdmirx;
    bool supports_mplane;
    bool supports_streaming;
    bool supports_nv12;
    bool supports_yuyv;
    bool supports_h264;
} LumeCaptureDeviceInfo;

typedef struct LumeCaptureSourceChangeEvent {
    uint32_t tile_id;
    uint32_t width;
    uint32_t height;
    uint32_t fps_num;
    uint32_t fps_den;
    uint32_t generation;
    bool signal_present;
} LumeCaptureSourceChangeEvent;

typedef void (*LumeCaptureSourceChangeFn)(void* ctx, const LumeCaptureSourceChangeEvent* ev);

typedef struct LumeCaptureSessionConfig {
    uint32_t tile_id;
    LumeCaptureBackendKind backend;
    const char* device_path;         /* Required for V4L2/HDMIRX; ignored for VIRTUAL */
    uint32_t width;                  /* Requested width (default 1920) */
    uint32_t height;                 /* Requested height (default 1080) */
    uint32_t buffer_count;           /* In [LUME_FRAME_POOL_MAX_IN_FLIGHT, LUME_CAPTURE_MAX_BUFFERS] */
    LumeCapturePixFmt pixfmt;        /* NV12, YUYV, RGBA8, or H264 */
    LumeHandleKind virtual_handle_kind; /* 0 = LUME_HANDLE_DMABUF_FD (zero-copy emulation) */

    /* Optional callbacks */
    LumeCaptureSourceChangeFn on_source_change;
    void* on_source_change_ctx;
    LumeTileFenceReleaseFn on_reclaimed;
    void* on_reclaimed_ctx;

    /* Optional encoded H.264 video egress (for H.264 UVC capture dongles) */
    const char* local_media_unix_path; /* D2 SOCK_SEQPACKET + memfd socket path */
    const char* lau1_tcp_host;         /* LAU1 TCP fallback host (e.g. "127.0.0.1") */
    uint16_t lau1_tcp_port;            /* LAU1 TCP fallback port */
    uint32_t lau1_stream_id;           /* Non-zero stream_id (0 -> auto from tile_id) */
} LumeCaptureSessionConfig;

typedef struct LumeCaptureStats {
    uint32_t tile_id;
    LumeCaptureBackendKind backend;
    LumeCapturePixFmt active_pixfmt;
    LumeCaptureEgressMode active_egress;
    uint32_t width;
    uint32_t height;
    uint32_t generation;
    uint32_t open_handles;
    uint32_t buffers_in_flight;
    uint32_t reclaimed_handles_closed;
    uint64_t frames_captured;
    uint64_t frames_submitted;
    uint64_t frames_dropped_backpressure;
    uint64_t frames_released;
    uint64_t encoded_aus_sent;
    uint64_t source_changes;
    uint64_t hotplug_losses;
    bool running;
    bool signal_present;
    bool bus_evicted;
    bool handles_closed;
    uint32_t fence_mask;
} LumeCaptureStats;

/* Header stamped at offset 0 of every Virtual backend anonymous shared-memory buffer. */
typedef struct LumeCaptureVirtualFrameHeader {
    uint32_t magic;       /* LUME_CAPTURE_VIRTUAL_FRAME_MAGIC */
    uint32_t tile_id;
    uint64_t frame_seq;
    uint64_t capture_ts_us;
    uint64_t media_pts_us;
    uint32_t width;
    uint32_t height;
    uint32_t generation;
    uint32_t format;      /* LumePixelFormat */
} LumeCaptureVirtualFrameHeader;

typedef struct LumeCaptureSession LumeCaptureSession;

/* Enumerates Linux /dev/video* capture devices (UVC & RK3588 rk_hdmirx).
 * On non-Linux hosts returns 0 with *out_count = 0. */
int lume_capture_enumerate_devices(LumeCaptureDeviceInfo* out_devices,
                                   size_t max_devices,
                                   size_t* out_count);

/* Validates a capture device node path (strictly /dev/video[0-9]+). */
bool lume_capture_validate_video_dev_path(const char* path);

/* Creates a capture session bound to a Contract 1 LumeFramePool (borrowed; pool
 * must outlive session reclamation). */
int lume_capture_session_create(const LumeCaptureSessionConfig* cfg,
                                LumeFramePool* pool,
                                LumeCaptureSession** out_session);

/* Starts the capture backend (allocates/exports DMA-BUF or virtual fds, and opens
 * optional encoded egress if configured). */
int lume_capture_session_start(LumeCaptureSession* session);

/* Polls/pumps one event cycle (Linux V4L2/HDMI-RX: polls video fd for frame or
 * V4L2_EVENT_SOURCE_CHANGE; Virtual: no-op returning 0). Returns >0 if an event
 * was processed, 0 on timeout, or -errno. */
int lume_capture_session_poll_once(LumeCaptureSession* session, int timeout_ms);

/* Stops producing new frames without closing native handles (reclamation remains
 * gated strictly by the D2 dual fence). */
int lume_capture_session_stop_capture(LumeCaptureSession* session);

/* Marks LUME_TILE_FENCE_BUS_EVICTED, pauses/drains pending unconsumed pool frames,
 * and stops new production. If zero frames are currently in-flight with the renderer,
 * also marks LUME_TILE_FENCE_RENDER_FRAMES_RELEASED. */
uint32_t lume_capture_session_mark_bus_evicted(LumeCaptureSession* session);

/* Explicitly marks LUME_TILE_FENCE_RENDER_FRAMES_RELEASED once the caller confirms
 * renderer detachment. Native handle close still verifies buffers_in_flight == 0. */
uint32_t lume_capture_session_mark_render_released(LumeCaptureSession* session);

/* Attempts atomic D2 dual-fence reclamation (BUS_EVICTED && RENDER_FRAMES_RELEASED)
 * using rtc/src/tile_fence.c.
 * - Returns -EBUSY if either fence is unset OR any buffer is still in flight.
 * - Returns -EALREADY if already reclaimed (or lost concurrent thread race).
 * - Returns 0 ONLY for the unique winning thread after closing all native handles
 *   and invoking cfg->on_reclaimed. Does NOT free session memory. */
int lume_capture_session_try_reclaim(LumeCaptureSession* session);

/* Frees session memory once dual-fence reclamation has succeeded.
 * Calls lume_capture_session_try_reclaim() if not yet reclaimed; returns -EBUSY
 * and keeps session alive if either fence is still unsatisfied. NULL is a no-op. */
int lume_capture_session_destroy(LumeCaptureSession* session);

/* Snapshot of thread-safe session metrics and fence state. */
int lume_capture_session_get_stats(LumeCaptureSession* session, LumeCaptureStats* out_stats);

/* ---- Deterministic Virtual/Mock Backend Controls (always compiled) ---- */

/* Produces one synthetic frame into the Contract 1 LumeFramePool with distinct
 * monotonic frame_seq, capture_ts_us, and caller-specified media_pts_us.
 * Returns 0 on submit, -EAGAIN/-EBUSY if all buffers are in flight or pool full/paused. */
int lume_capture_virtual_produce_frame(LumeCaptureSession* session, uint64_t media_pts_us);

/* Simulates an RK3588 HDMI-RX V4L2_EVENT_SOURCE_CHANGE (resolution switch or cable
 * unplug when signal_present == false). Drains unconsumed pending pool frames;
 * returns -EBUSY if renderer still holds in-flight frames from the old generation
 * (proving zero premature fd close during hotplug!). On success, closes old-generation
 * handles, allocates new-generation handles if signal_present == true, and fires
 * cfg->on_source_change. */
int lume_capture_virtual_trigger_source_change(LumeCaptureSession* session,
                                               uint32_t new_width,
                                               uint32_t new_height,
                                               bool signal_present);

/* Simulates an H.264 UVC capture dongle pushing one Annex-B AU over the configured
 * encoded egress (D2 SOCK_SEQPACKET+memfd or LAU1 TCP fallback). */
int lume_capture_virtual_produce_h264_au(LumeCaptureSession* session,
                                         const uint8_t* au,
                                         size_t len,
                                         uint64_t capture_ts_us,
                                         uint64_t media_pts_us,
                                         bool is_key);

#ifdef __cplusplus
}
#endif

#endif /* LUME_CAPTURE_BACKEND_H */
