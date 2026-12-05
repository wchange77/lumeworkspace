/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * libFuzzer harness for Wi-Fi Display RTP/UDP + MPEG-TS (ISO/IEC 13818-1) + PES +
 * H.264/H.265 Annex-B + WFD LPCM depacketizer (box/miracast/src/wfd_mpegts.c).
 */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_mpegts.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct FuzzSink {
    uint64_t video_count;
    uint64_t audio_count;
    volatile uint8_t sink_byte;
} FuzzSink;

static void on_video_au(void *ctx, const LumeWfdVideoAu *au) {
    FuzzSink *s = (FuzzSink *)ctx;
    s->video_count++;
    if (au->data != NULL && au->len > 0) {
        /* Touch first and last byte so ASan verifies emitted slice bounds. */
        s->sink_byte ^= au->data[0] ^ au->data[au->len - 1u];
    }
}

static void on_audio_frame(void *ctx, const LumeAudioFrame *frame) {
    FuzzSink *s = (FuzzSink *)ctx;
    s->audio_count++;
    if (frame->data != NULL && frame->data_bytes > 0) {
        const uint8_t *p = (const uint8_t *)frame->data;
        s->sink_byte ^= p[0] ^ p[frame->data_bytes - 1u];
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (data == NULL || size == 0) {
        return 0;
    }

    FuzzSink sink = {0, 0, 0};
    LumeWfdMpegTsDemux *d = NULL;
    if (lume_wfd_mpegts_create(1u, on_video_au, on_audio_frame, &sink, &d) != 0 || d == NULL) {
        return 0;
    }

    uint64_t now_us = 1000000u;

    /* Mode selector (first byte):
     *   bit 0 == 0: length-prefixed sequence of RTP datagrams ([u16 BE len][pkt]...)
     *   bit 0 == 1: raw MPEG-TS stream followed by single RTP packet check
     */
    uint8_t mode = data[0];
    const uint8_t *p = data + 1;
    size_t rem = size - 1u;

    if ((mode & 1u) == 0u) {
        unsigned pkts = 0;
        while (rem >= 2u && pkts < 64u) {
            uint16_t plen = (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
            p += 2;
            rem -= 2u;
            if (plen > rem) {
                plen = (uint16_t)rem;
            }
            (void)lume_wfd_mpegts_push_rtp(d, p, plen, now_us);
            p += plen;
            rem -= plen;
            now_us += 1000u;
            pkts++;
        }
    } else {
        (void)lume_wfd_mpegts_push_ts(d, p, rem, now_us);
        now_us += 1000u;
        (void)lume_wfd_mpegts_push_rtp(d, p, rem, now_us);
    }

    lume_wfd_mpegts_flush(d, now_us + 1000u);

    LumeWfdMpegTsStats st;
    lume_wfd_mpegts_get_stats(d, &st);
    uint16_t pmt = 0, vpid = 0, apid = 0;
    uint8_t vcodec = 0;
    lume_wfd_mpegts_get_pids(d, &pmt, &vpid, &vcodec, &apid);
    lume_wfd_mpegts_destroy(d);

    /* Direct helper fuzzing: Annex-B IRAP check and 33-bit PTS wrap mapper. */
    (void)lume_wfd_annexb_is_irap(LUME_WFD_VIDEO_CODEC_H264, data, size);
    (void)lume_wfd_annexb_is_irap(LUME_WFD_VIDEO_CODEC_H265, data, size);
    if (size >= 16u) {
        LumeWfdPtsMapper m;
        lume_wfd_pts_mapper_reset(&m);
        for (size_t off = 0; off + 8u <= size && off < 64u; off += 8u) {
            uint64_t raw = 0;
            for (size_t b = 0; b < 8u; ++b) {
                raw = (raw << 8) | data[off + b];
            }
            (void)lume_wfd_pts_mapper_map(&m, raw, now_us);
            now_us += 16667u;
        }
    }

    return 0;
}
