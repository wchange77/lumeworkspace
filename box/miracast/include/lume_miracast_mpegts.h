/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Clean-room RTP/UDP + MPEG-TS (ISO/IEC 13818-1) depacketizer for Wi-Fi Display:
 *   - Strips RFC 3550 RTP header (with strict CSRC/extension/padding bounds checks)
 *   - Parses 188-byte TS packets (0x47 sync), PAT/PMT PID discovery
 *   - Reassembles H.264 (0x1B) & H.265 (0x24) Annex-B access units with SPS/PPS/VPS caching
 *   - Extracts WFD LPCM (0x83, 48 kHz 16-bit stereo) audio into Contract 5 LumeAudioFrame
 *   - Maps 33-bit 90 kHz PES PTS to CLOCK_MONOTONIC microseconds with wrap handling
 */

#ifndef LUME_MIRACAST_MPEGTS_H
#define LUME_MIRACAST_MPEGTS_H

#include "lume_audio_bus.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_WFD_TS_PACKET_SIZE       188u
#define LUME_WFD_TS_SYNC_BYTE         0x47u
#define LUME_WFD_RTP_MIN_HEADER       12u
#define LUME_WFD_RTP_PT_MP2T          33u
#define LUME_WFD_RTP_MAX_DATAGRAM     4096u

#define LUME_WFD_STREAM_TYPE_H264     0x1Bu
#define LUME_WFD_STREAM_TYPE_H265     0x24u
#define LUME_WFD_STREAM_TYPE_AAC_ADTS 0x0Fu
#define LUME_WFD_STREAM_TYPE_WFD_LPCM 0x83u

#define LUME_WFD_VIDEO_CODEC_H264     1u /* Matches LUME_CODEC_H264 */
#define LUME_WFD_VIDEO_CODEC_H265     2u /* Matches LUME_CODEC_H265 */

#define LUME_WFD_MAX_VIDEO_AU_BYTES   (1024u * 1024u) /* 1 MiB D2/LAU1 ceiling */
#define LUME_WFD_MAX_AUDIO_PES_BYTES  (64u * 1024u)
#define LUME_WFD_MAX_PARAM_SET_BYTES  4096u

typedef struct LumeWfdVideoAu {
    uint8_t codec;          /* LUME_WFD_VIDEO_CODEC_H264 or LUME_WFD_VIDEO_CODEC_H265 */
    bool is_irap;
    uint64_t capture_ts_us; /* CLOCK_MONOTONIC receive timestamp */
    uint64_t media_pts_us;  /* CLOCK_MONOTONIC mapped PTS (0 if untimed) */
    uint64_t raw_pts_90khz;
    bool has_pts;
    const uint8_t *data;
    size_t len;
} LumeWfdVideoAu;

typedef void (*LumeWfdVideoAuFn)(void *ctx, const LumeWfdVideoAu *au);
typedef void (*LumeWfdAudioFrameFn)(void *ctx, const LumeAudioFrame *frame);

typedef struct LumeWfdPtsMapper {
    bool anchored;
    uint64_t last_raw_pts90;
    int64_t unwrapped_pts90;
    uint64_t anchor_mono_us;
    uint64_t discontinuities;
} LumeWfdPtsMapper;

typedef struct LumeWfdMpegTsStats {
    uint64_t rtp_packets_ok;
    uint64_t rtp_packets_malformed;
    uint64_t rtp_seq_gaps;
    uint64_t ts_packets_ok;
    uint64_t ts_packets_malformed;
    uint64_t pat_updates;
    uint64_t pmt_updates;
    uint64_t video_aus_emitted;
    uint64_t video_iraps_emitted;
    uint64_t audio_frames_emitted;
    uint64_t unsupported_audio_pes_dropped;
    uint64_t oversize_pes_dropped;
    uint64_t malformed_pes_dropped;
} LumeWfdMpegTsStats;

typedef struct LumeWfdMpegTsDemux LumeWfdMpegTsDemux;

/* Maps a 33-bit 90 kHz MPEG-TS PTS into CLOCK_MONOTONIC microseconds with wrap handling. */
void lume_wfd_pts_mapper_reset(LumeWfdPtsMapper *m);
uint64_t lume_wfd_pts_mapper_map(LumeWfdPtsMapper *m, uint64_t pts90, uint64_t now_mono_us);

/* Creates and destroys an MPEG-TS over RTP/UDP depacketizer. */
int lume_wfd_mpegts_create(uint32_t tile_id,
                           LumeWfdVideoAuFn video_cb,
                           LumeWfdAudioFrameFn audio_cb,
                           void *cb_ctx,
                           LumeWfdMpegTsDemux **out);
void lume_wfd_mpegts_destroy(LumeWfdMpegTsDemux *d);
void lume_wfd_mpegts_reset(LumeWfdMpegTsDemux *d);

/* Discard incomplete TS/PES after a transport loss, preserving decoder parameter sets. */
void lume_wfd_mpegts_mark_discontinuity(LumeWfdMpegTsDemux *d);

/* Feeds one bounded RTP/UDP datagram and accumulates any split MPEG-TS packet. */
int lume_wfd_mpegts_push_rtp(LumeWfdMpegTsDemux *d,
                             const uint8_t *rtp_pkt,
                             size_t rtp_len,
                             uint64_t now_mono_us);

/* Feeds raw aligned 188-byte MPEG-TS packets directly (e.g. from test or TCP/TS stream). */
int lume_wfd_mpegts_push_ts(LumeWfdMpegTsDemux *d,
                            const uint8_t *ts_bytes,
                            size_t ts_len,
                            uint64_t now_mono_us);

/* Flushes any pending reassembled video AU and audio PES payload cleanly. */
void lume_wfd_mpegts_flush(LumeWfdMpegTsDemux *d, uint64_t now_mono_us);

void lume_wfd_mpegts_get_stats(const LumeWfdMpegTsDemux *d, LumeWfdMpegTsStats *out);

/* Returns currently discovered PMT, video, and audio PIDs (0xFFFF if unknown). */
void lume_wfd_mpegts_get_pids(const LumeWfdMpegTsDemux *d,
                              uint16_t *out_pmt_pid,
                              uint16_t *out_video_pid,
                              uint8_t *out_video_codec,
                              uint16_t *out_audio_pid);

/* Annex-B inspection helper: true if buffer contains an H.264 IDR or H.265 IRAP NAL. */
bool lume_wfd_annexb_is_irap(uint8_t codec, const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* LUME_MIRACAST_MPEGTS_H */
