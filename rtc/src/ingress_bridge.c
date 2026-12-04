/* SPDX-License-Identifier: GPL-3.0-only */

#define _GNU_SOURCE
#include "lume_ingress_bridge.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include "lume_hist.h"
#include "lume_rtc_wire.h"

#define BRIDGE_SLOTS 8u    /* > pool capacity (3) + the frame being submitted */
#define BRIDGE_BACKLOG 64u /* bounded by the worker's outstanding-frame limit */
#define BRIDGE_MAX_DIM 8192u
#define BRIDGE_DRAIN_MS 250 /* stop/destroy: how long to wait for a stalled worker */

typedef struct BridgeSlot {
    uint64_t seq;
    int fd;
    bool used;
} BridgeSlot;

struct LumeIngressBridge {
    LumeFramePool* pool;
    uint32_t tile_id;
    int fd;
    int wake_fd; /* eventfd: backlog went 0 -> 1 on a thread other than ours */
    pthread_t thread;
    bool thread_running;
    pthread_mutex_t mu; /* guards everything below */
    BridgeSlot slots[BRIDGE_SLOTS];
    uint64_t backlog[BRIDGE_BACKLOG];
    uint32_t backlog_len;
    LumeIngressBridgeStats st;
    LumeHist ready;
};

static void flush_backlog_locked(LumeIngressBridge* b) {
    uint32_t done = 0;
    while (done < b->backlog_len) {
        LumeWireRelease m;
        lume_wire_hdr(&m.h, LUME_WIRE_RELEASE, b->tile_id, b->backlog[done]);
        int rc = lume_wire_send(b->fd, &m, sizeof m, -1);
        if (rc == -EAGAIN) {
            break;
        }
        if (rc == 0) {
            b->st.releases_sent++;
        }
        done++; /* sent, or the worker is gone (it frees everything on exit) */
    }
    memmove(b->backlog, b->backlog + done, (b->backlog_len - done) * sizeof b->backlog[0]);
    b->backlog_len -= done;
}

static void send_release_locked(LumeIngressBridge* b, uint64_t seq) {
    flush_backlog_locked(b);
    if (b->backlog_len == 0) {
        LumeWireRelease m;
        lume_wire_hdr(&m.h, LUME_WIRE_RELEASE, b->tile_id, seq);
        int rc = lume_wire_send(b->fd, &m, sizeof m, -1);
        if (rc == 0) {
            b->st.releases_sent++;
            return;
        }
        if (rc != -EAGAIN) {
            return; /* worker gone */
        }
    }
    if (b->backlog_len < BRIDGE_BACKLOG) {
        b->backlog[b->backlog_len++] = seq;
        b->st.releases_deferred++;
        if (b->backlog_len == 1) {
            /* The receive thread may be asleep in poll() without POLLOUT. */
            uint64_t one = 1;
            (void)!write(b->wake_fd, &one, sizeof one);
        }
    } else {
        b->st.releases_lost++;
    }
}

/* Bounded blocking flush for stop/destroy, once no receive thread is left to
 * retry. Whatever is still queued afterwards the worker frees on exit. */
static void drain_backlog(LumeIngressBridge* b, int timeout_ms) {
    uint64_t deadline = lume_wire_now_us() + (uint64_t)timeout_ms * 1000u;
    pthread_mutex_lock(&b->mu);
    flush_backlog_locked(b);
    while (b->backlog_len > 0) {
        uint64_t now = lume_wire_now_us();
        if (now >= deadline) {
            break;
        }
        pthread_mutex_unlock(&b->mu);
        struct pollfd p = {b->fd, POLLOUT, 0};
        int r = poll(&p, 1, (int)((deadline - now) / 1000u) + 1);
        pthread_mutex_lock(&b->mu);
        if (r < 0 && errno != EINTR) {
            break;
        }
        flush_backlog_locked(b);
    }
    pthread_mutex_unlock(&b->mu);
}

/* Contract 1 release_cb: runs on whichever thread retires the frame. */
static void bridge_release_cb(void* ctx, uint64_t seq) {
    LumeIngressBridge* b = ctx;
    pthread_mutex_lock(&b->mu);
    for (uint32_t i = 0; i < BRIDGE_SLOTS; ++i) {
        if (b->slots[i].used && b->slots[i].seq == seq) {
            close(b->slots[i].fd);
            b->slots[i].used = false;
            b->st.outstanding--;
            break;
        }
    }
    send_release_locked(b, seq);
    pthread_mutex_unlock(&b->mu);
}

/* Trust boundary: the worker parses untrusted bitstreams, so check that the
 * geometry it reports fits inside the buffer before the GPU samples it. */
static bool frame_ok(const LumeWireFrame* m, uint32_t tile_id, int fd) {
    if (m->h.version != LUME_WIRE_VERSION || m->h.type != LUME_WIRE_FRAME || m->h.tile_id != tile_id) {
        return false;
    }
    if (m->width == 0 || m->height == 0 || m->width > BRIDGE_MAX_DIM || m->height > BRIDGE_MAX_DIM) {
        return false;
    }
    if (m->handle_kind != LUME_HANDLE_DMABUF_FD && m->handle_kind != LUME_HANDLE_CPU_SHM) {
        return false;
    }
    if (m->modifier != 0) {
        return false; /* v0.1 is linear only (DRM_FORMAT_MOD_LINEAR); tiled/AFBC layouts are not described */
    }
    uint64_t bytes_per_sample;
    if (m->format == LUME_FMT_NV12) {
        bytes_per_sample = 1;
    } else if (m->format == LUME_FMT_P010) {
        bytes_per_sample = 2;
    } else {
        return false;
    }
    /* Interleaved CbCr: ceil(width / 2) pairs, so an odd width needs width + 1 samples. */
    uint64_t y_row = (uint64_t)m->width * bytes_per_sample;
    uint64_t uv_row = (((uint64_t)m->width + 1u) / 2u) * 2u * bytes_per_sample;
    if (m->stride[0] < y_row || m->stride[1] < uv_row) {
        return false;
    }
    uint64_t y_end = (uint64_t)m->offset[0] + (uint64_t)m->stride[0] * m->height;
    uint64_t uv_end = (uint64_t)m->offset[1] + (uint64_t)m->stride[1] * ((m->height + 1u) / 2u);
    if (m->offset[1] < y_end && m->offset[0] < uv_end) {
        return false; /* planes overlap */
    }
    off_t size = lseek(fd, 0, SEEK_END); /* dma-buf and memfd both report their size */
    return size >= 0 && (uint64_t)size >= y_end && (uint64_t)size >= uv_end;
}

static void handle_frame(LumeIngressBridge* b, const LumeWireFrame* m, ssize_t n, int fd) {
    bool well_formed = n == (ssize_t)sizeof *m && fd >= 0 && frame_ok(m, b->tile_id, fd);
    bool duplicate = false;
    int slot = -1;

    pthread_mutex_lock(&b->mu);
    if (well_formed) {
        for (uint32_t i = 0; i < BRIDGE_SLOTS; ++i) {
            if (b->slots[i].used && b->slots[i].seq == m->h.seq) {
                duplicate = true;
            } else if (!b->slots[i].used && slot < 0) {
                slot = (int)i;
            }
        }
    }
    if (!well_formed || duplicate || slot < 0) {
        b->st.dropped_invalid++;
        if (fd >= 0) {
            close(fd);
        }
        /* Let the worker recycle the buffer, unless that seq is still live here. */
        if (!duplicate && n >= (ssize_t)sizeof(LumeWireHdr) && m->h.type == LUME_WIRE_FRAME &&
            m->h.tile_id == b->tile_id) {
            send_release_locked(b, m->h.seq);
        }
        pthread_mutex_unlock(&b->mu);
        return;
    }
    b->slots[slot].seq = m->h.seq;
    b->slots[slot].fd = fd;
    b->slots[slot].used = true;
    b->st.outstanding++;
    b->st.frames_received++;
    pthread_mutex_unlock(&b->mu);

    LumeFrameDescriptor d;
    memset(&d, 0, sizeof d);
    d.tile_id = b->tile_id;
    d.frame_seq = m->h.seq;
    d.capture_ts_us = m->capture_ts_us;
    d.decode_done_ts_us = m->decode_done_ts_us;
    d.width = m->width;
    d.height = m->height;
    d.stride[0] = m->stride[0];
    d.stride[1] = m->stride[1];
    d.offset[0] = m->offset[0];
    d.offset[1] = m->offset[1];
    d.modifier = m->modifier;
    d.format = (LumePixelFormat)m->format;
    d.handle_kind = (LumeHandleKind)m->handle_kind;
    d.native_handle = fd;
    d.release_cb = bridge_release_cb;
    d.release_ctx = b;
    d.media_pts_us = m->capture_ts_us;

    /* No bridge lock here: the pool may call bridge_release_cb (supersede). */
    LumePoolStatus s = lume_frame_pool_submit_direct(b->pool, &d);
    uint64_t now = lume_wire_now_us();

    pthread_mutex_lock(&b->mu);
    if (s == LUME_POOL_OK) {
        b->st.frames_submitted++;
        lume_hist_add(&b->ready, now > d.capture_ts_us ? now - d.capture_ts_us : 0);
    } else if (s == LUME_POOL_ERR_FULL) {
        b->st.dropped_full++;
    } else if (s == LUME_POOL_ERR_PAUSED) {
        b->st.dropped_paused++;
    } else {
        b->st.dropped_invalid++;
    }
    pthread_mutex_unlock(&b->mu);
    if (s != LUME_POOL_OK) {
        bridge_release_cb(b, d.frame_seq); /* pool did not take ownership */
    }
}

static void* bridge_main(void* arg) {
    LumeIngressBridge* b = arg;
    for (;;) {
        pthread_mutex_lock(&b->mu);
        flush_backlog_locked(b);
        bool backlog = b->backlog_len > 0;
        pthread_mutex_unlock(&b->mu);

        /* Sleep until a frame arrives, the queued releases can be sent
         * (POLLOUT), or release_cb on another thread queued the first one. */
        struct pollfd p[2] = {{b->fd, (short)(POLLIN | (backlog ? POLLOUT : 0)), 0}, {b->wake_fd, POLLIN, 0}};
        int r = poll(p, 2, -1);
        if (r < 0 && errno != EINTR) {
            break;
        }
        if (r <= 0) {
            continue;
        }
        if (p[1].revents & POLLIN) {
            uint64_t v;
            (void)!read(b->wake_fd, &v, sizeof v);
        }
        if ((p[0].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
            continue; /* only POLLOUT or a wakeup: flush at the top of the loop */
        }
        LumeWireFrame m;
        int fd = -1;
        ssize_t n = lume_wire_recv(b->fd, &m, sizeof m, &fd, MSG_DONTWAIT);
        if (n == -EAGAIN) {
            continue;
        }
        if (n == -EPROTO || n == -EMSGSIZE) {
            pthread_mutex_lock(&b->mu);
            b->st.dropped_invalid++;
            pthread_mutex_unlock(&b->mu);
            continue;
        }
        if (n <= 0) {
            if (fd >= 0) {
                close(fd); /* lume_wire_recv never returns one here; stay safe if that changes */
            }
            pthread_mutex_lock(&b->mu);
            b->st.worker_eof = 1;
            pthread_mutex_unlock(&b->mu);
            break;
        }
        handle_frame(b, &m, n, fd);
    }
    return NULL;
}

int lume_ingress_bridge_start(LumeFramePool* pool, uint32_t tile_id, int frame_fd,
                              LumeIngressBridge** out) {
    if (pool == NULL || frame_fd < 0 || out == NULL) {
        return -EINVAL;
    }
    *out = NULL;
    LumeIngressBridge* b = calloc(1, sizeof *b);
    if (b == NULL) {
        return -ENOMEM;
    }
    b->pool = pool;
    b->tile_id = tile_id;
    b->fd = frame_fd;
    b->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (b->wake_fd < 0) {
        int err = errno;
        free(b);
        return -err;
    }
    if (pthread_mutex_init(&b->mu, NULL) != 0) {
        close(b->wake_fd);
        free(b);
        return -ENOMEM;
    }
    int rc = pthread_create(&b->thread, NULL, bridge_main, b);
    if (rc != 0) {
        pthread_mutex_destroy(&b->mu);
        close(b->wake_fd);
        free(b);
        return -rc;
    }
    b->thread_running = true;
    *out = b;
    return 0;
}

void lume_ingress_bridge_stop(LumeIngressBridge* b) {
    if (b == NULL || !b->thread_running) {
        return;
    }
    shutdown(b->fd, SHUT_RD); /* wakes the receive thread; sending still works */
    pthread_join(b->thread, NULL);
    b->thread_running = false;
    drain_backlog(b, BRIDGE_DRAIN_MS);
}

int lume_ingress_bridge_destroy(LumeIngressBridge* b) {
    if (b == NULL) {
        return 0;
    }
    lume_ingress_bridge_stop(b);
    drain_backlog(b, BRIDGE_DRAIN_MS); /* releases queued by a pool drained after stop */
    pthread_mutex_lock(&b->mu);
    uint32_t outstanding = b->st.outstanding;
    pthread_mutex_unlock(&b->mu);
    if (outstanding != 0) {
        return -EBUSY;
    }
    close(b->fd);
    close(b->wake_fd);
    pthread_mutex_destroy(&b->mu);
    free(b);
    return 0;
}

void lume_ingress_bridge_get_stats(LumeIngressBridge* b, LumeIngressBridgeStats* out) {
    if (b == NULL || out == NULL) {
        return;
    }
    pthread_mutex_lock(&b->mu);
    *out = b->st;
    out->ready_p50_us = lume_hist_pct(&b->ready, 50.0);
    out->ready_p99_us = lume_hist_pct(&b->ready, 99.0);
    out->ready_max_us = b->ready.max_us;
    pthread_mutex_unlock(&b->mu);
}
