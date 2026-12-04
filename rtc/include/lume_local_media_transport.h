/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Same-host secure low-latency media transport under LumeVideoTransport.
 *
 * Linux:  AF_UNIX SOCK_SEQPACKET + SCM_RIGHTS memfd_create() + SO_PEERCRED
 *         same-UID authentication (cred.uid == geteuid()).
 * macOS:  AF_UNIX SOCK_STREAM (fixed-size LumeLocalMediaMsg framing) +
 *         SCM_RIGHTS anonymous unlinked shm fd + getpeereid() same-UID check.
 *
 * Receiver maintains a strictly bounded latest-GOP ring queue: when a slow
 * consumer fills the queue, stale frames are dropped and playback jumps
 * directly to the newest IDR/IRAP (eliminating head-of-line blocking).
 *
 * The legacy LAU1 TCP/UDP receiver (lume_au_receiver.h) remains untouched for
 * backward compatibility and cross-host debugging.
 */

#ifndef LUME_LOCAL_MEDIA_TRANSPORT_H
#define LUME_LOCAL_MEDIA_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lume_tile_qos.h"
#include "lume_video_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_LOCAL_MEDIA_MAGIC 0x4C4D5431u /* "LMT1" */
#define LUME_LOCAL_MEDIA_VERSION 1u
#define LUME_LOCAL_MEDIA_DEFAULT_SLOTS 8u
#define LUME_LOCAL_MEDIA_MIN_SLOTS 2u
#define LUME_LOCAL_MEDIA_MAX_SLOTS 16u
#define LUME_LOCAL_MEDIA_DEFAULT_MAX_AU (1024u * 1024u)
#define LUME_LOCAL_MEDIA_LIMIT_MAX_AU (2u * 1024u * 1024u)
#define LUME_LOCAL_MEDIA_MAX_TOTAL_SHM (16u * 1024u * 1024u)
#define LUME_LOCAL_MEDIA_SLOT_HDR_BYTES 16u

#define LUME_LOCAL_MEDIA_FLAG_KEY (1u << 0)

/* Atomic per-slot seqlock header inside shared memory rings (16 bytes).
 * Writer transitions gen: old_even -> odd (writing) -> new_even (committed).
 * Receiver verifies gen == expected_gen (even) before and after reading payload. */
typedef struct LumeLocalMediaSlotHdr {
    uint64_t gen;
    uint32_t au_len;
    uint32_t reserved;
} LumeLocalMediaSlotHdr;

#ifdef __cplusplus
static_assert(sizeof(LumeLocalMediaSlotHdr) == LUME_LOCAL_MEDIA_SLOT_HDR_BYTES, "LumeLocalMediaSlotHdr layout");
#else
_Static_assert(sizeof(LumeLocalMediaSlotHdr) == LUME_LOCAL_MEDIA_SLOT_HDR_BYTES, "LumeLocalMediaSlotHdr layout");
#endif

typedef enum LumeLocalMediaMsgType {
    LUME_LOCAL_MSG_HELLO = 1,
    LUME_LOCAL_MSG_AUTH_RESULT = 2,
    LUME_LOCAL_MSG_AU = 3,
    LUME_LOCAL_MSG_KEY_REQUEST = 4
} LumeLocalMediaMsgType;

/* Fixed-size same-host wire header (64 bytes, native byte order). */
typedef struct LumeLocalMediaMsg {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint32_t tile_id;
    uint32_t codec;         /* LumeCodec; or reason for KEY_REQUEST */
    uint32_t flags;         /* LUME_LOCAL_MEDIA_FLAG_*; int32_t status in AUTH_RESULT; attempt in KEY_REQUEST */
    uint32_t au_len;        /* AU bytes; or slot_stride in HELLO */
    uint64_t seq;           /* AU seq; or slot_count in HELLO */
    uint64_t capture_ts_us; /* CLOCK_MONOTONIC capture timestamp */
    uint64_t media_pts_us;  /* True media PTS (microseconds) */
    uint64_t shm_offset;    /* Slot offset inside shm fd; or total shm_size in HELLO */
    uint64_t expected_gen;  /* Expected even seqlock generation in slot header (0 = per-AU raw fd) */
} LumeLocalMediaMsg;

#ifdef __cplusplus
static_assert(sizeof(LumeLocalMediaMsg) == 64u, "LumeLocalMediaMsg layout");
#else
_Static_assert(sizeof(LumeLocalMediaMsg) == 64u, "LumeLocalMediaMsg layout");
#endif

/* PTS-preserving sink callback (maps directly to lume_decode_ingress_push_au_pts). */
typedef LumeVideoAuPtsSinkFn LumeLocalMediaAuPtsSinkFn;

typedef struct LumeLocalMediaReceiver LumeLocalMediaReceiver;
typedef struct LumeLocalMediaSender LumeLocalMediaSender;

typedef struct LumeLocalMediaReceiverConfig {
    const char* socket_path; /* required; AF_UNIX path */
    uint32_t tile_id;        /* packets for another tile_id are rejected */
    uint32_t codec;          /* LUME_CODEC_H264, LUME_CODEC_H265, or LUME_CODEC_ANY */
    uint32_t ring_slots;     /* 0 = default (8); clamped/validated in [2, 16] */
    uint32_t max_au_bytes;   /* 0 = default (1 MiB); at most 2 MiB */
    size_t max_queue_bytes;  /* 0 = default (min(ring_slots * max_au, 8 MiB)); <= 16 MiB */
    bool forward_while_hidden; /* false: pause delivery while hidden; true: feed shadow buffer */
} LumeLocalMediaReceiverConfig;

typedef struct LumeLocalMediaReceiverStats {
    uint64_t connections_accepted;
    uint64_t auth_rejected;      /* peer UID != geteuid() */
    uint64_t aus_received;       /* validated AUs read from shm */
    uint64_t aus_delivered;      /* handed to sink */
    uint64_t aus_sink_refused;   /* sink returned != 0 */
    uint64_t aus_hidden;         /* dropped while hidden */
    uint64_t dropped_old_frames;    /* evicted when consumer fell behind or ring lapped */
    uint64_t dropped_lapped_frames; /* seqlock generation mismatch (writer lapped reader) */
    uint64_t gop_jumps;             /* direct jumps to latest IDR on queue overflow */
    uint64_t rejected_malformed; /* bad magic/version/type/truncation/fd errors */
    uint64_t rejected_oversize;  /* au_len == 0 or > max_au_bytes or shm > ceiling */
    uint64_t rejected_bounds;    /* offset + length out of shm bounds */
    uint64_t rejected_mismatch;  /* tile_id or codec mismatch */
    uint64_t key_requests_sent;
    uint32_t queue_depth;
    uint32_t reserved;
} LumeLocalMediaReceiverStats;

typedef struct LumeLocalMediaSenderConfig {
    const char* socket_path; /* required; AF_UNIX path of receiver */
    uint32_t tile_id;
    uint32_t codec;          /* LUME_CODEC_H264 or LUME_CODEC_H265 */
    uint32_t ring_slots;     /* 0 = default (8); in [2, 16] */
    uint32_t slot_bytes;     /* 0 = default (256 KiB); <= LUME_LOCAL_MEDIA_LIMIT_MAX_AU */
} LumeLocalMediaSenderConfig;

typedef struct LumeLocalMediaKeyRequest {
    uint32_t tile_id;
    uint32_t reason;
    uint32_t attempt;
} LumeLocalMediaKeyRequest;

/* ---- Receiver ---- */

int lume_local_media_receiver_create(const LumeLocalMediaReceiverConfig* cfg, LumeLocalMediaReceiver** out);

/* Populates a LumeVideoTransport adapter table backed by rx. */
int lume_local_media_receiver_as_transport(LumeLocalMediaReceiver* rx, LumeVideoTransport* out);

/* Starts receiver I/O and dispatch threads with a LumeVideoAuSinkFn (capture_ts_us only). */
int lume_local_media_receiver_start(LumeLocalMediaReceiver* rx, LumeVideoAuSinkFn sink, void* sink_ctx);

/* Starts receiver I/O and dispatch threads preserving decoupled media_pts_us. */
int lume_local_media_receiver_start_pts(LumeLocalMediaReceiver* rx, LumeLocalMediaAuPtsSinkFn sink, void* sink_ctx);

void lume_local_media_receiver_set_visibility(void* rx, LumeTileVisibility v);
void lume_local_media_receiver_request_idr(void* rx, uint32_t tile_id, uint32_t reason, uint32_t attempt);
void lume_local_media_receiver_get_stats(LumeLocalMediaReceiver* rx, LumeLocalMediaReceiverStats* out);
void lume_local_media_receiver_stop(LumeLocalMediaReceiver* rx);
void lume_local_media_receiver_destroy(LumeLocalMediaReceiver* rx);

/* ---- Sender ---- */

/* Connects to receiver, performs peer-UID auth handshake and registers bounded shm ring.
 * Returns 0 on success, -EACCES if peer UID auth was denied, or another -errno. */
int lume_local_media_sender_connect(const LumeLocalMediaSenderConfig* cfg, LumeLocalMediaSender** out);

/* Writes AU into bounded ring shm slot and notifies receiver. Returns 0 or -errno. */
int lume_local_media_sender_send_au(LumeLocalMediaSender* tx, uint64_t seq, uint64_t capture_ts_us,
                                    uint64_t media_pts_us, const uint8_t* au, size_t len, uint32_t flags);

/* Polls for a key-frame request from the receiver. Returns 1 if received, 0 on timeout, -errno on error. */
int lume_local_media_sender_poll_key_request(LumeLocalMediaSender* tx, LumeLocalMediaKeyRequest* out,
                                             int timeout_ms);

void lume_local_media_sender_close(LumeLocalMediaSender* tx);

#ifdef __cplusplus
}
#endif

#endif /* LUME_LOCAL_MEDIA_TRANSPORT_H */
