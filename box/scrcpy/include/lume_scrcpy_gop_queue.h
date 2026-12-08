/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Bounded non-blocking latest-GOP local LAU1 delivery queue and Unix domain
 * SOCK_SEQPACKET / non-blocking TCP transport helpers (PR #92 §4.4 anti-HOL).
 *
 * Guarantees that downstream decode backpressure never stalls the scrcpy
 * video reader and never accumulates stale frames: under congestion, unsent
 * P-frames of the stale GOP are dropped and delivery jumps directly to the
 * next IDR/IRAP keyframe with cached parameter sets prepended.
 */

#ifndef LUME_SCRCPY_GOP_QUEUE_H
#define LUME_SCRCPY_GOP_QUEUE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lume_scrcpy_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_SCRCPY_GOP_QUEUE_DEFAULT_MAX_FRAMES 64u
#define LUME_SCRCPY_GOP_QUEUE_DEFAULT_MAX_BYTES (2u * 1024u * 1024u)

typedef enum LumeLau1SocketKind {
    LUME_LAU1_SOCK_TCP = 1,
    LUME_LAU1_SOCK_UNIX_SEQPACKET = 2
} LumeLau1SocketKind;

typedef struct LumeLau1GopSlot {
    uint8_t *data;
    size_t len;
    size_t sent_offset;
    uint64_t seq;
    bool is_irap;
} LumeLau1GopSlot;

typedef struct LumeLau1GopQueue {
    LumeLau1GopSlot *slots;
    size_t head;
    size_t count;
    size_t max_frames;
    size_t total_bytes;
    size_t max_bytes;
    bool awaiting_irap;
    uint64_t enqueued_frames;
    uint64_t flushed_frames;
    uint64_t dropped_frames;
    uint64_t gop_resets;
    uint64_t eagain_events;
} LumeLau1GopQueue;

int lume_lau1_gop_queue_init(LumeLau1GopQueue *q, size_t max_frames, size_t max_bytes);
void lume_lau1_gop_queue_clear(LumeLau1GopQueue *q);
/* Drop frames that have not started sending without corrupting TCP framing. */
void lume_lau1_gop_queue_pause(LumeLau1GopQueue *q);
void lume_lau1_gop_queue_destroy(LumeLau1GopQueue *q);

bool lume_lau1_gop_queue_is_empty(const LumeLau1GopQueue *q);

/* Enqueues a complete LAU1 packet (44-byte header + payload) under latest-GOP
 * anti-HOL policy. Returns:
 *   1 -> enqueued
 *   0 -> dropped due to congestion / awaiting next IRAP (never blocks)
 *  <0 -> -EINVAL / -EMSGSIZE / -ENOMEM
 */
int lume_lau1_gop_queue_push(LumeLau1GopQueue *q,
                             const uint8_t *frame,
                             size_t frame_len,
                             bool is_irap,
                             uint64_t seq);

/* Bridges one scrcpy packet directly into the latest-GOP queue:
 *   - CONFIG packets always refresh bridge->config_buf (returns 0)
 *   - Orphan non-IRAP packets while q->awaiting_irap drop without allocation (returns 0)
 *   - Valid frames are encapsulated into LAU1 and pushed via latest-GOP policy
 * Returns 1 if enqueued, 0 if cached/dropped, or -errno. */
int lume_scrcpy_lau1_bridge_enqueue(LumeScrcpyLau1Bridge *bridge,
                                    LumeLau1GopQueue *q,
                                    const LumeScrcpyPacketHeader *pkt,
                                    const uint8_t *payload);

/* Flushes queued LAU1 frames to a non-blocking TCP or Unix SOCK_SEQPACKET fd.
 * Never blocks: on EAGAIN/EWOULDBLOCK drops unsent stale frames behind any
 * in-progress TCP write, sets awaiting_irap=true, and returns 0.
 * Returns 0 on progress/backpressure, or -errno on fatal socket error/disconnect. */
int lume_lau1_gop_queue_flush_nb(LumeLau1GopQueue *q, int fd, LumeLau1SocketKind kind);

/* Connects a non-blocking Unix domain SOCK_SEQPACKET socket to path (Linux).
 * Returns 0 (with *out_fd >= 0), -EPROTONOSUPPORT if unsupported on host OS,
 * or another -errno on failure. */
int lume_scrcpy_unix_seqpacket_connect(const char *path, int *out_fd);

#ifdef __cplusplus
}
#endif

#endif /* LUME_SCRCPY_GOP_QUEUE_H */
