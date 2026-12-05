/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * libFuzzer harness for box/airplay untrusted network payload handlers:
 *   - Clean-room ALAC bitstream/Rice/LPC decoder (airplay_audio.c: lume_airplay_alac_decode)
 *   - AirPlay RAOP audio pipeline + 48 kHz cubic Hermite resampler + LAF1 header/Contract 5 bridge
 *   - AirPlay Video URL validator, JSON escaper, and NDJSON handoff formatter (airplay_video_url.c)
 */
#define _POSIX_C_SOURCE 200809L

#include "lume_audio_bus.h"
#include "airplay_audio.h"
#include "airplay_video_url.h"
#include "lau1_frame.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static lume_airplay_audio_t g_audio;
static int16_t g_alac_out[LUME_AIRPLAY_ALAC_MAX_SPF * LUME_AIRPLAY_AUDIO_OUT_CHANNELS];
static volatile uint8_t g_sink_byte;

static void on_laf1_packet(void *ctx, const uint8_t *pkt, size_t len) {
    (void)ctx;
    LumeAudioFrame frame;
    if (lume_laf1_to_contract_frame(pkt, len, &frame) && frame.data != NULL && frame.data_bytes > 0) {
        const uint8_t *p = (const uint8_t *)frame.data;
        g_sink_byte ^= p[0] ^ p[frame.data_bytes - 1u];
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (data == NULL || size == 0) {
        return 0;
    }

    /* 1. Clean-room ALAC decoder on raw payload (byte 0 selects typical vs fuzzed default_spf). */
    static const uint16_t k_spfs[] = {352u, 480u, 1024u, 4096u, 0u, 1u, 65535u};
    uint16_t default_spf = k_spfs[data[0] % (sizeof k_spfs / sizeof k_spfs[0])];
    const uint8_t *payload = data + 1;
    size_t payload_len = size - 1u;

    int frames = lume_airplay_alac_decode(payload, payload_len, default_spf,
                                          g_alac_out, LUME_AIRPLAY_ALAC_MAX_SPF);
    if (frames > 0) {
        if ((size_t)frames > LUME_AIRPLAY_ALAC_MAX_SPF) {
            abort();
        }
        g_sink_byte ^= (uint8_t)g_alac_out[0] ^ (uint8_t)g_alac_out[(size_t)frames * 2u - 1u];
    }

    /* 2. Full RAOP audio pipeline (ALAC or PCM -> cubic Hermite resampler -> LAF1 -> Contract 5). */
    lume_airplay_audio_init(&g_audio, 1u);
    lume_airplay_audio_set_sink(&g_audio, on_laf1_packet, NULL);
    uint8_t ct = (data[0] & 0x80u) ? LUME_RAOP_CT_PCM : LUME_RAOP_CT_ALAC;
    uint64_t fmt_mask = (data[0] & 0x40u) ? 0x00100000ULL : 0x00000004ULL; /* 48 kHz vs 44.1 kHz */
    lume_airplay_audio_set_pcm_endianness(&g_audio, (data[0] & 0x20u) != 0u);
    lume_airplay_audio_on_format(&g_audio, ct, default_spf, fmt_mask);
    (void)lume_airplay_audio_process(&g_audio, ct, payload, payload_len, 1000000000ULL, true);
    lume_airplay_audio_destroy(&g_audio);

    /* 3. Direct LAF1 header + Contract 5 decoder. */
    if (size >= LUME_LAF1_HEADER_SIZE) {
        lume_laf1_header_t hdr;
        (void)lume_laf1_decode_header(data, &hdr);
    }
    LumeAudioFrame direct_frame;
    (void)lume_laf1_to_contract_frame(data, size, &direct_frame);

    /* 4. AirPlay Video URL validator, JSON escaper, and NDJSON formatters. */
    size_t slen = size < 2500u ? size : 2500u;
    char url_str[2501];
    memcpy(url_str, data, slen);
    url_str[slen] = '\0';

    bool valid_url = lume_airplay_validate_video_url(url_str);
    char out_json[4096];
    (void)lume_airplay_format_video_url_event(out_json, sizeof out_json,
                                              LUME_AIRPLAY_VIDEO_ACTION_PLAY,
                                              url_str, 1.5, 1.0, 42u);
    (void)lume_airplay_format_stream_handoff(out_json, sizeof out_json,
                                             valid_url ? LUME_AIRPLAY_VIDEO_ACTION_PLAY
                                                       : LUME_AIRPLAY_VIDEO_ACTION_STOP,
                                             url_str, 0.0, 1.0, 9001u, 1u);

    char esc[512];
    (void)lume_airplay_json_escape(esc, sizeof esc, (const char *)data, size < 512u ? size : 512u);

    return 0;
}
