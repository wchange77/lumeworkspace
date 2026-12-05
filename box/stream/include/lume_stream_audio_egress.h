/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Contract 5 LumeAudioFrame (48 kHz stereo PCM_S16 / PCM_F32 with CLOCK_MONOTONIC pts_us),
 * "LAF1" 32-byte local socket packet framing, and direct LumeAudioBus push helper.
 */
#ifndef LUME_STREAM_AUDIO_EGRESS_H
#define LUME_STREAM_AUDIO_EGRESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lume_audio_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_LAF1_MAGIC              0x3146414Cu /* "LAF1" little-endian */
#define LUME_LAF1_VERSION            1u
#define LUME_LAF1_HEADER_BYTES       32u
#define LUME_LAF1_MAX_PAYLOAD_BYTES  (64u * 1024u)

/* Fixed 32-byte "LAF1" local audio packet wire header (little-endian). */
typedef struct LumeLaf1Header {
    uint32_t magic;          /* 0x3146414C ("LAF1") */
    uint16_t version;        /* 1 */
    uint8_t  codec;          /* LumeAudioCodec */
    uint8_t  channels;       /* LUME_AUDIO_CHANNELS (2) */
    uint32_t sample_rate_hz; /* LUME_AUDIO_SAMPLE_RATE (48000) */
    uint32_t tile_id;        /* > 0 */
    uint32_t frames;         /* stereo sample frames */
    uint32_t data_bytes;     /* payload bytes following header */
    uint64_t pts_us;         /* CLOCK_MONOTONIC microseconds (0 = untimed) */
} LumeLaf1Header;

#ifdef __cplusplus
static_assert(sizeof(LumeLaf1Header) == LUME_LAF1_HEADER_BYTES, "LumeLaf1Header must be 32 bytes");
#else
_Static_assert(sizeof(LumeLaf1Header) == LUME_LAF1_HEADER_BYTES, "LumeLaf1Header must be 32 bytes");
#endif

/* Drift-free 48 kHz CLOCK_MONOTONIC PTS accumulator. */
typedef struct LumeStreamAudioClock {
    uint64_t base_pts_us;
    uint64_t total_frames;
    bool anchored;
} LumeStreamAudioClock;

void lume_stream_audio_clock_reset(LumeStreamAudioClock *clk);
uint64_t lume_stream_audio_clock_next_pts_us(LumeStreamAudioClock *clk,
                                             uint64_t now_monotonic_us,
                                             uint32_t frames);

/* Builds and strictly validates a Contract 5 48 kHz stereo PCM LumeAudioFrame. */
int lume_stream_audio_build_frame(uint32_t tile_id,
                                  LumeAudioCodec codec,
                                  uint64_t pts_us,
                                  const void *pcm_data,
                                  size_t pcm_bytes,
                                  uint32_t frames,
                                  LumeAudioFrame *out);

/* Encodes/decodes the 32-byte little-endian "LAF1" local socket header. */
int lume_laf1_encode_header(const LumeAudioFrame *frame, uint8_t out[LUME_LAF1_HEADER_BYTES]);
int lume_laf1_decode_header(const uint8_t buf[LUME_LAF1_HEADER_BYTES], LumeLaf1Header *out);

/* Sends/receives a complete LAF1 audio packet over a local AF_UNIX socket. */
int lume_stream_audio_send_laf1(int fd, const LumeAudioFrame *frame);
int lume_stream_audio_recv_laf1(int fd,
                                LumeLaf1Header *hdr_out,
                                uint8_t *payload_buf,
                                size_t payload_cap);

/* Direct Contract 5 LumeAudioBus push helper (wraps lume_audio_bus_push_contract_frame). */
int lume_stream_audio_push_to_bus(LumeAudioBus *bus,
                                  const LumeAudioFrame *frame,
                                  size_t *frames_written_out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_STREAM_AUDIO_EGRESS_H */
