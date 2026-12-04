/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Common capture session controller:
 *  - Contract 1 v0.3 LumeFramePool lifecycle and release_cb routing
 *  - D2 Dual-Condition Reclamation Fence (BUS_EVICTED && RENDER_FRAMES_RELEASED)
 *    directly powered by rtc/src/tile_fence.c
 *  - Optional encoded H.264 video egress (D2 SOCK_SEQPACKET+memfd with LAU1 TCP fallback)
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
#include "lume_au_receiver.h"
#include "lume_rtc_wire.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

bool lume_capture_validate_video_dev_path(const char* path) {
    if (!path) {
        return false;
    }
    const char* prefix = "/dev/video";
    size_t plen = strlen(prefix);
    if (strncmp(path, prefix, plen) != 0) {
        return false;
    }
    const char* digits = path + plen;
    if (digits[0] == '\0') {
        return false;
    }
    size_t dlen = 0u;
    for (const char* p = digits; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        dlen++;
        if (dlen > 4u) {
            return false;
        }
    }
    return true;
}

static int connect_tcp_lau1(const char* host, uint16_t port, int* out_fd) {
    if (!host || host[0] == '\0' || port == 0u || !out_fd) {
        return -EINVAL;
    }
    *out_fd = -1;

    char port_str[16];
    (void)snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;

    struct addrinfo* res = NULL;
    int gai = getaddrinfo(host, port_str, &hints, &res);
    if (gai != 0 || !res) {
        return -EHOSTUNREACH;
    }

    int last_err = -ECONNREFUSED;
    for (struct addrinfo* ai = res; ai != NULL; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            last_err = -errno;
            continue;
        }
        int fd_flags = fcntl(fd, F_GETFD);
        if (fd_flags >= 0) {
            (void)fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
        }
#if defined(SO_NOSIGPIPE)
        int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        int nodelay = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        struct timeval tv;
        tv.tv_sec = 2;
        tv.tv_usec = 0;
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            *out_fd = fd;
            freeaddrinfo(res);
            return 0;
        }
        last_err = -errno;
        close(fd);
    }

    freeaddrinfo(res);
    return last_err;
}

int lume_capture_open_egress_locked(LumeCaptureSession* s) {
    if (!s) {
        return -EINVAL;
    }
    s->active_egress = LUME_CAPTURE_EGRESS_NONE;

    if (s->local_unix_buf[0] != '\0') {
        LumeLocalMediaSenderConfig txcfg;
        memset(&txcfg, 0, sizeof(txcfg));
        txcfg.socket_path = s->local_unix_buf;
        txcfg.tile_id = s->cfg.tile_id;
        txcfg.codec = LUME_CODEC_H264;
        txcfg.ring_slots = LUME_LOCAL_MEDIA_DEFAULT_SLOTS;
        txcfg.slot_bytes = LUME_LOCAL_MEDIA_DEFAULT_MAX_AU;
        int rc = lume_local_media_sender_connect(&txcfg, &s->local_tx);
        if (rc == 0) {
            s->active_egress = LUME_CAPTURE_EGRESS_LOCAL_SHM;
            return 0;
        }
        /* If LAU1 TCP fallback is not configured, propagate the error. */
        if (s->lau1_host_buf[0] == '\0' || s->cfg.lau1_tcp_port == 0u) {
            return rc;
        }
    }

    if (s->lau1_host_buf[0] != '\0' && s->cfg.lau1_tcp_port != 0u) {
        int rc = connect_tcp_lau1(s->lau1_host_buf, s->cfg.lau1_tcp_port, &s->lau1_tcp_fd);
        if (rc != 0) {
            return rc;
        }
        s->active_egress = LUME_CAPTURE_EGRESS_LAU1_TCP;
    }

    return 0;
}

void lume_capture_close_egress_locked(LumeCaptureSession* s) {
    if (!s) {
        return;
    }
    if (s->local_tx) {
        lume_local_media_sender_close(s->local_tx);
        s->local_tx = NULL;
    }
    if (s->lau1_tcp_fd >= 0) {
        close(s->lau1_tcp_fd);
        s->lau1_tcp_fd = -1;
    }
    s->active_egress = LUME_CAPTURE_EGRESS_NONE;
}

int lume_capture_egress_send_au_locked(LumeCaptureSession* s,
                                       const uint8_t* au,
                                       size_t len,
                                       uint64_t capture_ts_us,
                                       uint64_t media_pts_us,
                                       bool is_key) {
    if (!s || !au || len == 0u) {
        return -EINVAL;
    }
    if (s->active_egress == LUME_CAPTURE_EGRESS_NONE) {
        return -ENOTCONN;
    }

    uint64_t seq = ++s->encoded_seq;
    if (capture_ts_us == 0u) {
        capture_ts_us = lume_capture_now_us();
    }

    if (s->active_egress == LUME_CAPTURE_EGRESS_LOCAL_SHM && s->local_tx) {
        uint32_t flags = is_key ? LUME_LOCAL_MEDIA_FLAG_KEY : 0u;
        int rc = lume_local_media_sender_send_au(
            s->local_tx, seq, capture_ts_us, media_pts_us, au, len, flags);
        if (rc == 0) {
            s->encoded_aus_sent++;
        }
        return rc;
    }

    if (s->active_egress == LUME_CAPTURE_EGRESS_LAU1_TCP && s->lau1_tcp_fd >= 0) {
        LumeAuHeader h;
        memset(&h, 0, sizeof(h));
        h.type = LUME_AU_PKT_AU;
        h.codec = (uint8_t)LUME_CODEC_H264;
        h.flags = is_key ? LUME_AU_FLAG_KEY : 0u;
        h.tile_id = s->cfg.tile_id;
        h.stream_id = s->lau1_stream_id;
        h.seq = seq;
        h.capture_ts_us = capture_ts_us;
        int rc = lume_au_send(s->lau1_tcp_fd, LUME_AU_TRANSPORT_TCP, &h, au, len, 0u);
        if (rc == 0) {
            s->encoded_aus_sent++;
        }
        return rc;
    }

    return -ENOTCONN;
}

void lume_capture_frame_release_cb(void* ctx, uint64_t frame_seq) {
    LumeCaptureSession* s = (LumeCaptureSession*)ctx;
    if (!s) {
        return;
    }

    __atomic_add_fetch(&s->active_ops, 1u, __ATOMIC_RELAXED);
    pthread_mutex_lock(&s->mu);
    for (uint32_t i = 0u; i < s->buffer_count; ++i) {
        LumeCaptureBuffer* b = &s->bufs[i];
        if (b->state == LUME_CAP_BUF_IN_FLIGHT && b->in_flight_seq == frame_seq) {
            b->in_flight_seq = 0u;
            if (s->buffers_in_flight > 0u) {
                s->buffers_in_flight--;
            }
            s->frames_released++;

            bool can_requeue = s->running && !s->bus_evicted && !s->renegotiating &&
                               !s->handles_closed && b->generation == s->generation;
            if (can_requeue && s->ops && s->ops->requeue_buffer) {
                if (s->ops->requeue_buffer(s, i) == 0) {
                    b->state = LUME_CAP_BUF_QUEUED;
                } else {
                    b->state = LUME_CAP_BUF_FREE;
                }
            } else {
                b->state = LUME_CAP_BUF_FREE;
            }
            break;
        }
    }

    /* Mark RENDER_FRAMES_RELEASED strictly before unlocking s->mu so concurrent
     * reclaim/destroy can never free s before this atomic update completes. */
    if ((s->bus_evicted || !s->running) && s->buffers_in_flight == 0u) {
        (void)lume_tile_fence_mark_render_released(&s->fence);
    }
    pthread_mutex_unlock(&s->mu);
    __atomic_sub_fetch(&s->active_ops, 1u, __ATOMIC_RELEASE);
}

int lume_capture_session_create(const LumeCaptureSessionConfig* cfg,
                                LumeFramePool* pool,
                                LumeCaptureSession** out_session) {
    if (!cfg || !out_session || cfg->tile_id == 0u) {
        return -EINVAL;
    }
    *out_session = NULL;

    if (cfg->pixfmt != 0 &&
        cfg->pixfmt != LUME_CAPTURE_PIXFMT_NV12 &&
        cfg->pixfmt != LUME_CAPTURE_PIXFMT_YUYV &&
        cfg->pixfmt != LUME_CAPTURE_PIXFMT_RGBA8 &&
        cfg->pixfmt != LUME_CAPTURE_PIXFMT_H264) {
        return -EINVAL;
    }
    uint32_t eff_w = cfg->width ? cfg->width : 1920u;
    uint32_t eff_h = cfg->height ? cfg->height : 1080u;
    LumeCapturePixFmt eff_fmt = cfg->pixfmt ? cfg->pixfmt : LUME_CAPTURE_PIXFMT_NV12;
    if (eff_w > LUME_CAPTURE_MAX_DIM || eff_h > LUME_CAPTURE_MAX_DIM) {
        return -EINVAL;
    }
    if ((eff_fmt == LUME_CAPTURE_PIXFMT_NV12 || eff_fmt == LUME_CAPTURE_PIXFMT_YUYV) &&
        ((eff_w & 1u) != 0u || (eff_h & 1u) != 0u)) {
        return -EINVAL;
    }

    if (eff_fmt != LUME_CAPTURE_PIXFMT_H264 && pool == NULL) {
        return -EINVAL;
    }
    if (cfg->backend != LUME_CAPTURE_BACKEND_VIRTUAL &&
        cfg->backend != LUME_CAPTURE_BACKEND_V4L2_UVC &&
        cfg->backend != LUME_CAPTURE_BACKEND_RK3588_HDMIRX) {
        return -EINVAL;
    }
    if (cfg->backend != LUME_CAPTURE_BACKEND_VIRTUAL) {
        if (!cfg->device_path || !lume_capture_validate_video_dev_path(cfg->device_path)) {
            return -EINVAL;
        }
    }

    uint32_t buf_count = cfg->buffer_count ? cfg->buffer_count : LUME_CAPTURE_MAX_BUFFERS;
    if (buf_count < LUME_FRAME_POOL_MAX_IN_FLIGHT || buf_count > LUME_CAPTURE_MAX_BUFFERS) {
        return -EINVAL;
    }

    LumeCaptureSession* s = (LumeCaptureSession*)calloc(1u, sizeof(*s));
    if (!s) {
        return -ENOMEM;
    }
    if (pthread_mutex_init(&s->mu, NULL) != 0) {
        free(s);
        return -ENOMEM;
    }

    s->cfg = *cfg;
    s->pool = pool;
    s->video_fd = -1;
    s->lau1_tcp_fd = -1;
    s->width = cfg->width ? cfg->width : 1920u;
    s->height = cfg->height ? cfg->height : 1080u;
    s->active_pixfmt = cfg->pixfmt ? cfg->pixfmt : LUME_CAPTURE_PIXFMT_NV12;
    s->buffer_count = buf_count;
    s->generation = 1u;
    s->next_seq = 0u;
    s->lau1_stream_id = cfg->lau1_stream_id ? cfg->lau1_stream_id : (0x43415000u | (cfg->tile_id & 0xFFu));

    if (cfg->device_path) {
        size_t len = strlen(cfg->device_path);
        if (len >= sizeof(s->device_path_buf)) {
            pthread_mutex_destroy(&s->mu);
            free(s);
            return -EINVAL;
        }
        memcpy(s->device_path_buf, cfg->device_path, len + 1u);
        s->cfg.device_path = s->device_path_buf;
    }
    if (cfg->local_media_unix_path) {
        size_t len = strlen(cfg->local_media_unix_path);
        if (len >= sizeof(s->local_unix_buf)) {
            pthread_mutex_destroy(&s->mu);
            free(s);
            return -EINVAL;
        }
        memcpy(s->local_unix_buf, cfg->local_media_unix_path, len + 1u);
        s->cfg.local_media_unix_path = s->local_unix_buf;
    }
    if (cfg->lau1_tcp_host) {
        size_t len = strlen(cfg->lau1_tcp_host);
        if (len >= sizeof(s->lau1_host_buf)) {
            pthread_mutex_destroy(&s->mu);
            free(s);
            return -EINVAL;
        }
        memcpy(s->lau1_host_buf, cfg->lau1_tcp_host, len + 1u);
        s->cfg.lau1_tcp_host = s->lau1_host_buf;
    }

    for (uint32_t i = 0u; i < LUME_CAPTURE_MAX_BUFFERS; ++i) {
        s->bufs[i].index = i;
        s->bufs[i].dmabuf_fd = -1;
        s->bufs[i].conv_fd = -1;
    }

    if (cfg->backend == LUME_CAPTURE_BACKEND_VIRTUAL) {
        s->ops = lume_capture_virtual_ops();
        s->handle_kind = cfg->virtual_handle_kind ? cfg->virtual_handle_kind : LUME_HANDLE_DMABUF_FD;
        s->frame_fmt = (s->active_pixfmt == LUME_CAPTURE_PIXFMT_RGBA8) ? LUME_FMT_RGBA8 : LUME_FMT_NV12;
    } else {
        s->ops = lume_capture_v4l2_ops();
        s->handle_kind = LUME_HANDLE_DMABUF_FD;
        s->frame_fmt = LUME_FMT_NV12;
    }

    int frc = lume_tile_fence_init(&s->fence, cfg->tile_id, cfg->on_reclaimed, cfg->on_reclaimed_ctx);
    if (frc != 0) {
        pthread_mutex_destroy(&s->mu);
        free(s);
        return frc;
    }

    *out_session = s;
    return 0;
}

int lume_capture_session_start(LumeCaptureSession* session) {
    if (!session || !session->ops || !session->ops->start) {
        return -EINVAL;
    }
    pthread_mutex_lock(&session->mu);
    if (session->started || session->handles_closed || session->bus_evicted) {
        pthread_mutex_unlock(&session->mu);
        return -EINVAL;
    }
    int rc = session->ops->start(session);
    if (rc == 0) {
        int erc = lume_capture_open_egress_locked(session);
        if (erc != 0) {
            if (session->ops->close_handles) {
                session->ops->close_handles(session);
            }
            pthread_mutex_unlock(&session->mu);
            return erc;
        }
        session->started = true;
        session->running = true;
    }
    pthread_mutex_unlock(&session->mu);
    return rc;
}

int lume_capture_session_poll_once(LumeCaptureSession* session, int timeout_ms) {
    if (!session || !session->ops || !session->ops->poll_once) {
        return -EINVAL;
    }
    return session->ops->poll_once(session, timeout_ms);
}

int lume_capture_session_stop_capture(LumeCaptureSession* session) {
    if (!session) {
        return -EINVAL;
    }
    pthread_mutex_lock(&session->mu);
    session->running = false;
    if (session->ops && session->ops->stop_capture) {
        session->ops->stop_capture(session);
    }
    pthread_mutex_unlock(&session->mu);
    return 0;
}

uint32_t lume_capture_session_mark_bus_evicted(LumeCaptureSession* session) {
    if (!session) {
        return 0u;
    }
    __atomic_add_fetch(&session->active_ops, 1u, __ATOMIC_RELAXED);
    pthread_mutex_lock(&session->mu);
    session->bus_evicted = true;
    session->running = false;
    if (session->ops && session->ops->stop_capture) {
        session->ops->stop_capture(session);
    }
    LumeFramePool* pool = session->pool;
    pthread_mutex_unlock(&session->mu);

    /* Pause the pool outside session->mu so any unconsumed PENDING frame invokes
     * release_cb immediately without touching frames held by the renderer. */
    if (pool) {
        (void)lume_frame_pool_pause(pool, NULL);
    }

    pthread_mutex_lock(&session->mu);
    (void)lume_tile_fence_mark_bus_evicted(&session->fence);
    if (session->buffers_in_flight == 0u) {
        (void)lume_tile_fence_mark_render_released(&session->fence);
    }
    uint32_t mask = lume_tile_fence_mask(&session->fence);
    pthread_mutex_unlock(&session->mu);
    __atomic_sub_fetch(&session->active_ops, 1u, __ATOMIC_RELEASE);
    return mask;
}

uint32_t lume_capture_session_mark_render_released(LumeCaptureSession* session) {
    if (!session) {
        return 0u;
    }
    return lume_tile_fence_mark_render_released(&session->fence);
}

int lume_capture_session_try_reclaim(LumeCaptureSession* session) {
    if (!session) {
        return -EINVAL;
    }

    __atomic_add_fetch(&session->active_ops, 1u, __ATOMIC_RELAXED);
    pthread_mutex_lock(&session->mu);
    if (session->reclaim_in_progress || session->reclaim_done) {
        pthread_mutex_unlock(&session->mu);
        __atomic_sub_fetch(&session->active_ops, 1u, __ATOMIC_RELEASE);
        return -EALREADY;
    }
    if (session->buffers_in_flight != 0u) {
        /* Hard safety invariant: never claim destroy or close handles while frames are in flight. */
        pthread_mutex_unlock(&session->mu);
        __atomic_sub_fetch(&session->active_ops, 1u, __ATOMIC_RELEASE);
        return -EBUSY;
    }

    /* Atomic D2 dual-fence claim under session->mu: requires BUS_EVICTED && RENDER_FRAMES_RELEASED. */
    int rc = lume_tile_fence_claim_destroy(&session->fence);
    if (rc != 0) {
        pthread_mutex_unlock(&session->mu);
        __atomic_sub_fetch(&session->active_ops, 1u, __ATOMIC_RELEASE);
        return rc;
    }

    session->reclaim_in_progress = true;
    session->running = false;
    lume_capture_close_egress_locked(session);
    if (session->ops && session->ops->close_handles) {
        session->ops->close_handles(session);
    }
    session->handles_closed = true;
    pthread_mutex_unlock(&session->mu);

    /* Notify caller strictly AFTER all native handles are closed and unmapped. */
    lume_tile_fence_finish_destroy(&session->fence);

    pthread_mutex_lock(&session->mu);
    session->reclaim_done = true;
    session->reclaim_in_progress = false;
    pthread_mutex_unlock(&session->mu);
    __atomic_sub_fetch(&session->active_ops, 1u, __ATOMIC_RELEASE);
    return 0;
}

int lume_capture_session_destroy(LumeCaptureSession* session) {
    if (!session) {
        return 0;
    }
    int rc = lume_capture_session_try_reclaim(session);
    if (rc != 0 && rc != -EALREADY) {
        return rc;
    }

    pthread_mutex_lock(&session->mu);
    bool ready_to_free = session->reclaim_done &&
                         !session->reclaim_in_progress &&
                         session->handles_closed &&
                         session->buffers_in_flight == 0u;
    pthread_mutex_unlock(&session->mu);

    if (!ready_to_free ||
        __atomic_load_n(&session->active_ops, __ATOMIC_ACQUIRE) != 0u) {
        return -EBUSY;
    }

    pthread_mutex_destroy(&session->mu);
    free(session);
    return 0;
}

int lume_capture_session_get_stats(LumeCaptureSession* session, LumeCaptureStats* out_stats) {
    if (!session || !out_stats) {
        return -EINVAL;
    }
    memset(out_stats, 0, sizeof(*out_stats));
    pthread_mutex_lock(&session->mu);
    out_stats->tile_id = session->cfg.tile_id;
    out_stats->backend = session->cfg.backend;
    out_stats->active_pixfmt = session->active_pixfmt;
    out_stats->active_egress = session->active_egress;
    out_stats->width = session->width;
    out_stats->height = session->height;
    out_stats->generation = session->generation;
    out_stats->open_handles = session->open_handles;
    out_stats->buffers_in_flight = session->buffers_in_flight;
    out_stats->reclaimed_handles_closed = session->reclaimed_handles_closed;
    out_stats->frames_captured = session->frames_captured;
    out_stats->frames_submitted = session->frames_submitted;
    out_stats->frames_dropped_backpressure = session->frames_dropped_backpressure;
    out_stats->frames_released = session->frames_released;
    out_stats->encoded_aus_sent = session->encoded_aus_sent;
    out_stats->source_changes = session->source_changes;
    out_stats->hotplug_losses = session->hotplug_losses;
    out_stats->running = session->running;
    out_stats->signal_present = session->signal_present;
    out_stats->bus_evicted = session->bus_evicted;
    out_stats->handles_closed = session->handles_closed;
    out_stats->fence_mask = lume_tile_fence_mask(&session->fence);
    pthread_mutex_unlock(&session->mu);
    return 0;
}
