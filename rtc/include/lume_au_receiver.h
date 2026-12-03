/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Network Annex-B access-unit receiver ("LAU1"): bring-up transport for one
 * tile before MiniRTC is wired in (ADR-001 rev 5). Portable C11 + POSIX
 * sockets, no dependencies.
 *
 * A sender (tools/lume-au-send, or anything that speaks the format below)
 * sends complete Annex-B access units over UDP (fragmented) or TCP (one
 * message per AU). The receiver reassembles them, drops what is late, lost or
 * malformed, and hands each complete AU to a sink, normally
 * lume_decode_ingress_push_au(). Key-frame requests from the tile's QoS
 * controller go back to the sender on the same socket.
 *
 * Not a production transport: no authentication, encryption or congestion
 * control. It binds to loopback unless given another address (with adb:
 * `adb forward tcp:PORT tcp:PORT`, then TCP to 127.0.0.1). Only for trusted
 * networks; MiniRTC is the product path.
 *
 * Wire format, every packet (big-endian, 44-byte header, then the payload):
 *
 *   off size field
 *    0   4   magic          0x4C415531 "LAU1"
 *    4   1   version        1
 *    5   1   type           1 = AU (or one fragment of it), 2 = key-frame request
 *    6   1   codec          1 = H.264, 2 = H.265 (0 in a key-frame request)
 *    7   1   flags          bit 0: the sender says the AU is an IRAP (a hint;
 *                           the ingress reads the NAL types itself); other
 *                           bits reserved, must be 0
 *    8   4   tile_id
 *   12   4   stream_id      chosen by the sender per stream; a new value
 *                           means the sender restarted (see Streams)
 *   16   8   seq            AU number, +1 per AU within a stream
 *   24   8   capture_ts_us  sender clock (carried for tracing; see below)
 *   32   4   au_len         AU size (key-frame request: 8, the payload size)
 *   36   2   frag_index     0-based
 *   38   2   frag_count     >= 1; TCP: always 1
 *   40   2   frag_size      payload bytes in every fragment except the last
 *                           (0 when frag_count == 1)
 *   42   2   reserved       0
 *
 *   Fragment i carries AU bytes [i * frag_size, min((i + 1) * frag_size, au_len)).
 *   A key-frame request's payload is reason (u32, LumeQosIdrReason) and
 *   attempt (u32); its seq is the sender's seq of the last AU delivered.
 *
 * UDP: one fragment per datagram, at most LUME_AU_MAX_DATAGRAM bytes. Requests
 * go to the endpoint of the accepted stream. TCP: one connection at a time;
 * a malformed or oversize header closes the connection, since the stream
 * cannot be resynchronised.
 *
 * Sequencing: UDP holds a complete future AU briefly to allow a missing
 * predecessor to arrive. The three-slot window expires at its adaptive
 * deadline or under pressure. After that, late AUs are refused. The sink uses
 * sender's numbers: delivered seqs are the receiver's own, dense from 1
 * (+1 for the next AU of the stream, +2 after any gap or a new stream, so
 * the ingress gates to the next IRAP). A sender seq that jumps or wraps
 * therefore cannot push the decoder's timestamps out of range.
 *
 * Streams: another stream_id or UDP endpoint takes over once the current one has been
 * silent for 500 ms, or at once on a new TCP connection. A stray packet
 * cannot interrupt a live stream; it is counted as rejected_mismatch.
 *
 * Timestamps: the sink gets this device's CLOCK_MONOTONIC time at which the
 * AU completed. The ingress's ready figure includes any time held for reordering.
 */

#ifndef LUME_AU_RECEIVER_H
#define LUME_AU_RECEIVER_H

#include <stddef.h>
#include <stdint.h>

#include "lume_video_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_AU_MAGIC 0x4C415531u
#define LUME_AU_VERSION 1u
#define LUME_AU_HEADER_BYTES 44u
/* Largest UDP payload that fits a 1500-byte Ethernet MTU without IP fragmentation. */
#define LUME_AU_MAX_DATAGRAM 1472u
#define LUME_AU_DEFAULT_FRAG 1200u /* sender default: room for tunnels and VPNs */
#define LUME_AU_DEFAULT_MAX_AU (1024u * 1024u)
#define LUME_AU_LIMIT_MAX_AU (2u * 1024u * 1024u) /* the decoder's max-input-size */

typedef enum LumeAuPacketType {
    LUME_AU_PKT_AU = 1,
    LUME_AU_PKT_KEY_REQUEST = 2
} LumeAuPacketType;

typedef enum LumeAuTransport {
    LUME_AU_TRANSPORT_NONE = 0,
    LUME_AU_TRANSPORT_UDP = 1,
    LUME_AU_TRANSPORT_TCP = 2
} LumeAuTransport;

#define LUME_AU_FLAG_KEY 0x01u

typedef struct LumeAuHeader {
    uint8_t type;
    uint8_t codec;
    uint8_t flags;
    uint32_t tile_id;
    uint32_t stream_id;
    uint64_t seq;
    uint64_t capture_ts_us;
    uint32_t au_len;
    uint16_t frag_index;
    uint16_t frag_count;
    uint16_t frag_size;
} LumeAuHeader;

void lume_au_header_encode(const LumeAuHeader* h, uint8_t out[LUME_AU_HEADER_BYTES]);

/* Parses and validates a header: 0, or -EBADMSG (bad magic, version, type or
 * field combination). Does not check au_len against a size limit. */
int lume_au_header_decode(const uint8_t* buf, size_t len, LumeAuHeader* out);

/* Payload bytes of fragment h->frag_index of a valid header. */
uint32_t lume_au_fragment_len(const LumeAuHeader* h);

/* Sender side: sends one AU on a connected UDP or TCP socket (fragments of at
 * most frag_size bytes on UDP; frag_size 0 = LUME_AU_DEFAULT_FRAG). h supplies
 * tile_id, stream_id, seq, capture_ts_us, codec and flags; the rest is set
 * here. Returns 0 or -errno. */
int lume_au_send(int fd, LumeAuTransport transport, const LumeAuHeader* h, const uint8_t* au, size_t len,
                 uint32_t frag_size);

typedef struct LumeAuKeyRequest {
    uint32_t tile_id;
    uint32_t stream_id;
    uint64_t last_seq; /* sender's seq of the last AU the receiver delivered */
    uint32_t reason;   /* LumeQosIdrReason */
    uint32_t attempt;
} LumeAuKeyRequest;

/* Sender side: parses one key-frame request packet. 0 or -EBADMSG. */
int lume_au_parse_key_request(const uint8_t* buf, size_t len, LumeAuKeyRequest* out);

/* ---- receiver ------------------------------------------------------------------ */

typedef struct LumeAuReceiver LumeAuReceiver;

/* Gets each complete AU; normally lume_decode_ingress_push_au() with ctx = the
 * ingress (lume_rtc_android.h wires it). Returns 0 when decoded, > 0 refused
 * by policy, < 0 decoder error (counted, not acted on: the ingress gates). */
typedef LumeVideoAuSinkFn LumeAuSinkFn;

typedef struct LumeAuReceiverConfig {
    LumeAuTransport transport; /* UDP or TCP */
    const char* bind_addr;     /* numeric IPv4/IPv6; NULL = "127.0.0.1" */
    uint16_t port;             /* 0 = any free port (see lume_au_receiver_port) */
    uint32_t tile_id;          /* packets for another tile are rejected */
    uint32_t codec;            /* LUME_CODEC_H264 / LUME_CODEC_H265; others rejected */
    uint32_t max_au;           /* 0 = LUME_AU_DEFAULT_MAX_AU; at most LUME_AU_LIMIT_MAX_AU */
} LumeAuReceiverConfig;

typedef struct LumeAuReceiverStats {
    uint64_t packets;            /* datagrams (UDP) or messages (TCP) received */
    uint64_t bytes;
    uint64_t aus_delivered;      /* complete AUs handed to the sink */
    uint64_t aus_sink_refused;   /* of those, the sink returned != 0 */
    uint64_t aus_incomplete;     /* abandoned: evicted, overtaken or cut off */
    uint64_t late_packets;       /* for an AU at or below the last delivered seq */
    uint64_t duplicate_packets;
    uint64_t rejected_malformed; /* bad header or fragment geometry */
    uint64_t rejected_oversize;  /* datagram > LUME_AU_MAX_DATAGRAM or au_len > max_au */
    uint64_t rejected_mismatch;  /* other tile or codec, or another stream while the current one is live */
    uint64_t streams;            /* distinct stream_ids seen */
    uint64_t connections;        /* TCP connections accepted */
    uint64_t key_requests;       /* asked for by the ingress */
    uint64_t key_requests_sent;  /* reached the socket (one per request; the latest wins) */
} LumeAuReceiverStats;

typedef struct LumeAuPacingStats {
    uint64_t interval_us;       /* EWMA of local AU completion intervals */
    uint64_t jitter_us;         /* EWMA of absolute variation in transit time */
    uint64_t target_wait_us;    /* current UDP gap hold budget */
    uint64_t wait_max_us;       /* longest measured completed AU hold */
    uint64_t reordered_aus;     /* future AUs released after their predecessor arrived */
    uint64_t expired_gaps;      /* gap skips after timer or window pressure */
    uint64_t packets_hidden;    /* unsolicited media discarded while paused */
} LumeAuPacingStats;

/* Opens and binds the socket (so the port is known before start). Returns 0,
 * -EINVAL, -EADDRINUSE or another -errno. */
int lume_au_receiver_create(const LumeAuReceiverConfig* cfg, LumeAuReceiver** out);

/* Bound port (useful with port 0). */
uint16_t lume_au_receiver_port(const LumeAuReceiver* rx);

/* Starts the receive thread; sink is called on it, one AU at a time.
 * shortcut: receive and decode share this thread; the socket buffer (1 MiB
 * requested) absorbs the decoder's input wait (<= ~4 ms). Split it into a
 * network thread and a queue if on-box runs show socket drops. */
int lume_au_receiver_start(LumeAuReceiver* rx, LumeAuSinkFn sink, void* sink_ctx);

/* LumeIdrRequestFn (lume_decode_ingress.h): pass it with ctx = rx. Never
 * blocks; the receive thread sends the request as soon as a peer is known.
 * Safe from any thread until lume_au_receiver_destroy. */
void lume_au_receiver_request_idr(void* rx, uint32_t tile_id, uint32_t reason, uint32_t attempt);

void lume_au_receiver_get_stats(LumeAuReceiver* rx, LumeAuReceiverStats* out);
void lume_au_receiver_get_pacing_stats(LumeAuReceiver* rx, LumeAuPacingStats* out);

/* LumeVideoTransport.set_visibility. Hidden clears reassembly and feedback
 * and discards unsolicited media while the socket stays available. */
void lume_au_receiver_set_visibility(void* rx, LumeTileVisibility v);

/* Stops the receive thread (idempotent): the sink is not called after this. */
void lume_au_receiver_stop(LumeAuReceiver* rx);

/* Stops, closes the sockets and frees. NULL is a no-op. */
void lume_au_receiver_destroy(LumeAuReceiver* rx);

#ifdef __cplusplus
}
#endif

#endif /* LUME_AU_RECEIVER_H */
