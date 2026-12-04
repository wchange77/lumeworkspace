/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Deterministic Virtual/Mock capture backend (always built on Linux & macOS).
 * Produces synthetic NV12/RGBA8 frames backed by real anonymous OS fds
 * (memfd on Linux, unlinked shm_open on macOS), simulates HDMI-RX
 * V4L2_EVENT_SOURCE_CHANGE hotplug/resolution renegotiation, and tracks
 * bounded in-flight buffer releases for CI & ASan/UBSan verification.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "capture_backend_internal.h"

#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* Keep virtual shared-memory buffers compact (4 KiB) so CI/ASan tests exercise real
 * fd/mmap ownership, stamping, and reclamation with zero large RAM/tmp footprint. */
#define LUME_VIRTUAL_BUF_BYTES 4096u

static void virtual_compute_layout(LumePixelFormat fmt,
                                   uint32_t w,
                                   uint32_t h,
                                   uint32_t stride[2],
                                   uint32_t offset[2]) {
    if (fmt == LUME_FMT_RGBA8 || fmt == LUME_FMT_BGRA8) {
        stride[0] = w * 4u;
        stride[1] = 0u;
        offset[0] = 0u;
        offset[1] = 0u;
    } else {
        /* NV12 planar Y + interleaved UV */
        stride[0] = w;
        stride[1] = w;
        offset[0] = 0u;
        offset[1] = w * h;
    }
}

static void virtual_close_all_buffers_locked(LumeCaptureSession* s) {
    for (uint32_t i = 0u; i < s->buffer_count; ++i) {
        LumeCaptureBuffer* b = &s->bufs[i];
        if (b->mmap_ptr && b->mmap_len > 0u) {
            (void)munmap(b->mmap_ptr, b->mmap_len);
            b->mmap_ptr = NULL;
            b->mmap_len = 0u;
        }
        if (b->dmabuf_fd >= 0) {
            close(b->dmabuf_fd);
            b->dmabuf_fd = -1;
            if (s->open_handles > 0u) {
                s->open_handles--;
            }
            s->reclaimed_handles_closed++;
        }
        b->state = LUME_CAP_BUF_UNUSED;
        b->in_flight_seq = 0u;
    }
}

static int virtual_alloc_buffers_locked(LumeCaptureSession* s) {
    uint32_t stride[2] = {0u, 0u};
    uint32_t offset[2] = {0u, 0u};
    virtual_compute_layout(s->frame_fmt, s->width, s->height, stride, offset);

    for (uint32_t i = 0u; i < s->buffer_count; ++i) {
        int fd = -1;
        void* map = NULL;
        int rc = lume_capture_create_anon_shm(LUME_VIRTUAL_BUF_BYTES, &fd, &map);
        if (rc != 0) {
            virtual_close_all_buffers_locked(s);
            return rc;
        }
        LumeCaptureBuffer* b = &s->bufs[i];
        b->index = i;
        b->dmabuf_fd = fd;
        b->mmap_ptr = map;
        b->mmap_len = LUME_VIRTUAL_BUF_BYTES;
        b->stride[0] = stride[0];
        b->stride[1] = stride[1];
        b->offset[0] = offset[0];
        b->offset[1] = offset[1];
        b->generation = s->generation;
        b->state = LUME_CAP_BUF_FREE;
        b->in_flight_seq = 0u;
        s->open_handles++;
    }
    return 0;
}

static int virtual_start(LumeCaptureSession* s) {
    s->signal_present = true;
    if (s->active_pixfmt == LUME_CAPTURE_PIXFMT_H264) {
        /* Encoded-only virtual mode does not need raw frame handles unless pool provided. */
        if (!s->pool) {
            return 0;
        }
    }
    return virtual_alloc_buffers_locked(s);
}

static int virtual_poll_once(LumeCaptureSession* s, int timeout_ms) {
    (void)s;
    (void)timeout_ms;
    return 0;
}

static int virtual_requeue(LumeCaptureSession* s, uint32_t index) {
    if (!s || index >= s->buffer_count) {
        return -EINVAL;
    }
    /* Return -1 so common release_cb places slot in FREE state for virtual producer. */
    return -1;
}

static void virtual_stop(LumeCaptureSession* s) {
    (void)s;
}

static void virtual_close_handles(LumeCaptureSession* s) {
    virtual_close_all_buffers_locked(s);
}

static const LumeCaptureBackendOps k_virtual_ops = {
    .start = virtual_start,
    .poll_once = virtual_poll_once,
    .requeue_buffer = virtual_requeue,
    .stop_capture = virtual_stop,
    .close_handles = virtual_close_handles,
};

const LumeCaptureBackendOps* lume_capture_virtual_ops(void) {
    return &k_virtual_ops;
}

int lume_capture_virtual_produce_frame(LumeCaptureSession* session, uint64_t media_pts_us) {
    if (!session || session->cfg.backend != LUME_CAPTURE_BACKEND_VIRTUAL) {
        return -EINVAL;
    }
    if (!session->pool) {
        return -EINVAL;
    }

    LumeFrameDescriptor desc;
    memset(&desc, 0, sizeof(desc));
    uint32_t chosen_idx = LUME_CAPTURE_MAX_BUFFERS;

    pthread_mutex_lock(&session->mu);
    if (!session->running || session->bus_evicted || session->handles_closed || !session->signal_present) {
        pthread_mutex_unlock(&session->mu);
        return -EPIPE;
    }
    if (session->renegotiating) {
        pthread_mutex_unlock(&session->mu);
        return -EBUSY;
    }

    for (uint32_t i = 0u; i < session->buffer_count; ++i) {
        if (session->bufs[i].state == LUME_CAP_BUF_FREE && session->bufs[i].dmabuf_fd >= 0) {
            chosen_idx = i;
            break;
        }
    }
    if (chosen_idx >= session->buffer_count) {
        session->frames_dropped_backpressure++;
        pthread_mutex_unlock(&session->mu);
        return -EAGAIN;
    }

    uint64_t seq = ++session->next_seq;
    uint64_t now = lume_capture_now_us();
    LumeCaptureBuffer* b = &session->bufs[chosen_idx];
    b->state = LUME_CAP_BUF_IN_FLIGHT;
    b->in_flight_seq = seq;
    session->buffers_in_flight++;
    session->frames_captured++;

    if (b->mmap_ptr && b->mmap_len >= sizeof(LumeCaptureVirtualFrameHeader)) {
        LumeCaptureVirtualFrameHeader hdr;
        hdr.magic = LUME_CAPTURE_VIRTUAL_FRAME_MAGIC;
        hdr.tile_id = session->cfg.tile_id;
        hdr.frame_seq = seq;
        hdr.capture_ts_us = now;
        hdr.media_pts_us = media_pts_us;
        hdr.width = session->width;
        hdr.height = session->height;
        hdr.generation = session->generation;
        hdr.format = (uint32_t)session->frame_fmt;
        memcpy(b->mmap_ptr, &hdr, sizeof(hdr));
    }

    desc.tile_id = session->cfg.tile_id;
    desc.frame_seq = seq;
    desc.capture_ts_us = now;
    desc.decode_done_ts_us = now;
    desc.width = session->width;
    desc.height = session->height;
    desc.stride[0] = b->stride[0];
    desc.stride[1] = b->stride[1];
    desc.offset[0] = b->offset[0];
    desc.offset[1] = b->offset[1];
    desc.modifier = 0u;
    desc.format = session->frame_fmt;
    desc.handle_kind = session->handle_kind;
    desc.native_handle = (int64_t)b->dmabuf_fd;
    desc.release_cb = lume_capture_frame_release_cb;
    desc.release_ctx = session;
    desc.media_pts_us = media_pts_us;

    LumeFramePool* pool = session->pool;
    pthread_mutex_unlock(&session->mu);

    /* Submit strictly outside session->mu so pool supersede release_cb never deadlocks. */
    LumePoolStatus st = lume_frame_pool_submit_direct(pool, &desc);
    if (st != LUME_POOL_OK) {
        pthread_mutex_lock(&session->mu);
        if (b->state == LUME_CAP_BUF_IN_FLIGHT && b->in_flight_seq == seq) {
            b->state = LUME_CAP_BUF_FREE;
            b->in_flight_seq = 0u;
            if (session->buffers_in_flight > 0u) {
                session->buffers_in_flight--;
            }
        }
        session->frames_dropped_backpressure++;
        if ((session->bus_evicted || !session->running) && session->buffers_in_flight == 0u) {
            (void)lume_tile_fence_mark_render_released(&session->fence);
        }
        pthread_mutex_unlock(&session->mu);
        return (st == LUME_POOL_ERR_PAUSED) ? -EPIPE : -EAGAIN;
    }

    pthread_mutex_lock(&session->mu);
    session->frames_submitted++;
    pthread_mutex_unlock(&session->mu);
    return 0;
}

int lume_capture_virtual_trigger_source_change(LumeCaptureSession* session,
                                               uint32_t new_width,
                                               uint32_t new_height,
                                               bool signal_present) {
    if (!session || session->cfg.backend != LUME_CAPTURE_BACKEND_VIRTUAL) {
        return -EINVAL;
    }
    if (signal_present) {
        if (new_width == 0u || new_height == 0u ||
            new_width > LUME_CAPTURE_MAX_DIM || new_height > LUME_CAPTURE_MAX_DIM) {
            return -EINVAL;
        }
        if ((session->active_pixfmt == LUME_CAPTURE_PIXFMT_NV12 ||
             session->active_pixfmt == LUME_CAPTURE_PIXFMT_YUYV) &&
            ((new_width & 1u) != 0u || (new_height & 1u) != 0u)) {
            return -EINVAL;
        }
    }

    pthread_mutex_lock(&session->mu);
    if (!session->started || session->bus_evicted || session->handles_closed) {
        pthread_mutex_unlock(&session->mu);
        return -EPIPE;
    }
    session->renegotiating = true;
    LumeFramePool* pool = session->pool;
    pthread_mutex_unlock(&session->mu);

    /* Drain any unconsumed PENDING frame outside session->mu before inspecting in-flight count. */
    if (pool) {
        (void)lume_frame_pool_drain(pool, NULL);
    }

    LumeCaptureSourceChangeFn cb = NULL;
    void* cb_ctx = NULL;
    LumeCaptureSourceChangeEvent ev;
    memset(&ev, 0, sizeof(ev));

    pthread_mutex_lock(&session->mu);
    if (session->bus_evicted || session->handles_closed || !session->started) {
        session->renegotiating = false;
        pthread_mutex_unlock(&session->mu);
        return -EPIPE;
    }
    if (session->buffers_in_flight != 0u) {
        /* Refuse to close/reallocate native handles while renderer holds old-generation frames! */
        session->renegotiating = false;
        pthread_mutex_unlock(&session->mu);
        return -EBUSY;
    }

    virtual_close_all_buffers_locked(session);
    session->generation++;
    session->source_changes++;
    session->signal_present = signal_present;

    int rc = 0;
    if (signal_present) {
        session->width = new_width;
        session->height = new_height;
        if (session->pool) {
            rc = virtual_alloc_buffers_locked(session);
        }
    } else {
        session->hotplug_losses++;
    }

    session->renegotiating = false;
    cb = session->cfg.on_source_change;
    cb_ctx = session->cfg.on_source_change_ctx;
    ev.tile_id = session->cfg.tile_id;
    ev.width = signal_present ? session->width : 0u;
    ev.height = signal_present ? session->height : 0u;
    ev.fps_num = signal_present ? 60u : 0u;
    ev.fps_den = 1u;
    ev.generation = session->generation;
    ev.signal_present = signal_present;
    pthread_mutex_unlock(&session->mu);

    if (rc == 0 && cb) {
        cb(cb_ctx, &ev);
    }
    return rc;
}

int lume_capture_virtual_produce_h264_au(LumeCaptureSession* session,
                                         const uint8_t* au,
                                         size_t len,
                                         uint64_t capture_ts_us,
                                         uint64_t media_pts_us,
                                         bool is_key) {
    if (!session || session->cfg.backend != LUME_CAPTURE_BACKEND_VIRTUAL) {
        return -EINVAL;
    }
    pthread_mutex_lock(&session->mu);
    if (!session->running || session->bus_evicted || session->handles_closed) {
        pthread_mutex_unlock(&session->mu);
        return -EPIPE;
    }
    int rc = lume_capture_egress_send_au_locked(session, au, len, capture_ts_us, media_pts_us, is_key);
    pthread_mutex_unlock(&session->mu);
    return rc;
}
