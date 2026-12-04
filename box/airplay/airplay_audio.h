/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * AirPlay RAOP Audio decoder, 48 kHz phase-continuous resampler, and
 * Contract 5 ("LAF1" -> LumeAudioFrame) bridge for LumeBox.
 *
 * Supports:
 *   - ct = 1: PCM S16 stereo (big-endian L16 default or little-endian)
 *   - ct = 2: Clean-room spec-based C11 ALAC decoder (uncompressed + stereo/mono 16-bit LPC/Rice)
 *   - ct = 4: AAC-LC & ct = 8: AAC-ELD via pluggable runtime dlopen backend
 *             (libmediandk.so AMediaCodec on Android API 28+, libavcodec.so on Linux,
 *             or injectable callback for deterministic unit tests; zero static codec links)
 *   - Phase-continuous cubic Hermite resampler to 48 kHz stereo (LUME_AUDIO_SAMPLE_RATE)
 *   - CLOCK_MONOTONIC microsecond PTS conversion from RAOP ntp_time_local
 *   - Fail-closed consent gate (zero audio forwarded prior to media_admitted)
 *   - 32-byte little-endian "LAF1" framing + Contract 5 LumeAudioFrame bridge
 */

#ifndef LUME_AIRPLAY_AUDIO_H
#define LUME_AIRPLAY_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_LAF1_MAGIC 0x3146414Cu /* "LAF1" in little-endian */
#define LUME_LAF1_VERSION 1u
#define LUME_LAF1_HEADER_SIZE 32u

#define LUME_AIRPLAY_AUDIO_OUT_RATE 48000u
#define LUME_AIRPLAY_AUDIO_OUT_CHANNELS 2u
#define LUME_AIRPLAY_AUDIO_CODEC_PCM_S16 2u /* matches LUME_AUDIO_CODEC_PCM_S16 */
#define LUME_AIRPLAY_AUDIO_MAX_FRAMES 8192u
#define LUME_AIRPLAY_ALAC_MAX_SPF 4096u
#define LUME_AIRPLAY_AUDIO_SEND_TIMEOUT_MS 15

#define LUME_RAOP_CT_PCM     1u
#define LUME_RAOP_CT_ALAC    2u
#define LUME_RAOP_CT_AAC_LC  4u
#define LUME_RAOP_CT_AAC_ELD 8u

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint8_t codec;
    uint8_t channels;
    uint32_t sample_rate_hz;
    uint32_t tile_id;
    uint32_t frames;
    uint32_t data_bytes;
    uint64_t pts_us;
} lume_laf1_header_t;

typedef struct {
    void *ctx;
    bool (*configure)(void *ctx, uint8_t ct, uint32_t sample_rate_hz, uint16_t channels, uint16_t spf);
    int (*decode)(void *ctx, uint8_t ct, const uint8_t *in_data, size_t in_len,
                  int16_t *out_pcm, size_t max_out_frames, uint32_t *out_sample_rate_hz);
    void (*flush)(void *ctx);
    void (*destroy)(void *ctx);
} lume_airplay_aac_decoder_ops_t;

typedef void (*lume_airplay_laf1_sink_fn)(void *ctx, const uint8_t *packet, size_t packet_len);

typedef struct {
    uint32_t in_rate;
    double phase;
    float hist[4][2];
    bool primed;
} lume_airplay_resampler_t;

typedef struct {
    uint32_t tile_id;
    char socket_path[512];
    int sock_fd;

    uint8_t active_ct;
    uint16_t spf;
    uint32_t input_sample_rate_hz;
    bool pcm_big_endian;

    float target_gain;
    float current_gain;

    lume_airplay_resampler_t resampler;
    lume_airplay_aac_decoder_ops_t aac_ops;
    bool aac_custom;
    bool aac_runtime_probed;
    bool aac_configured;
    uint8_t aac_configured_ct;
    uint32_t aac_configured_rate;

    lume_airplay_laf1_sink_fn sink_cb;
    void *sink_ctx;

    uint64_t packets_in;
    uint64_t packets_forwarded;
    uint64_t packets_blocked_consent;
    uint64_t packets_decode_failed;
    uint64_t packets_send_dropped;

    int16_t decoded_scratch[LUME_AIRPLAY_ALAC_MAX_SPF * LUME_AIRPLAY_AUDIO_OUT_CHANNELS];
    int16_t resampled_scratch[LUME_AIRPLAY_AUDIO_MAX_FRAMES * LUME_AIRPLAY_AUDIO_OUT_CHANNELS];
    uint8_t pkt_scratch[LUME_LAF1_HEADER_SIZE + LUME_AIRPLAY_AUDIO_MAX_FRAMES * LUME_AIRPLAY_AUDIO_OUT_CHANNELS * 2u];
} lume_airplay_audio_t;

/* ---- LAF1 32-byte Little-Endian Header Codec ---- */

bool lume_laf1_encode_header(uint8_t out[LUME_LAF1_HEADER_SIZE], const lume_laf1_header_t *hdr);
bool lume_laf1_decode_header(const uint8_t in[LUME_LAF1_HEADER_SIZE], lume_laf1_header_t *out);

/* ---- Timestamp & Volume Helpers ---- */

/* Converts UxPlay ntp_time_local (CLOCK_REALTIME ns) to CLOCK_MONOTONIC us. */
uint64_t lume_airplay_ntp_to_monotonic_us_at(
    uint64_t ntp_time_local_ns,
    uint64_t now_realtime_us,
    uint64_t now_monotonic_us
);
uint64_t lume_airplay_ntp_to_monotonic_us(uint64_t ntp_time_local_ns);

/* Converts RAOP dB volume (-144 = mute, -30..0 dB) to linear gain in [0.0f, 1.0f]. */
float lume_airplay_raop_db_to_gain(float volume_db);

/* Extracts nominal RAOP input sample rate (44100 or 48000 Hz) from AirPlay audioFormat bitmask. */
uint32_t lume_airplay_sample_rate_from_audio_format(uint64_t audio_format);

/* ---- Clean-Room Spec-Based C11 ALAC Decoder ---- */

/*
 * Decodes one ALAC packet (uncompressed or compressed 16-bit mono/stereo LPC+Rice)
 * into interleaved S16 stereo PCM (`2 * frames` int16_t values).
 * Strictly bounds-checked against malformed/fuzzed packets.
 * Returns decoded stereo frame count (> 0) on success, or -1 on error.
 */
int lume_airplay_alac_decode(
    const uint8_t *in_data,
    size_t in_len,
    uint16_t default_spf,
    int16_t *out_stereo_s16,
    size_t max_out_frames
);

/* ---- Phase-Continuous Stereo Resampler (-> 48 kHz) ---- */

void lume_airplay_resampler_init(lume_airplay_resampler_t *rs, uint32_t in_rate);
void lume_airplay_resampler_reset(lume_airplay_resampler_t *rs, uint32_t in_rate);
size_t lume_airplay_resampler_process(
    lume_airplay_resampler_t *rs,
    const int16_t *in_stereo,
    size_t in_frames,
    int16_t *out_stereo,
    size_t max_out_frames
);

/* ---- Audio Pipeline Lifecycle & Callbacks ---- */

bool lume_airplay_audio_parse_sock_cmd(const char *line, char *out_path, size_t out_cap);

void lume_airplay_audio_init(lume_airplay_audio_t *audio, uint32_t tile_id);
void lume_airplay_audio_destroy(lume_airplay_audio_t *audio);

bool lume_airplay_audio_set_socket(lume_airplay_audio_t *audio, const char *path);
void lume_airplay_audio_set_sink(lume_airplay_audio_t *audio, lume_airplay_laf1_sink_fn cb, void *ctx);
void lume_airplay_audio_set_aac_decoder(lume_airplay_audio_t *audio, const lume_airplay_aac_decoder_ops_t *ops);
void lume_airplay_audio_set_pcm_endianness(lume_airplay_audio_t *audio, bool big_endian);

void lume_airplay_audio_on_format(
    lume_airplay_audio_t *audio,
    unsigned char ct,
    unsigned short spf,
    uint64_t audio_format
);
void lume_airplay_audio_on_flush(lume_airplay_audio_t *audio);
void lume_airplay_audio_on_volume(lume_airplay_audio_t *audio, float volume_db);

/*
 * Decodes, resamples to 48 kHz stereo, applies volume ramp, wraps in 32-byte LAF1,
 * and forwards over the audio Unix socket / sink callback.
 * Strictly fail-closed when media_admitted == false (zero forwarding before consent).
 */
bool lume_airplay_audio_process(
    lume_airplay_audio_t *audio,
    uint8_t ct,
    const uint8_t *data,
    size_t data_len,
    uint64_t ntp_time_local_ns,
    bool media_admitted
);

/* ---- Contract 5 Bridge (available whenever box/audio/include/lume_audio_bus.h is included) ---- */
#ifdef LUME_AUDIO_BUS_H
static inline bool lume_laf1_to_contract_frame(
    const uint8_t *packet,
    size_t packet_len,
    LumeAudioFrame *out_frame
) {
    if (!packet || !out_frame || packet_len < LUME_LAF1_HEADER_SIZE) {
        return false;
    }
    lume_laf1_header_t hdr;
    if (!lume_laf1_decode_header(packet, &hdr)) {
        return false;
    }
    if (hdr.codec != LUME_AUDIO_CODEC_PCM_S16 ||
        hdr.channels != LUME_AUDIO_CHANNELS ||
        hdr.sample_rate_hz != LUME_AUDIO_SAMPLE_RATE ||
        hdr.tile_id == 0u ||
        hdr.data_bytes != packet_len - LUME_LAF1_HEADER_SIZE) {
        return false;
    }
    if ((size_t)hdr.frames * (size_t)hdr.channels * sizeof(int16_t) != (size_t)hdr.data_bytes) {
        return false;
    }
    out_frame->tile_id = hdr.tile_id;
    out_frame->sample_rate_hz = hdr.sample_rate_hz;
    out_frame->channels = hdr.channels;
    out_frame->reserved = 0u;
    out_frame->codec = (LumeAudioCodec)hdr.codec;
    out_frame->pts_us = hdr.pts_us;
    out_frame->data = (hdr.data_bytes > 0u) ? (const void *)(packet + LUME_LAF1_HEADER_SIZE) : NULL;
    out_frame->data_bytes = hdr.data_bytes;
    out_frame->frames = hdr.frames;
    return true;
}

static inline int lume_laf1_push_to_audio_bus(
    LumeAudioBus *bus,
    const uint8_t *packet,
    size_t packet_len,
    size_t *frames_written_out
) {
    LumeAudioFrame frame;
    if (!lume_laf1_to_contract_frame(packet, packet_len, &frame)) {
        if (frames_written_out) *frames_written_out = 0u;
        return LUME_AUDIO_ERR_INVALID;
    }
    return lume_audio_bus_push_contract_frame(bus, &frame, frames_written_out);
}
#endif /* LUME_AUDIO_BUS_H */

#ifdef __cplusplus
}
#endif

#endif /* LUME_AIRPLAY_AUDIO_H */
