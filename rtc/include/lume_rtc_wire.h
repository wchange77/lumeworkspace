/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * LumeWorkspace rtc/ local IPC wire protocol, v1 (ADR-001, Decision A1).
 *
 * One isolated decode worker process per tile, two AF_UNIX SOCK_SEQPACKET
 * channels per worker:
 *
 *   AU channel     RTC side (MiniRTC export shim, or the self-test feeder)
 *                  <-> lume-decode-worker
 *                    RTC -> worker : LUME_WIRE_AU (one message per AU fragment)
 *                                    LUME_WIRE_CTRL (pause / resume / stats)
 *                    worker -> RTC : LUME_WIRE_IDR_REQUEST (forward as RTCP PLI)
 *                                    LUME_WIRE_STATS (reply to LUME_CTRL_STATS)
 *
 *   Frame channel  lume-decode-worker <-> ingress bridge (renderer process)
 *                    worker -> bridge : LUME_WIRE_FRAME + exactly one SCM_RIGHTS fd
 *                    bridge -> worker : LUME_WIRE_RELEASE
 *
 * Both peers run on the same host and are built from this header, so messages
 * use native byte order and layout (pinned by the static asserts below).
 * SEQPACKET keeps every message atomic. Senders on latency-critical threads
 * use MSG_DONTWAIT and treat EAGAIN as a dropped message; they never block.
 *
 * Loss model: AU seq is contiguous and strictly increasing per tile; a
 * repeated or backwards seq is rejected as malformed. Any gap (an AU dropped or
 * truncated anywhere) makes the worker discard AUs until the next IRAP/IDR
 * access unit and send LUME_WIRE_IDR_REQUEST, repeated every
 * LUME_WIRE_IDR_RETRY_MS for LUME_WIRE_IDR_FAST_ATTEMPTS attempts and every
 * LUME_WIRE_IDR_SLOW_RETRY_MS after that until a key AU arrives.
 *
 * The protocol is fully specified by this header and ADR-001, so a worker for
 * another SoC can be written out of tree as a separate program.
 */

#ifndef LUME_RTC_WIRE_H
#define LUME_RTC_WIRE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_WIRE_VERSION 1u
#define LUME_WIRE_MAX_FRAG 131072u            /* AU payload bytes per message */
#define LUME_WIRE_MAX_AU (8u * 1024u * 1024u) /* larger AUs are rejected */
#define LUME_WIRE_IDR_RETRY_MS 60u
#define LUME_WIRE_IDR_FAST_ATTEMPTS 3u
#define LUME_WIRE_IDR_SLOW_RETRY_MS 1000u

typedef enum LumeCodec { LUME_CODEC_H264 = 1, LUME_CODEC_H265 = 2 } LumeCodec;
/* Receiver/tile config only (never valid on the wire): accept H.264 or H.265 from LAU1. */
#define LUME_CODEC_ANY 0xFFu

typedef enum LumeWireType {
    LUME_WIRE_AU = 1,
    LUME_WIRE_CTRL = 2,
    LUME_WIRE_IDR_REQUEST = 3,
    LUME_WIRE_STATS = 4,
    LUME_WIRE_FRAME = 5,
    LUME_WIRE_RELEASE = 6
} LumeWireType;

typedef struct LumeWireHdr {
    uint16_t version; /* LUME_WIRE_VERSION */
    uint16_t type;    /* LumeWireType */
    uint32_t tile_id;
    uint64_t seq;     /* AU seq; also the frame_seq of the frame decoded from it */
} LumeWireHdr;

#define LUME_AU_FLAG_FIRST 1u /* first fragment of an AU */
#define LUME_AU_FLAG_LAST 2u  /* last fragment of an AU */

typedef struct LumeWireAu {
    LumeWireHdr h;
    uint64_t capture_ts_us; /* CLOCK_MONOTONIC on this host */
    uint32_t codec;         /* LumeCodec */
    uint32_t flags;         /* LUME_AU_FLAG_* */
    uint32_t au_len;        /* total AU bytes */
    uint32_t frag_off;      /* offset of this fragment's payload within the AU */
    /* followed by min(au_len - frag_off, LUME_WIRE_MAX_FRAG) Annex-B bytes */
} LumeWireAu;

typedef enum LumeCtrlCmd {
    LUME_CTRL_PAUSE = 1,  /* tile hidden: the RTC side sends no AUs until RESUME */
    LUME_CTRL_RESUME = 2, /* tile visible again: worker gates to the next IDR */
    LUME_CTRL_STATS = 3   /* worker replies with LUME_WIRE_STATS */
} LumeCtrlCmd;

typedef struct LumeWireCtrl {
    LumeWireHdr h;
    uint32_t cmd; /* LumeCtrlCmd */
    uint32_t arg; /* RESUME: 2 = focus, 1 or 0 = peripheral (Contract 3 visibility); else 0 */
} LumeWireCtrl;

typedef enum LumeIdrReason {
    LUME_IDR_START = 1,
    LUME_IDR_RESUME = 2,
    LUME_IDR_GAP = 3,
    LUME_IDR_DECODE_ERROR = 4
} LumeIdrReason;

typedef struct LumeWireIdrRequest {
    LumeWireHdr h;
    uint32_t reason;  /* LumeIdrReason */
    uint32_t attempt; /* 1-based retry counter for this outage */
} LumeWireIdrRequest;

typedef struct LumeWireStats {
    LumeWireHdr h;
    char backend[16];          /* "rkmpp"; "null" only in tests */
    uint64_t aus_decoded;      /* AUs handed to the decoder */
    uint64_t aus_gated;        /* dropped while waiting for an IDR after loss/resume */
    uint64_t aus_while_paused; /* AUs that arrived between PAUSE and RESUME (must be 0) */
    uint64_t aus_malformed;    /* bad or incomplete fragments, repeated or backwards seq */
    uint64_t frames_sent;
    uint64_t frames_dropped;   /* decoded but not forwarded (paused, stale, backpressure) */
    uint64_t decode_errors;
    uint64_t idr_requests;
    uint32_t outstanding;      /* frames sent to the bridge and not yet released */
    uint32_t paused;
} LumeWireStats;

typedef struct LumeWireFrame {
    LumeWireHdr h;
    uint64_t capture_ts_us;
    uint64_t decode_done_ts_us;
    uint64_t modifier;   /* DRM format modifier, 0 = linear */
    uint32_t width;
    uint32_t height;
    uint32_t stride[2];
    uint32_t offset[2];
    uint32_t format;      /* LumePixelFormat */
    uint32_t handle_kind; /* LumeHandleKind: DMABUF_FD (production) or CPU_SHM (tests) */
} LumeWireFrame;

typedef struct LumeWireRelease {
    LumeWireHdr h; /* seq = frame_seq being released */
} LumeWireRelease;

#ifdef __cplusplus
#define LUME_WIRE_ASSERT(c, m) static_assert(c, m)
#else
#define LUME_WIRE_ASSERT(c, m) _Static_assert(c, m)
#endif
LUME_WIRE_ASSERT(sizeof(LumeWireHdr) == 16, "LumeWireHdr layout");
LUME_WIRE_ASSERT(sizeof(LumeWireAu) == 40, "LumeWireAu layout");
LUME_WIRE_ASSERT(sizeof(LumeWireCtrl) == 24, "LumeWireCtrl layout");
LUME_WIRE_ASSERT(sizeof(LumeWireIdrRequest) == 24, "LumeWireIdrRequest layout");
LUME_WIRE_ASSERT(sizeof(LumeWireStats) == 104, "LumeWireStats layout");
LUME_WIRE_ASSERT(sizeof(LumeWireFrame) == 72, "LumeWireFrame layout");
LUME_WIRE_ASSERT(sizeof(LumeWireRelease) == 16, "LumeWireRelease layout");

static inline void lume_wire_hdr(LumeWireHdr* h, uint16_t type, uint32_t tile_id, uint64_t seq) {
    h->version = (uint16_t)LUME_WIRE_VERSION;
    h->type = type;
    h->tile_id = tile_id;
    h->seq = seq;
}

/* ---- Linux helpers (src/wire.c) ------------------------------------------ */

/* CLOCK_MONOTONIC in microseconds; the clock of every *_ts_us field. */
uint64_t lume_wire_now_us(void);

/* Connected SEQPACKET pair (CLOEXEC, enlarged send buffers). 0 or -errno. */
int lume_wire_socketpair(int fds[2]);

/* Non-blocking send of one message, optionally passing one fd (pass_fd < 0:
 * none). 0, or -errno; -EAGAIN means the message was not queued. */
int lume_wire_send(int fd, const void* msg, size_t len, int pass_fd);

/* Non-blocking send of one AU as 1..n LUME_WIRE_AU fragments.
 * 0 = fully queued. -EAGAIN = dropped, possibly after some fragments went out;
 * the worker sees a seq gap and requests an IDR. Other -errno = channel broken. */
int lume_wire_send_au(int fd, uint32_t tile_id, uint64_t seq, uint64_t capture_ts_us,
                      uint32_t codec, const uint8_t* au, size_t len);

/* Receives one message. Returns its length (0 = peer closed) or -errno.
 * With out_fd != NULL a single passed fd is returned in *out_fd (else -1).
 * Unexpected, surplus or truncated fds are closed and -EPROTO is returned;
 * a message larger than cap returns -EMSGSIZE. */
ssize_t lume_wire_recv(int fd, void* buf, size_t cap, int* out_fd, int flags);

#ifdef __cplusplus
}
#endif

#endif /* LUME_RTC_WIRE_H */
