/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Miracast video & audio egress bridge:
 *   - Primary video path: D2 same-host SOCK_SEQPACKET + sealed memfd (Linux) /
 *     SOCK_STREAM + shm (macOS), wire-compatible with rtc/include/lume_local_media_transport.h
 *   - Fallback video path: LAU1 TCP 44-byte big-endian framing, wire-compatible
 *     with rtc/include/lume_au_receiver.h
 *   - Audio path: Contract 5 LumeAudioFrame (48 kHz stereo PCM) + "LAF1"
 *     32-byte little-endian local audio wire framing (shared with box/airplay and box/stream)
 *   - Fail-closed consent gate: ZERO video or audio frames leave until approved!
 */

#ifndef LUME_MIRACAST_EGRESS_H
#define LUME_MIRACAST_EGRESS_H

#include "lume_audio_bus.h"
#include "lume_local_media_transport.h"
#include "lume_miracast_mpegts.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_LAU1_WIRE_MAGIC         0x4C415531u /* "LAU1" */
#define LUME_LAU1_WIRE_VERSION       1u
#define LUME_LAU1_WIRE_TYPE_AU       1u
#define LUME_LAU1_WIRE_HEADER_BYTES  44u
#define LUME_LAU1_WIRE_FLAG_KEY      0x01u

/* Contract 5 local audio wire framing ("LAF1", canonical 32-byte little-endian header + payload). */
#define LUME_LAF1_WIRE_MAGIC         0x3146414Cu /* "LAF1" in little-endian ('L','A','F','1') */
#define LUME_LAF1_WIRE_VERSION       1u
#define LUME_LAF1_WIRE_HEADER_BYTES  32u
#define LUME_LAF1_MAX_PAYLOAD_BYTES  (256u * 1024u)

typedef struct LumeLaf1Header {
    uint8_t codec;          /* LumeAudioCodec (1=PCM_F32, 2=PCM_S16, 3=OPUS) */
    uint16_t channels;      /* Must be LUME_AUDIO_CHANNELS (2) */
    uint32_t tile_id;       /* Must be > 0 */
    uint32_t sample_rate_hz;/* Must be LUME_AUDIO_SAMPLE_RATE (48000) */
    uint64_t pts_us;        /* CLOCK_MONOTONIC microseconds (0 = untimed) */
    uint32_t frames;        /* Stereo frame count */
    uint32_t data_bytes;    /* Payload byte count */
} LumeLaf1Header;

typedef enum LumeMiracastVideoTransportKind {
    LUME_MIRACAST_VIDEO_NONE = 0,
    LUME_MIRACAST_VIDEO_D2_LOCAL = 1,
    LUME_MIRACAST_VIDEO_LAU1_TCP = 2
} LumeMiracastVideoTransportKind;

typedef struct LumeMiracastEgressConfig {
    uint32_t tile_id;
    uint32_t stream_id;      /* Used for LAU1 TCP fallback (0 -> default 1) */
    uint32_t codec;          /* LUME_WFD_VIDEO_CODEC_H264 or LUME_WFD_VIDEO_CODEC_H265 */
    const char *d2_unix_path;/* Optional primary D2 AF_UNIX socket path */
    uint32_t d2_ring_slots;  /* 0 -> default 8 */
    uint32_t d2_slot_bytes;  /* 0 -> default 256 KiB */
    const char *lau1_host;   /* Optional LAU1 TCP fallback host (e.g. "127.0.0.1") */
    uint16_t lau1_port;      /* Optional LAU1 TCP fallback port */
    const char *audio_unix_path; /* Optional LAF1 AF_UNIX socket path */
    LumeWfdAudioFrameFn audio_direct_cb; /* Optional direct Contract 5 callback */
    void *audio_direct_ctx;
} LumeMiracastEgressConfig;

typedef struct LumeMiracastEgressStats {
    LumeMiracastVideoTransportKind active_video_transport;
    bool audio_socket_connected;
    bool consent_approved;
    bool hidden_paused;
    uint64_t video_aus_sent;
    uint64_t video_gated_drops;
    uint64_t video_hidden_drops;
    uint64_t video_send_errors;
    uint64_t audio_frames_sent;
    uint64_t audio_gated_drops;
    uint64_t audio_send_errors;
} LumeMiracastEgressStats;

typedef struct LumeMiracastEgress LumeMiracastEgress;

/* Builds a 44-byte big-endian LAU1 header matching rtc/include/lume_au_receiver.h. */
int lume_miracast_build_lau1_header(uint8_t out[LUME_LAU1_WIRE_HEADER_BYTES],
                                    uint32_t tile_id,
                                    uint32_t stream_id,
                                    uint64_t seq,
                                    uint64_t capture_ts_us,
                                    uint8_t codec,
                                    uint8_t flags,
                                    uint32_t au_len);

/* Encodes / decodes a canonical 32-byte little-endian LAF1 Contract 5 local audio wire header. */
int lume_laf1_encode_header(const LumeAudioFrame *frame,
                            uint8_t out[LUME_LAF1_WIRE_HEADER_BYTES]);
int lume_laf1_decode_header(const uint8_t buf[LUME_LAF1_WIRE_HEADER_BYTES],
                            LumeLaf1Header *out);

/* Sends / receives one complete LAF1 frame on a stream socket fd. */
int lume_laf1_send_frame(int fd, const LumeAudioFrame *frame);
int lume_laf1_recv_frame(int fd,
                         LumeLaf1Header *out_hdr,
                         uint8_t *payload_buf,
                         size_t payload_cap);

/* Opens egress (attempts D2 local socket first; falls back to LAU1 TCP if D2 unavailable).
 * Starts fail-closed: consent_approved == false until explicitly approved! */
int lume_miracast_egress_open(const LumeMiracastEgressConfig *cfg,
                              LumeMiracastEgress **out);
void lume_miracast_egress_close(LumeMiracastEgress *eg);

/* Fail-closed consent gate control. Setting approved=false immediately halts delivery. */
void lume_miracast_egress_set_consent(LumeMiracastEgress *eg, bool approved);
bool lume_miracast_egress_is_consented(const LumeMiracastEgress *eg);

/* Visibility pause control (Contract 3 tile.qos visibility == hidden). */
void lume_miracast_egress_set_hidden(LumeMiracastEgress *eg, bool hidden);

/* Pushes one Annex-B AU (returns -EACCES and drops silently when not consented). */
int lume_miracast_egress_push_video(LumeMiracastEgress *eg, const LumeWfdVideoAu *au);

/* Pushes one Contract 5 48 kHz stereo LumeAudioFrame (returns -EACCES when not consented). */
int lume_miracast_egress_push_audio(LumeMiracastEgress *eg, const LumeAudioFrame *frame);

/* Polls D2 socket for a KEY_REQUEST message (returns 1 if received, 0 if none, -errno on error). */
int lume_miracast_egress_poll_key_request(LumeMiracastEgress *eg,
                                          LumeLocalMediaKeyRequest *out,
                                          int timeout_ms);

void lume_miracast_egress_get_stats(const LumeMiracastEgress *eg,
                                    LumeMiracastEgressStats *out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_MIRACAST_EGRESS_H */
