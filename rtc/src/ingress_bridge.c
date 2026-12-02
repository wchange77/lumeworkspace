/* SPDX-License-Identifier: GPL-3.0-only */

#define _GNU_SOURCE
#include "lume_ingress_bridge.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "lume_hist.h"
#include "lume_rtc_wire.h"

#define BRIDGE_SLOTS 8u    /* > pool capacity (3) + the frame being submitted */
#define BRIDGE_BACKLOG 64u /* bounded by the worker's outstanding-frame limit */
#define BRIDGE_MAX_DIM 8192u

typedef struct BridgeSlot {
    uint64_t seq;
    int fd;
    bool used;
} BridgeSlot;

struct LumeIngressBridge {
    LumeFramePool* pool;
    uint32_t tile_id;
    int fd;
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
    } else {
        b->st.releases_lost++;
    }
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
    uint64_t bytes_per_sample;
    if (m->format == LUME_FMT_NV12) {
        bytes_per_sample = 1;
    } else if (m->format == LUME_FMT_P010) {
        bytes_per_sample = 2;
    } else {
        return false;
    }
    uint64_t row = (uint64_t)m->width * bytes_per_sample;
    if (m->stride[0] < row || m->stride[1] < row) {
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

        /* shortcut: backlog retried by 2 ms polling; it only fills if the
         * worker stops reading, which the supervisor treats as a hang. */
        struct pollfd p = {b->fd, POLLIN, 0};
        int r = poll(&p, 1, backlog ? 2 : -1);
        if (r < 0 && errno != EINTR) {
            break;
        }
        if (r <= 0) {
            continue;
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
    if (pthread_mutex_init(&b->mu, NULL) != 0) {
        free(b);
        return -ENOMEM;
    }
    int rc = pthread_create(&b->thread, NULL, bridge_main, b);
    if (rc != 0) {
        pthread_mutex_destroy(&b->mu);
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
}

int lume_ingress_bridge_destroy(LumeIngressBridge* b) {
    if (b == NULL) {
        return 0;
    }
    lume_ingress_bridge_stop(b);
    pthread_mutex_lock(&b->mu);
    flush_backlog_locked(b);
    uint32_t outstanding = b->st.outstanding;
    pthread_mutex_unlock(&b->mu);
    if (outstanding != 0) {
        return -EBUSY;
    }
    close(b->fd);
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
