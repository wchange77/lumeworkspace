/* SPDX-License-Identifier: GPL-3.0-only */
/* Internal capture session, buffer pool, backend vtable, and encoded egress. */

#ifndef LUME_CAPTURE_BACKEND_INTERNAL_H
#define LUME_CAPTURE_BACKEND_INTERNAL_H

#include "capture_internal.h"
#include "lume_capture_backend.h"
#include "lume_local_media_transport.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum LumeCaptureBufState {
    LUME_CAP_BUF_UNUSED    = 0,
    LUME_CAP_BUF_QUEUED    = 1,
    LUME_CAP_BUF_IN_FLIGHT = 2,
    LUME_CAP_BUF_FREE      = 3
} LumeCaptureBufState;

#define LUME_CAPTURE_MAX_DIM 8192u

typedef struct LumeCaptureBuffer {
    uint32_t index;
    LumeCaptureBufState state;
    uint64_t in_flight_seq;
    uint32_t generation;
    int dmabuf_fd;
    void* mmap_ptr;
    size_t mmap_len;
    uint32_t src_stride;
    /* Optional secondary staging fd/map for YUYV -> NV12 conversion on UVC */
    int conv_fd;
    void* conv_ptr;
    size_t conv_len;
    uint32_t stride[2];
    uint32_t offset[2];
} LumeCaptureBuffer;

typedef struct LumeCaptureBackendOps {
    int (*start)(LumeCaptureSession* s);
    int (*poll_once)(LumeCaptureSession* s, int timeout_ms);
    int (*requeue_buffer)(LumeCaptureSession* s, uint32_t index);
    void (*stop_capture)(LumeCaptureSession* s);
    void (*close_handles)(LumeCaptureSession* s);
} LumeCaptureBackendOps;

struct LumeCaptureSession {
    pthread_mutex_t mu;
    LumeCaptureSessionConfig cfg;
    char device_path_buf[LUME_CAPTURE_DEV_PATH_MAX];
    char local_unix_buf[256];
    char lau1_host_buf[128];

    LumeFramePool* pool; /* borrowed */
    LumeTileFence fence; /* D2 dual-condition fence from rtc/src/tile_fence.c */

    const LumeCaptureBackendOps* ops;

    /* Backend state */
    int video_fd;
    bool is_mplane;
    uint32_t num_planes;
    uint32_t width;
    uint32_t height;
    LumeCapturePixFmt active_pixfmt;
    LumePixelFormat frame_fmt;
    LumeHandleKind handle_kind;
    uint32_t buffer_count;
    uint32_t generation;
    uint64_t next_seq;
    uint32_t open_handles;
    uint32_t buffers_in_flight;
    uint32_t reclaimed_handles_closed;
    bool started;
    bool running;
    bool renegotiating;
    bool pending_source_change;
    bool signal_present;
    bool bus_evicted;
    bool handles_closed;
    bool reclaim_in_progress;
    bool reclaim_done;
    uint32_t active_ops;

    LumeCaptureBuffer bufs[LUME_CAPTURE_MAX_BUFFERS];

    /* Optional encoded H.264 video egress */
    LumeCaptureEgressMode active_egress;
    LumeLocalMediaSender* local_tx;
    int lau1_tcp_fd;
    uint32_t lau1_stream_id;
    uint64_t encoded_seq;

    /* Telemetry */
    uint64_t frames_captured;
    uint64_t frames_submitted;
    uint64_t frames_dropped_backpressure;
    uint64_t frames_released;
    uint64_t encoded_aus_sent;
    uint64_t source_changes;
    uint64_t hotplug_losses;
};

/* Common helpers implemented in capture_backend_common.c */
void lume_capture_frame_release_cb(void* ctx, uint64_t frame_seq);
int lume_capture_open_egress_locked(LumeCaptureSession* s);
void lume_capture_close_egress_locked(LumeCaptureSession* s);
int lume_capture_egress_send_au_locked(LumeCaptureSession* s,
                                       const uint8_t* au,
                                       size_t len,
                                       uint64_t capture_ts_us,
                                       uint64_t media_pts_us,
                                       bool is_key);

/* Backend operation tables */
const LumeCaptureBackendOps* lume_capture_virtual_ops(void);
const LumeCaptureBackendOps* lume_capture_v4l2_ops(void);

#endif /* LUME_CAPTURE_BACKEND_INTERNAL_H */
