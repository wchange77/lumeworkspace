/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Renderer-side ingress bridge (Linux): receives decoded frames from one
 * lume-decode-worker over the frame channel (lume_rtc_wire.h) and submits them
 * to that tile's FrameIngress pool (lume_frame_ingress.h).
 *
 * Handle lifetime (Contract 1): each LumeFrameDescriptor.native_handle is an fd
 * owned by the bridge, valid from submit until its release_cb fires. On release
 * the bridge closes it and tells the worker to recycle the decoder buffer.
 * A renderer that imports the fd into Vulkan must dup() it first, because
 * vkAllocateMemory with VkImportMemoryFdInfoKHR takes ownership of the fd it is
 * given. Cache imports by the dma-buf identity (fstat st_ino), not by fd number:
 * fd numbers are recycled every frame.
 *
 * All bridge work is non-blocking: frames rejected by the pool (paused, full,
 * malformed) are released back to the worker at once, and release_cb only
 * closes an fd and queues a 16-byte message. If the worker is not reading, the
 * message waits in a bounded backlog that the receive thread flushes as soon
 * as the socket is writable.
 */

#ifndef LUME_INGRESS_BRIDGE_H
#define LUME_INGRESS_BRIDGE_H

#include <stdint.h>

#include "lume_frame_ingress.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LumeIngressBridge LumeIngressBridge;

typedef struct LumeIngressBridgeStats {
    uint64_t frames_received;   /* well-formed FRAME messages from the worker */
    uint64_t frames_submitted;  /* accepted by the pool */
    uint64_t dropped_full;      /* pool full (every slot held by the GPU) */
    uint64_t dropped_paused;    /* tile hidden */
    uint64_t dropped_invalid;   /* malformed message, bad geometry or missing fd */
    uint64_t releases_sent;     /* RELEASE messages delivered to the worker */
    uint64_t releases_deferred; /* RELEASE hit EAGAIN and went through the backlog */
    uint64_t releases_lost;     /* backlog overflow (worker not reading); expected 0 */
    uint32_t outstanding;       /* fds currently held for frames inside the pool */
    uint32_t worker_eof;        /* 1 once the worker closed the channel */
    /* pool submit time - capture_ts_us: the decode + handoff part of latency */
    uint64_t ready_p50_us;
    uint64_t ready_p99_us;
    uint64_t ready_max_us;
} LumeIngressBridgeStats;

/* Starts the receive thread. On success the bridge owns frame_fd; pool must
 * outlive the bridge. Returns 0 or -errno. */
int lume_ingress_bridge_start(LumeFramePool* pool, uint32_t tile_id, int frame_fd,
                              LumeIngressBridge** out);

/* Stops the receive thread (idempotent) and flushes deferred releases, waiting
 * at most a few hundred ms for a stalled worker. Releases still flow to the
 * worker afterwards, so the pool can be drained or destroyed after this. */
void lume_ingress_bridge_stop(LumeIngressBridge* bridge);

/* Stops the bridge, flushes deferred releases (bounded wait) and frees it.
 * Returns -EBUSY (and frees nothing) while frames from this bridge are still in
 * the pool: destroy or drain the pool first. */
int lume_ingress_bridge_destroy(LumeIngressBridge* bridge);

void lume_ingress_bridge_get_stats(LumeIngressBridge* bridge, LumeIngressBridgeStats* out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_INGRESS_BRIDGE_H */
