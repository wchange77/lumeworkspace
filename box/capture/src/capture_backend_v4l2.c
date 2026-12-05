/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Linux V4L2 UVC Capture Dongle & RK3588 Native HDMI-RX (rk_hdmirx MPLANE)
 * Zero-Copy DMA-BUF Ingress Backend.
 *
 * - Compiles full Linux V4L2/HDMI-RX UAPI paths on Linux (#ifdef __linux__)
 *   strictly under -std=c11 -Wall -Wextra -Werror -Wpedantic.
 * - Compiles clean non-Linux stubs returning -ENOTSUP on macOS/BSD hosts.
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
#include <stdio.h>
#include <string.h>

#if defined(__linux__)

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int xioctl(int fd, unsigned long request, void* arg) {
    int r;
    do {
        r = ioctl(fd, request, arg);
    } while (r < 0 && errno == EINTR);
    return r;
}

static bool detect_h264_irap(const uint8_t* data, size_t len) {
    for (size_t i = 0u; i + 4u < len; ++i) {
        if (data[i] == 0x00u && data[i + 1u] == 0x00u) {
            size_t sc = 0u;
            if (data[i + 2u] == 0x01u) {
                sc = 3u;
            } else if (data[i + 2u] == 0x00u && data[i + 3u] == 0x01u) {
                sc = 4u;
            }
            if (sc > 0u && i + sc < len) {
                uint8_t nal_type = (uint8_t)(data[i + sc] & 0x1Fu);
                if (nal_type == 5u) {
                    return true;
                }
                i += sc;
            }
        }
    }
    return false;
}

/* Converts packed YUYV (4:2:2) into planar NV12 (4:2:0) for UVC dongles without native NV12.
 * Caller guarantees even width/height and verified buffer lengths via size_t bounds checks. */
static void convert_yuyv_to_nv12(const uint8_t* yuyv,
                                 size_t yuyv_stride,
                                 uint8_t* nv12_y,
                                 uint8_t* nv12_uv,
                                 uint32_t width,
                                 uint32_t height) {
    uint32_t uv_rows = height / 2u;
    for (uint32_t y = 0u; y < height; ++y) {
        const uint8_t* row = yuyv + (size_t)y * yuyv_stride;
        uint8_t* dst_y = nv12_y + (size_t)y * (size_t)width;
        uint8_t* dst_uv = (((y & 1u) == 0u) && ((y / 2u) < uv_rows))
                              ? (nv12_uv + (size_t)(y / 2u) * (size_t)width)
                              : NULL;
        for (uint32_t x = 0u; x + 1u < width; x += 2u) {
            const uint8_t* px = row + (size_t)x * 2u;
            dst_y[x] = px[0];
            dst_y[x + 1u] = px[2];
            if (dst_uv) {
                dst_uv[x] = px[1];
                dst_uv[x + 1u] = px[3];
            }
        }
    }
}

static void probe_v4l2_formats(int fd, uint32_t buf_type, LumeCaptureDeviceInfo* info) {
    struct v4l2_fmtdesc fdesc;
    memset(&fdesc, 0, sizeof(fdesc));
    fdesc.type = buf_type;
    for (fdesc.index = 0u; fdesc.index < 64u; ++fdesc.index) {
        if (xioctl(fd, VIDIOC_ENUM_FMT, &fdesc) != 0) {
            break;
        }
        if (fdesc.pixelformat == V4L2_PIX_FMT_NV12 || fdesc.pixelformat == V4L2_PIX_FMT_NV12M) {
            info->supports_nv12 = true;
        } else if (fdesc.pixelformat == V4L2_PIX_FMT_YUYV) {
            info->supports_yuyv = true;
        } else if (fdesc.pixelformat == V4L2_PIX_FMT_H264) {
            info->supports_h264 = true;
        }
    }
}

int lume_capture_enumerate_devices(LumeCaptureDeviceInfo* out_devices,
                                   size_t max_devices,
                                   size_t* out_count) {
    if (!out_count) {
        return -EINVAL;
    }
    *out_count = 0u;
    if (max_devices > 0u && !out_devices) {
        return -EINVAL;
    }

    DIR* dir = opendir("/dev");
    if (!dir) {
        return -errno;
    }

    size_t found = 0u;
    struct dirent* ent;
    while ((ent = readdir(dir)) != NULL && found < max_devices) {
        if (strncmp(ent->d_name, "video", 5u) != 0) {
            continue;
        }
        char path[LUME_CAPTURE_DEV_PATH_MAX];
        int n = snprintf(path, sizeof(path), "/dev/%s", ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(path) || !lume_capture_validate_video_dev_path(path)) {
            continue;
        }

        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            continue;
        }
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
            close(fd);
            continue;
        }
        struct v4l2_capability cap;
        memset(&cap, 0, sizeof(cap));
        if (xioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
            bool is_sp = (caps & V4L2_CAP_VIDEO_CAPTURE) != 0u;
            bool is_mp = (caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE) != 0u;
            if ((is_sp || is_mp) && (caps & V4L2_CAP_STREAMING) != 0u) {
                LumeCaptureDeviceInfo* dst = &out_devices[found];
                memset(dst, 0, sizeof(*dst));
                (void)snprintf(dst->dev_path, sizeof(dst->dev_path), "%s", path);
                (void)snprintf(dst->driver, sizeof(dst->driver), "%.*s",
                               (int)sizeof(cap.driver), (const char*)cap.driver);
                (void)snprintf(dst->card, sizeof(dst->card), "%.*s",
                               (int)sizeof(cap.card), (const char*)cap.card);
                (void)snprintf(dst->bus_info, sizeof(dst->bus_info), "%.*s",
                               (int)sizeof(cap.bus_info), (const char*)cap.bus_info);
                dst->supports_mplane = is_mp;
                dst->supports_streaming = true;
                dst->is_hdmirx = lume_capture_strcasestr_ascii(dst->driver, "hdmirx") ||
                                 lume_capture_strcasestr_ascii(dst->card, "hdmirx");
                if (is_mp) {
                    probe_v4l2_formats(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, dst);
                }
                if (is_sp) {
                    probe_v4l2_formats(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, dst);
                }
                found++;
            }
        }
        close(fd);
    }

    closedir(dir);
    *out_count = found;
    return 0;
}

static uint32_t v4l2_buf_type(const LumeCaptureSession* s) {
    return s->is_mplane ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_CAPTURE;
}

static int v4l2_qbuf_locked(LumeCaptureSession* s, uint32_t index) {
    if (s->video_fd < 0 || index >= s->buffer_count) {
        return -EINVAL;
    }
    struct v4l2_buffer buf;
    struct v4l2_plane planes[VIDEO_MAX_PLANES];
    memset(&buf, 0, sizeof(buf));
    buf.type = v4l2_buf_type(s);
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = index;
    if (s->is_mplane) {
        memset(planes, 0, sizeof(planes));
        buf.m.planes = planes;
        buf.length = s->num_planes ? s->num_planes : 1u;
    }
    if (xioctl(s->video_fd, VIDIOC_QBUF, &buf) != 0) {
        return -errno;
    }
    return 0;
}

static void v4l2_release_buffers_locked(LumeCaptureSession* s, bool call_reqbufs_zero) {
    if (s->video_fd >= 0) {
        uint32_t btype = v4l2_buf_type(s);
        (void)xioctl(s->video_fd, VIDIOC_STREAMOFF, &btype);
    }
    for (uint32_t i = 0u; i < s->buffer_count; ++i) {
        LumeCaptureBuffer* b = &s->bufs[i];
        if (b->mmap_ptr && b->mmap_len > 0u) {
            (void)munmap(b->mmap_ptr, b->mmap_len);
            b->mmap_ptr = NULL;
            b->mmap_len = 0u;
        }
        if (b->conv_ptr && b->conv_len > 0u) {
            (void)munmap(b->conv_ptr, b->conv_len);
            b->conv_ptr = NULL;
            b->conv_len = 0u;
        }
        if (b->conv_fd >= 0) {
            close(b->conv_fd);
            b->conv_fd = -1;
            if (s->open_handles > 0u) {
                s->open_handles--;
            }
            s->reclaimed_handles_closed++;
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
    /* Only issue VIDIOC_REQBUFS(count=0) when keeping video_fd open across hotplug
     * renegotiation; on final close, closing video_fd frees MMAP buffers without
     * clobbering active producer rings in v4l2loopback. */
    if (call_reqbufs_zero && s->video_fd >= 0) {
        struct v4l2_requestbuffers req;
        memset(&req, 0, sizeof(req));
        req.count = 0u;
        req.type = v4l2_buf_type(s);
        req.memory = V4L2_MEMORY_MMAP;
        (void)xioctl(s->video_fd, VIDIOC_REQBUFS, &req);
    }
}

static uint32_t pixfmt_to_v4l2_fourcc(LumeCapturePixFmt fmt) {
    switch (fmt) {
    case LUME_CAPTURE_PIXFMT_YUYV: return V4L2_PIX_FMT_YUYV;
    case LUME_CAPTURE_PIXFMT_H264: return V4L2_PIX_FMT_H264;
    case LUME_CAPTURE_PIXFMT_NV12:
    default:                       return V4L2_PIX_FMT_NV12;
    }
}

static int v4l2_configure_and_stream_locked(LumeCaptureSession* s, uint32_t* out_fps_num) {
    if (out_fps_num) {
        *out_fps_num = 60u;
    }

    if (s->cfg.backend == LUME_CAPTURE_BACKEND_RK3588_HDMIRX) {
        struct v4l2_dv_timings timings;
        memset(&timings, 0, sizeof(timings));
        if (xioctl(s->video_fd, VIDIOC_QUERY_DV_TIMINGS, &timings) != 0) {
            int err = errno;
            if (err == ENOLINK || err == ENOLCK || err == ERANGE) {
                s->signal_present = false;
                return -ENOLINK;
            }
            return -err;
        }
        if (xioctl(s->video_fd, VIDIOC_S_DV_TIMINGS, &timings) != 0) {
            return -errno;
        }
        if (timings.type == V4L2_DV_BT_656_1120 && timings.bt.width > 0u && timings.bt.height > 0u) {
            s->width = timings.bt.width;
            s->height = timings.bt.height;
            uint64_t htotal = (uint64_t)timings.bt.width + timings.bt.hfrontporch +
                              timings.bt.hsync + timings.bt.hbackporch;
            uint64_t vtotal = (uint64_t)timings.bt.height + timings.bt.vfrontporch +
                              timings.bt.vsync + timings.bt.vbackporch;
            if (out_fps_num && htotal > 0u && vtotal > 0u && timings.bt.pixelclock > 0u) {
                uint64_t fps = timings.bt.pixelclock / (htotal * vtotal);
                if (fps > 0u && fps <= 240u) {
                    *out_fps_num = (uint32_t)fps;
                }
            }
        }
    }

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = v4l2_buf_type(s);
    uint32_t fourcc = pixfmt_to_v4l2_fourcc(s->active_pixfmt);

    if (s->is_mplane) {
        fmt.fmt.pix_mp.width = s->width;
        fmt.fmt.pix_mp.height = s->height;
        fmt.fmt.pix_mp.pixelformat = fourcc;
        fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
        fmt.fmt.pix_mp.num_planes = 1u;
    } else {
        fmt.fmt.pix.width = s->width;
        fmt.fmt.pix.height = s->height;
        fmt.fmt.pix.pixelformat = fourcc;
        fmt.fmt.pix.field = V4L2_FIELD_NONE;
    }

    if (xioctl(s->video_fd, VIDIOC_S_FMT, &fmt) != 0) {
        return -errno;
    }

    uint32_t actual_fourcc = s->is_mplane ? fmt.fmt.pix_mp.pixelformat : fmt.fmt.pix.pixelformat;
    uint32_t stride0 = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t nplanes = 1u;
    if (s->is_mplane) {
        width = fmt.fmt.pix_mp.width;
        height = fmt.fmt.pix_mp.height;
        nplanes = fmt.fmt.pix_mp.num_planes;
        if (nplanes == 0u || nplanes > VIDEO_MAX_PLANES) {
            return -EINVAL;
        }
        stride0 = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    } else {
        width = fmt.fmt.pix.width;
        height = fmt.fmt.pix.height;
        nplanes = 1u;
        stride0 = fmt.fmt.pix.bytesperline;
    }

    if (width == 0u || height == 0u || width > LUME_CAPTURE_MAX_DIM || height > LUME_CAPTURE_MAX_DIM) {
        return -ERANGE;
    }

    LumeCapturePixFmt resolved_fmt;
    if (actual_fourcc == V4L2_PIX_FMT_NV12) {
        if (nplanes != 1u) {
            return -ENOTSUP;
        }
        resolved_fmt = LUME_CAPTURE_PIXFMT_NV12;
    } else if (actual_fourcc == V4L2_PIX_FMT_YUYV) {
        if (nplanes != 1u) {
            return -ENOTSUP;
        }
        resolved_fmt = LUME_CAPTURE_PIXFMT_YUYV;
    } else if (actual_fourcc == V4L2_PIX_FMT_H264) {
        if (nplanes != 1u) {
            return -ENOTSUP;
        }
        resolved_fmt = LUME_CAPTURE_PIXFMT_H264;
    } else {
        /* Reject unknown or non-contiguous multi-fd formats cleanly (fail-closed). */
        return -ENOTSUP;
    }

    if ((resolved_fmt == LUME_CAPTURE_PIXFMT_NV12 || resolved_fmt == LUME_CAPTURE_PIXFMT_YUYV) &&
        ((width & 1u) != 0u || (height & 1u) != 0u)) {
        return -EINVAL;
    }

    if (stride0 == 0u) {
        stride0 = (resolved_fmt == LUME_CAPTURE_PIXFMT_YUYV) ? (width * 2u) : width;
    }
    if (resolved_fmt == LUME_CAPTURE_PIXFMT_YUYV && (size_t)stride0 < (size_t)width * 2u) {
        return -EINVAL;
    }
    if (resolved_fmt == LUME_CAPTURE_PIXFMT_NV12 && (size_t)stride0 < (size_t)width) {
        return -EINVAL;
    }
    if ((size_t)stride0 > (size_t)LUME_CAPTURE_MAX_DIM * 4u) {
        return -ERANGE;
    }
    size_t plane_y_bytes = (size_t)stride0 * (size_t)height;
    if (plane_y_bytes > (size_t)UINT32_MAX) {
        return -ERANGE;
    }

    s->width = width;
    s->height = height;
    s->num_planes = nplanes;
    s->active_pixfmt = resolved_fmt;

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = s->buffer_count;
    req.type = v4l2_buf_type(s);
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(s->video_fd, VIDIOC_REQBUFS, &req) != 0) {
        return -errno;
    }
    /* Require at least double-buffering (2 buffers) so one frame can remain in flight
     * while the driver captures the next; drivers like v4l2loopback or compact UVC
     * dongles may legitimately clamp VIDIOC_REQBUFS below LUME_FRAME_POOL_MAX_IN_FLIGHT (3). */
    if (req.count < 2u) {
        v4l2_release_buffers_locked(s, false);
        return -ENOMEM;
    }
    if (req.count < s->buffer_count) {
        s->buffer_count = req.count;
    }

    bool need_mmap = (s->active_pixfmt == LUME_CAPTURE_PIXFMT_YUYV ||
                      s->active_pixfmt == LUME_CAPTURE_PIXFMT_H264);
    bool need_conv = (s->active_pixfmt == LUME_CAPTURE_PIXFMT_YUYV);

    for (uint32_t i = 0u; i < s->buffer_count; ++i) {
        struct v4l2_buffer buf;
        struct v4l2_plane planes[VIDEO_MAX_PLANES];
        memset(&buf, 0, sizeof(buf));
        buf.type = v4l2_buf_type(s);
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (s->is_mplane) {
            memset(planes, 0, sizeof(planes));
            buf.m.planes = planes;
            buf.length = s->num_planes;
        }
        if (xioctl(s->video_fd, VIDIOC_QUERYBUF, &buf) != 0) {
            int err = -errno;
            v4l2_release_buffers_locked(s, false);
            return err;
        }

        LumeCaptureBuffer* cb = &s->bufs[i];
        cb->index = i;
        cb->generation = s->generation;

        /* Zero-copy DMA-BUF export for raw NV12 capture (UVC & RK3588 HDMI-RX). */
        if (s->active_pixfmt == LUME_CAPTURE_PIXFMT_NV12) {
            struct v4l2_exportbuffer exp;
            memset(&exp, 0, sizeof(exp));
            exp.type = v4l2_buf_type(s);
            exp.index = i;
            exp.plane = 0u;
            exp.flags = O_CLOEXEC | O_RDONLY;
            if (xioctl(s->video_fd, VIDIOC_EXPBUF, &exp) != 0) {
                int err = -errno;
                v4l2_release_buffers_locked(s, false);
                return err;
            }
            cb->dmabuf_fd = exp.fd;
            cb->src_stride = stride0;
            cb->stride[0] = stride0;
            cb->stride[1] = stride0;
            cb->offset[0] = 0u;
            cb->offset[1] = (uint32_t)plane_y_bytes;
            s->open_handles++;
        }

        if (need_mmap) {
            size_t mlen = s->is_mplane ? (size_t)planes[0].length : (size_t)buf.length;
            off_t moff = s->is_mplane ? (off_t)planes[0].m.mem_offset : (off_t)buf.m.offset;
            if (mlen == 0u || (need_conv && mlen < (size_t)s->height * (size_t)stride0)) {
                v4l2_release_buffers_locked(s, false);
                return -EINVAL;
            }
            void* ptr = mmap(NULL, mlen, PROT_READ | PROT_WRITE, MAP_SHARED, s->video_fd, moff);
            if (ptr == MAP_FAILED) {
                int err = -errno;
                v4l2_release_buffers_locked(s, false);
                return err;
            }
            cb->mmap_ptr = ptr;
            cb->mmap_len = mlen;
            cb->src_stride = stride0;
        }

        if (need_conv) {
            size_t y_bytes = (size_t)s->width * (size_t)s->height;
            size_t uv_bytes = (size_t)s->width * (((size_t)s->height + 1u) / 2u);
            size_t nv12_sz = y_bytes + uv_bytes;
            int cfd = -1;
            void* cptr = NULL;
            int crc = lume_capture_create_anon_shm(nv12_sz, &cfd, &cptr);
            if (crc != 0) {
                v4l2_release_buffers_locked(s, false);
                return crc;
            }
            cb->conv_fd = cfd;
            cb->conv_ptr = cptr;
            cb->conv_len = nv12_sz;
            cb->stride[0] = s->width;
            cb->stride[1] = s->width;
            cb->offset[0] = 0u;
            cb->offset[1] = (uint32_t)y_bytes;
            s->open_handles++;
        }

        int qrc = v4l2_qbuf_locked(s, i);
        if (qrc != 0) {
            v4l2_release_buffers_locked(s, false);
            return qrc;
        }
        cb->state = LUME_CAP_BUF_QUEUED;
    }

    uint32_t btype = v4l2_buf_type(s);
    if (xioctl(s->video_fd, VIDIOC_STREAMON, &btype) != 0) {
        int err = -errno;
        v4l2_release_buffers_locked(s, false);
        return err;
    }
    s->signal_present = true;
    return 0;
}

static int v4l2_start(LumeCaptureSession* s) {
    int fd = open(s->device_path_buf, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return -errno;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
        close(fd);
        return -ENOTTY;
    }

    struct v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (xioctl(fd, VIDIOC_QUERYCAP, &cap) != 0) {
        int err = -errno;
        close(fd);
        return err;
    }

    uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
    if ((caps & V4L2_CAP_STREAMING) == 0u) {
        close(fd);
        return -ENOTSUP;
    }

    if (s->cfg.backend == LUME_CAPTURE_BACKEND_RK3588_HDMIRX) {
        if ((caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE) == 0u) {
            close(fd);
            return -ENOTSUP;
        }
        s->is_mplane = true;
        struct v4l2_event_subscription sub;
        memset(&sub, 0, sizeof(sub));
        sub.type = V4L2_EVENT_SOURCE_CHANGE;
        sub.id = 0u;
        (void)xioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &sub);
    } else {
        if ((caps & V4L2_CAP_VIDEO_CAPTURE) == 0u) {
            close(fd);
            return -ENOTSUP;
        }
        s->is_mplane = false;
    }

    s->video_fd = fd;
    s->open_handles++;

    int rc = v4l2_configure_and_stream_locked(s, NULL);
    if (rc == -ENOLINK && s->cfg.backend == LUME_CAPTURE_BACKEND_RK3588_HDMIRX) {
        /* HDMI-RX started with cable unplugged: stay alive waiting for V4L2_EVENT_SOURCE_CHANGE. */
        s->signal_present = false;
        return 0;
    }
    if (rc != 0) {
        close(s->video_fd);
        s->video_fd = -1;
        if (s->open_handles > 0u) {
            s->open_handles--;
        }
        return rc;
    }
    return 0;
}

static int v4l2_handle_source_change(LumeCaptureSession* s, bool from_pending) {
    pthread_mutex_lock(&s->mu);
    if (s->bus_evicted || s->handles_closed || !s->started || s->video_fd < 0) {
        s->pending_source_change = false;
        pthread_mutex_unlock(&s->mu);
        return -EPIPE;
    }
    if (!from_pending) {
        struct v4l2_event ev;
        memset(&ev, 0, sizeof(ev));
        if (xioctl(s->video_fd, VIDIOC_DQEVENT, &ev) != 0) {
            int err = -errno;
            pthread_mutex_unlock(&s->mu);
            return err;
        }
        if (ev.type != V4L2_EVENT_SOURCE_CHANGE ||
            (ev.u.src_change.changes & V4L2_EVENT_SRC_CH_RESOLUTION) == 0u) {
            pthread_mutex_unlock(&s->mu);
            return 0;
        }
    }

    s->pending_source_change = true;
    s->renegotiating = true;
    LumeFramePool* pool = s->pool;
    pthread_mutex_unlock(&s->mu);

    if (pool) {
        (void)lume_frame_pool_drain(pool, NULL);
    }

    /* Wait briefly for renderer to return in-flight buffers before tearing down DMA-BUF fds. */
    uint64_t deadline = lume_capture_now_ms() + 1000u;
    for (;;) {
        pthread_mutex_lock(&s->mu);
        if (s->bus_evicted || s->handles_closed || !s->started || s->video_fd < 0) {
            s->renegotiating = false;
            s->pending_source_change = false;
            pthread_mutex_unlock(&s->mu);
            return -EPIPE;
        }
        uint32_t inflight = s->buffers_in_flight;
        pthread_mutex_unlock(&s->mu);
        if (inflight == 0u || lume_capture_now_ms() >= deadline) {
            break;
        }
        struct timespec ts = {0, 2000000L};
        (void)nanosleep(&ts, NULL);
    }

    LumeCaptureSourceChangeFn cb = NULL;
    void* cb_ctx = NULL;
    LumeCaptureSourceChangeEvent scev;
    memset(&scev, 0, sizeof(scev));

    pthread_mutex_lock(&s->mu);
    if (s->bus_evicted || s->handles_closed || !s->started || s->video_fd < 0) {
        s->renegotiating = false;
        s->pending_source_change = false;
        pthread_mutex_unlock(&s->mu);
        return -EPIPE;
    }
    if (s->buffers_in_flight != 0u) {
        /* Keep pending_source_change = true so next poll retries once renderer releases. */
        s->renegotiating = false;
        pthread_mutex_unlock(&s->mu);
        return -EBUSY;
    }

    s->pending_source_change = false;
    v4l2_release_buffers_locked(s, true);
    s->generation++;
    s->source_changes++;

    uint32_t fps_num = 60u;
    int rc = v4l2_configure_and_stream_locked(s, &fps_num);
    if (rc == -ENOLINK) {
        s->signal_present = false;
        s->hotplug_losses++;
        rc = 0;
    }
    s->renegotiating = false;
    cb = s->cfg.on_source_change;
    cb_ctx = s->cfg.on_source_change_ctx;
    scev.tile_id = s->cfg.tile_id;
    scev.width = s->signal_present ? s->width : 0u;
    scev.height = s->signal_present ? s->height : 0u;
    scev.fps_num = s->signal_present ? fps_num : 0u;
    scev.fps_den = 1u;
    scev.generation = s->generation;
    scev.signal_present = s->signal_present;
    pthread_mutex_unlock(&s->mu);

    if (rc == 0 && cb) {
        cb(cb_ctx, &scev);
    }
    return rc == 0 ? 1 : rc;
}

static int v4l2_poll_once(LumeCaptureSession* s, int timeout_ms) {
    pthread_mutex_lock(&s->mu);
    int fd = s->video_fd;
    bool running = s->running && !s->bus_evicted && !s->handles_closed;
    bool pending_sc = s->pending_source_change;
    pthread_mutex_unlock(&s->mu);

    if (fd < 0 || !running) {
        return -EPIPE;
    }
    if (pending_sc) {
        return v4l2_handle_source_change(s, true);
    }

    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN | POLLPRI;
    pfd.revents = 0;

    int prc;
    do {
        prc = poll(&pfd, 1, timeout_ms);
    } while (prc < 0 && errno == EINTR);
    if (prc < 0) {
        return -errno;
    }
    if (prc == 0) {
        return 0;
    }

    if ((pfd.revents & POLLPRI) != 0) {
        return v4l2_handle_source_change(s, false);
    }
    if ((pfd.revents & POLLIN) == 0) {
        return ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) ? -EIO : 0;
    }

    LumeFrameDescriptor desc;
    memset(&desc, 0, sizeof(desc));
    bool submit_frame = false;
    uint32_t dq_idx = 0u;
    uint64_t seq = 0u;
    LumeFramePool* pool = NULL;

    pthread_mutex_lock(&s->mu);
    if (!s->running || s->bus_evicted || s->handles_closed || s->video_fd < 0) {
        pthread_mutex_unlock(&s->mu);
        return -EPIPE;
    }

    struct v4l2_buffer buf;
    struct v4l2_plane planes[VIDEO_MAX_PLANES];
    memset(&buf, 0, sizeof(buf));
    buf.type = v4l2_buf_type(s);
    buf.memory = V4L2_MEMORY_MMAP;
    if (s->is_mplane) {
        memset(planes, 0, sizeof(planes));
        buf.m.planes = planes;
        buf.length = s->num_planes;
    }
    if (xioctl(s->video_fd, VIDIOC_DQBUF, &buf) != 0) {
        int err = -errno;
        pthread_mutex_unlock(&s->mu);
        return (err == -EAGAIN) ? 0 : err;
    }

    if (buf.index >= s->buffer_count) {
        pthread_mutex_unlock(&s->mu);
        return -EIO;
    }

    dq_idx = buf.index;
    LumeCaptureBuffer* cb = &s->bufs[dq_idx];
    uint64_t now_us = lume_capture_now_us();
    uint64_t media_pts_us = now_us;
    if ((buf.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC &&
        buf.timestamp.tv_sec >= 0 && buf.timestamp.tv_usec >= 0) {
        media_pts_us = (uint64_t)buf.timestamp.tv_sec * 1000000u + (uint64_t)buf.timestamp.tv_usec;
    }
    s->frames_captured++;

    size_t bytesused = s->is_mplane ? (size_t)planes[0].bytesused : (size_t)buf.bytesused;

    if (s->active_pixfmt == LUME_CAPTURE_PIXFMT_H264) {
        if (cb->mmap_ptr && bytesused > 0u && bytesused <= cb->mmap_len) {
            bool is_key = ((buf.flags & V4L2_BUF_FLAG_KEYFRAME) != 0u) ||
                          detect_h264_irap((const uint8_t*)cb->mmap_ptr, bytesused);
            (void)lume_capture_egress_send_au_locked(
                s, (const uint8_t*)cb->mmap_ptr, bytesused, now_us, media_pts_us, is_key);
        }
        cb->state = (v4l2_qbuf_locked(s, dq_idx) == 0) ? LUME_CAP_BUF_QUEUED : LUME_CAP_BUF_FREE;
        pthread_mutex_unlock(&s->mu);
        return 1;
    }

    int out_fd = cb->dmabuf_fd;
    LumeHandleKind out_kind = LUME_HANDLE_DMABUF_FD;
    if (s->active_pixfmt == LUME_CAPTURE_PIXFMT_YUYV) {
        size_t req_src = (size_t)s->height * (size_t)cb->src_stride;
        size_t req_dst = (size_t)s->width * (size_t)s->height +
                         (size_t)s->width * (((size_t)s->height + 1u) / 2u);
        if (!cb->mmap_ptr || !cb->conv_ptr || cb->conv_fd < 0 ||
            (size_t)cb->src_stride < (size_t)s->width * 2u ||
            req_src > bytesused || req_src > cb->mmap_len || cb->conv_len < req_dst) {
            s->frames_dropped_backpressure++;
            cb->state = (v4l2_qbuf_locked(s, dq_idx) == 0) ? LUME_CAP_BUF_QUEUED : LUME_CAP_BUF_FREE;
            pthread_mutex_unlock(&s->mu);
            return 0;
        }
        uint8_t* dst = (uint8_t*)cb->conv_ptr;
        convert_yuyv_to_nv12((const uint8_t*)cb->mmap_ptr, (size_t)cb->src_stride,
                             dst, dst + (size_t)s->width * (size_t)s->height,
                             s->width, s->height);
        out_fd = cb->conv_fd;
        out_kind = LUME_HANDLE_CPU_SHM;
    }

    seq = ++s->next_seq;
    cb->state = LUME_CAP_BUF_IN_FLIGHT;
    cb->in_flight_seq = seq;
    s->buffers_in_flight++;

    desc.tile_id = s->cfg.tile_id;
    desc.frame_seq = seq;
    desc.capture_ts_us = now_us;
    desc.decode_done_ts_us = now_us;
    desc.width = s->width;
    desc.height = s->height;
    desc.stride[0] = cb->stride[0];
    desc.stride[1] = cb->stride[1];
    desc.offset[0] = cb->offset[0];
    desc.offset[1] = cb->offset[1];
    desc.modifier = 0u;
    desc.format = LUME_FMT_NV12;
    desc.handle_kind = out_kind;
    desc.native_handle = (int64_t)out_fd;
    desc.release_cb = lume_capture_frame_release_cb;
    desc.release_ctx = s;
    desc.media_pts_us = media_pts_us;
    pool = s->pool;
    submit_frame = (pool != NULL && out_fd >= 0);
    pthread_mutex_unlock(&s->mu);

    if (!submit_frame) {
        lume_capture_frame_release_cb(s, seq);
        return 0;
    }

    LumePoolStatus st = lume_frame_pool_submit_direct(pool, &desc);
    if (st != LUME_POOL_OK) {
        pthread_mutex_lock(&s->mu);
        s->frames_dropped_backpressure++;
        if (cb->state == LUME_CAP_BUF_IN_FLIGHT && cb->in_flight_seq == seq) {
            cb->in_flight_seq = 0u;
            if (s->buffers_in_flight > 0u) {
                s->buffers_in_flight--;
            }
            if (s->running && !s->bus_evicted && !s->renegotiating && !s->handles_closed &&
                cb->generation == s->generation && v4l2_qbuf_locked(s, dq_idx) == 0) {
                cb->state = LUME_CAP_BUF_QUEUED;
            } else {
                cb->state = LUME_CAP_BUF_FREE;
            }
        }
        if ((s->bus_evicted || !s->running) && s->buffers_in_flight == 0u) {
            (void)lume_tile_fence_mark_render_released(&s->fence);
        }
        pthread_mutex_unlock(&s->mu);
        return 0;
    }

    pthread_mutex_lock(&s->mu);
    s->frames_submitted++;
    pthread_mutex_unlock(&s->mu);
    return 1;
}

static int v4l2_requeue(LumeCaptureSession* s, uint32_t index) {
    return v4l2_qbuf_locked(s, index);
}

static void v4l2_stop(LumeCaptureSession* s) {
    if (s->video_fd >= 0) {
        uint32_t btype = v4l2_buf_type(s);
        (void)xioctl(s->video_fd, VIDIOC_STREAMOFF, &btype);
    }
}

static void v4l2_close_handles(LumeCaptureSession* s) {
    v4l2_release_buffers_locked(s, false);
    if (s->video_fd >= 0) {
        close(s->video_fd);
        s->video_fd = -1;
        if (s->open_handles > 0u) {
            s->open_handles--;
        }
        s->reclaimed_handles_closed++;
    }
}

#else /* !__linux__ */

int lume_capture_enumerate_devices(LumeCaptureDeviceInfo* out_devices,
                                   size_t max_devices,
                                   size_t* out_count) {
    (void)out_devices;
    (void)max_devices;
    if (!out_count) {
        return -EINVAL;
    }
    *out_count = 0u;
    return 0;
}

static int v4l2_start(LumeCaptureSession* s) {
    (void)s;
    return -ENOTSUP;
}

static int v4l2_poll_once(LumeCaptureSession* s, int timeout_ms) {
    (void)s;
    (void)timeout_ms;
    return -ENOTSUP;
}

static int v4l2_requeue(LumeCaptureSession* s, uint32_t index) {
    (void)s;
    (void)index;
    return -ENOTSUP;
}

static void v4l2_stop(LumeCaptureSession* s) {
    (void)s;
}

static void v4l2_close_handles(LumeCaptureSession* s) {
    (void)s;
}

#endif /* __linux__ */

static const LumeCaptureBackendOps k_v4l2_ops = {
    .start = v4l2_start,
    .poll_once = v4l2_poll_once,
    .requeue_buffer = v4l2_requeue,
    .stop_capture = v4l2_stop,
    .close_handles = v4l2_close_handles,
};

const LumeCaptureBackendOps* lume_capture_v4l2_ops(void) {
    return &k_v4l2_ops;
}
