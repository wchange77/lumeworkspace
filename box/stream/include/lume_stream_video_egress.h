/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Dual-mode video egress for box/stream:
 *   1. Primary D2 same-host SOCK_SEQPACKET + memfd bounded latest-GOP backplane
 *      (wire-exact with rtc/include/lume_local_media_transport.h).
 *   2. Fallback LAU1 TCP 44-byte big-endian header framing (rtc/include/lume_au_receiver.h).
 */
#ifndef LUME_STREAM_VIDEO_EGRESS_H
#define LUME_STREAM_VIDEO_EGRESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lume_local_media_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_STREAM_LAU1_MAGIC            0x4C415531u
#define LUME_STREAM_LAU1_VERSION          1u
#define LUME_STREAM_LAU1_TYPE_AU          1u
#define LUME_STREAM_LAU1_TYPE_KEY_REQUEST 2u
#define LUME_STREAM_LAU1_HEADER_BYTES     44u
#define LUME_STREAM_LAU1_KEY_REQ_BYTES    52u
#define LUME_STREAM_LAU1_FLAG_KEY         0x01u

typedef enum LumeVideoEgressMode {
    LUME_VIDEO_EGRESS_LOCAL_SHM = 1, /* D2 AF_UNIX SOCK_SEQPACKET+memfd (macOS SOCK_STREAM+shm) */
    LUME_VIDEO_EGRESS_LAU1_TCP  = 2  /* Legacy 44-byte big-endian LAU1 over TCP */
} LumeVideoEgressMode;

typedef struct LumeVideoEgressConfig {
    LumeVideoEgressMode mode;
    const char *unix_socket_path; /* required for LOCAL_SHM */
    const char *tcp_host;         /* required for LAU1_TCP (NULL defaults to "127.0.0.1") */
    uint16_t tcp_port;            /* required for LAU1_TCP */
    uint32_t tile_id;
    uint32_t stream_id;           /* non-zero stream identifier for LAU1 */
    uint32_t codec;               /* LUME_CODEC_H264 (1) or LUME_CODEC_H265 (2) */
    uint32_t ring_slots;          /* 0 = default (8) */
    uint32_t slot_bytes;          /* 0 = default (256 KiB) */
} LumeVideoEgressConfig;

typedef struct LumeVideoKeyRequest {
    uint32_t tile_id;
    uint32_t reason;
    uint32_t attempt;
} LumeVideoKeyRequest;

typedef struct LumeVideoEgressStats {
    uint64_t aus_sent;
    uint64_t keyframes_sent;
    uint64_t bytes_sent;
    uint64_t key_requests_received;
    uint64_t send_errors;
} LumeVideoEgressStats;

typedef struct LumeVideoEgress LumeVideoEgress;

int lume_stream_video_egress_open(const LumeVideoEgressConfig *cfg, LumeVideoEgress **out);

/* Sends one complete Annex-B AU with decoupled CLOCK_MONOTONIC capture_ts_us & media_pts_us. */
int lume_stream_video_egress_send_au(LumeVideoEgress *eg,
                                     uint64_t seq,
                                     uint64_t capture_ts_us,
                                     uint64_t media_pts_us,
                                     const uint8_t *au,
                                     size_t au_len,
                                     bool is_key);

/* Polls for an IDR key-frame request from rtc/. Returns 1 if received, 0 if none, -errno on error. */
int lume_stream_video_egress_poll_key_request(LumeVideoEgress *eg,
                                              LumeVideoKeyRequest *out,
                                              int timeout_ms);

void lume_stream_video_egress_get_stats(const LumeVideoEgress *eg, LumeVideoEgressStats *out);
void lume_stream_video_egress_close(LumeVideoEgress *eg);

/* Pure LAU1 header encoder/decoder helpers (44-byte big-endian wire format). */
int lume_stream_lau1_encode_header(uint8_t out[LUME_STREAM_LAU1_HEADER_BYTES],
                                   uint32_t tile_id,
                                   uint32_t stream_id,
                                   uint64_t seq,
                                   uint64_t capture_ts_us,
                                   uint8_t codec,
                                   uint8_t flags,
                                   uint32_t au_len);

int lume_stream_lau1_parse_key_request(const uint8_t buf[LUME_STREAM_LAU1_KEY_REQ_BYTES],
                                       LumeVideoKeyRequest *out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_STREAM_VIDEO_EGRESS_H */
