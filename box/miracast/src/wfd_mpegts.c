/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_mpegts.h"
#include "miracast_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define LUME_TS_PID_PAT      0x0000u
#define LUME_TS_PID_NULL     0x1FFFu
#define LUME_TS_PID_INVALID  0xFFFFu

/* 33-bit 90 kHz PTS constants. */
#define LUME_PTS90_MASK      ((UINT64_C(1) << 33) - UINT64_C(1))
#define LUME_PTS90_HALF      (INT64_C(1) << 32)
#define LUME_PTS90_MOD       (INT64_C(1) << 33)
#define LUME_PTS90_MAX_JUMP  (INT64_C(5) * INT64_C(90000)) /* 5 s gross discontinuity re-anchor */

struct LumeWfdMpegTsDemux {
    uint32_t tile_id;
    LumeWfdVideoAuFn video_cb;
    LumeWfdAudioFrameFn audio_cb;
    void *cb_ctx;

    bool have_rtp_seq;
    uint16_t last_rtp_seq;

    uint16_t pmt_pid;
    uint16_t video_pid;
    uint8_t video_codec;
    uint16_t audio_pid;
    uint8_t audio_stream_type;

    /* Single shared program 90 kHz -> CLOCK_MONOTONIC PTS anchor across video & audio. */
    LumeWfdPtsMapper program_pts;

    /* Video PES assembly state. */
    uint8_t *video_buf;
    size_t video_len;
    bool video_active;
    bool video_overflow;
    bool video_has_expected_len;
    size_t video_expected_len;
    bool video_has_pts;
    uint64_t video_raw_pts90;
    uint64_t video_mono_pts_us;

    /* Cached SPS/PPS/VPS parameter sets to ensure every IRAP AU is self-contained. */
    uint8_t param_sets[LUME_WFD_MAX_PARAM_SET_BYTES];
    size_t param_sets_len;

    /* Audio PES assembly state. */
    uint8_t *audio_buf;
    size_t audio_len;
    bool audio_active;
    bool audio_overflow;
    bool audio_has_expected_len;
    size_t audio_expected_len;
    bool audio_has_pts;
    uint64_t audio_mono_pts_us;

    /* Scratch buffer for byte-swapped 48 kHz stereo PCM S16 emission. */
    int16_t *pcm_scratch;
    size_t pcm_scratch_samples;

    LumeWfdMpegTsStats stats;
};

/* ---- 33-bit 90 kHz PTS -> CLOCK_MONOTONIC microsecond mapping ---- */

void lume_wfd_pts_mapper_reset(LumeWfdPtsMapper *m) {
    if (!m) {
        return;
    }
    memset(m, 0, sizeof(*m));
}

static int64_t pts90_to_us_signed(int64_t ticks90) {
    /* Exact overflow-free conversion: ticks90 * 1000 / 90 = (ticks/90)*1000 + (ticks%90)*1000/90. */
    int64_t q = ticks90 / 90;
    int64_t r = ticks90 % 90;
    return q * 1000 + (r * 1000) / 90;
}

uint64_t lume_wfd_pts_mapper_map(LumeWfdPtsMapper *m, uint64_t pts90, uint64_t now_mono_us) {
    uint64_t masked = pts90 & LUME_PTS90_MASK;
    if (!m) {
        return now_mono_us;
    }
    if (!m->anchored) {
        m->anchored = true;
        m->last_raw_pts90 = masked;
        m->unwrapped_pts90 = 0;
        m->anchor_mono_us = now_mono_us;
        return now_mono_us;
    }

    int64_t delta = (int64_t)masked - (int64_t)m->last_raw_pts90;
    if (delta > LUME_PTS90_HALF) {
        delta -= LUME_PTS90_MOD;
    } else if (delta < -LUME_PTS90_HALF) {
        delta += LUME_PTS90_MOD;
    }

    if (delta > LUME_PTS90_MAX_JUMP || delta < -LUME_PTS90_MAX_JUMP) {
        m->discontinuities++;
        m->last_raw_pts90 = masked;
        m->unwrapped_pts90 = 0;
        m->anchor_mono_us = now_mono_us;
        return now_mono_us;
    }

    m->last_raw_pts90 = masked;
    m->unwrapped_pts90 += delta;

    int64_t offset_us = pts90_to_us_signed(m->unwrapped_pts90);
    if (offset_us < 0 && (uint64_t)(-offset_us) > m->anchor_mono_us) {
        return 0u;
    }
    return (offset_us >= 0) ? (m->anchor_mono_us + (uint64_t)offset_us)
                            : (m->anchor_mono_us - (uint64_t)(-offset_us));
}

/* ---- Annex-B NAL inspection & parameter-set extraction ---- */

static size_t find_start_code(const uint8_t *data, size_t len, size_t from, size_t *out_sc_len) {
    for (size_t i = from; i + 2u < len; i++) {
        if (data[i] == 0x00u && data[i + 1u] == 0x00u) {
            if (data[i + 2u] == 0x01u) {
                *out_sc_len = 3u;
                return i;
            }
            if (i + 3u < len && data[i + 2u] == 0x00u && data[i + 3u] == 0x01u) {
                *out_sc_len = 4u;
                return i;
            }
        }
    }
    *out_sc_len = 0u;
    return len;
}

static bool is_irap_nal(uint8_t codec, uint8_t hdr) {
    if (codec == LUME_WFD_VIDEO_CODEC_H264) {
        return (hdr & 0x1Fu) == 5u;
    }
    if (codec == LUME_WFD_VIDEO_CODEC_H265) {
        uint8_t t = (uint8_t)((hdr >> 1) & 0x3Fu);
        return t >= 16u && t <= 21u;
    }
    return false;
}

static bool is_param_nal(uint8_t codec, uint8_t hdr) {
    if (codec == LUME_WFD_VIDEO_CODEC_H264) {
        uint8_t t = hdr & 0x1Fu;
        return t == 7u || t == 8u;
    }
    if (codec == LUME_WFD_VIDEO_CODEC_H265) {
        uint8_t t = (uint8_t)((hdr >> 1) & 0x3Fu);
        return t == 32u || t == 33u || t == 34u;
    }
    return false;
}

bool lume_wfd_annexb_is_irap(uint8_t codec, const uint8_t *data, size_t len) {
    if (!data || len < 4u) {
        return false;
    }
    size_t pos = 0u;
    while (pos < len) {
        size_t sc = 0u;
        size_t start = find_start_code(data, len, pos, &sc);
        if (sc == 0u || start + sc >= len) {
            break;
        }
        if (is_irap_nal(codec, data[start + sc])) {
            return true;
        }
        pos = start + sc + 1u;
    }
    return false;
}

static bool annexb_has_param_sets(uint8_t codec, const uint8_t *data, size_t len) {
    size_t pos = 0u;
    while (pos < len) {
        size_t sc = 0u;
        size_t start = find_start_code(data, len, pos, &sc);
        if (sc == 0u || start + sc >= len) {
            break;
        }
        if (is_param_nal(codec, data[start + sc])) {
            return true;
        }
        pos = start + sc + 1u;
    }
    return false;
}

static void cache_param_sets(LumeWfdMpegTsDemux *d, uint8_t codec, const uint8_t *data, size_t len) {
    size_t written = 0u;
    size_t pos = 0u;
    uint8_t tmp[LUME_WFD_MAX_PARAM_SET_BYTES];
    while (pos < len) {
        size_t sc = 0u;
        size_t start = find_start_code(data, len, pos, &sc);
        if (sc == 0u || start + sc >= len) {
            break;
        }
        size_t next_sc = 0u;
        size_t next = find_start_code(data, len, start + sc, &next_sc);
        if (is_param_nal(codec, data[start + sc])) {
            size_t nal_len = next - start;
            if (nal_len <= sizeof(tmp) - written) {
                memcpy(tmp + written, data + start, nal_len);
                written += nal_len;
            }
        }
        pos = next;
    }
    if (written > 0u) {
        memcpy(d->param_sets, tmp, written);
        d->param_sets_len = written;
    }
}

/* ---- PES flushing ---- */

static void abort_open_pes(LumeWfdMpegTsDemux *d) {
    d->video_active = false;
    d->video_len = 0u;
    d->video_overflow = false;
    d->video_has_expected_len = false;
    d->video_expected_len = 0u;
    d->audio_active = false;
    d->audio_len = 0u;
    d->audio_overflow = false;
    d->audio_has_expected_len = false;
    d->audio_expected_len = 0u;
}

static void flush_video_pes(LumeWfdMpegTsDemux *d, uint64_t now_mono_us) {
    if (!d->video_active) {
        return;
    }
    d->video_active = false;
    d->video_has_expected_len = false;
    d->video_expected_len = 0u;
    if (d->video_overflow || d->video_len == 0u) {
        d->video_len = 0u;
        d->video_overflow = false;
        return;
    }

    bool has_ps = annexb_has_param_sets(d->video_codec, d->video_buf, d->video_len);
    if (has_ps) {
        cache_param_sets(d, d->video_codec, d->video_buf, d->video_len);
    }
    bool is_irap = lume_wfd_annexb_is_irap(d->video_codec, d->video_buf, d->video_len);

    const uint8_t *emit_ptr = d->video_buf;
    size_t emit_len = d->video_len;
    uint8_t *combined = NULL;

    if (is_irap && !has_ps && d->param_sets_len > 0u &&
        d->param_sets_len <= LUME_WFD_MAX_VIDEO_AU_BYTES - d->video_len) {
        combined = (uint8_t *)malloc(d->param_sets_len + d->video_len);
        if (combined) {
            memcpy(combined, d->param_sets, d->param_sets_len);
            memcpy(combined + d->param_sets_len, d->video_buf, d->video_len);
            emit_ptr = combined;
            emit_len = d->param_sets_len + d->video_len;
        }
    }

    d->stats.video_aus_emitted++;
    if (is_irap) {
        d->stats.video_iraps_emitted++;
    }

    if (d->video_cb) {
        LumeWfdVideoAu au;
        au.codec = d->video_codec;
        au.is_irap = is_irap;
        au.capture_ts_us = now_mono_us;
        au.media_pts_us = d->video_has_pts ? d->video_mono_pts_us : 0u;
        au.raw_pts_90khz = d->video_raw_pts90;
        au.has_pts = d->video_has_pts;
        au.data = emit_ptr;
        au.len = emit_len;
        d->video_cb(d->cb_ctx, &au);
    }

    free(combined);
    d->video_len = 0u;
    d->video_overflow = false;
}

static void flush_audio_pes(LumeWfdMpegTsDemux *d) {
    if (!d->audio_active) {
        return;
    }
    d->audio_active = false;
    d->audio_has_expected_len = false;
    d->audio_expected_len = 0u;
    if (d->audio_overflow || d->audio_len == 0u) {
        d->audio_len = 0u;
        d->audio_overflow = false;
        return;
    }

    if (d->audio_stream_type == LUME_WFD_STREAM_TYPE_WFD_LPCM) {
        if (d->audio_len < 8u) {
            d->stats.malformed_pes_dropped++;
            d->audio_len = 0u;
            return;
        }
        uint8_t sub_id = d->audio_buf[0];
        uint16_t hdr16 = lume_mc_get_be16(d->audio_buf + 2u);
        uint32_t bits_code = (hdr16 >> 13) & 0x03u;
        uint32_t freq_code = (hdr16 >> 10) & 0x07u;
        uint32_t ch_code = (hdr16 >> 7) & 0x07u;

        size_t pcm_bytes = d->audio_len - 4u;
        if (sub_id != 0xA0u || bits_code != 0u || freq_code != 2u || ch_code != 1u ||
            (pcm_bytes % 4u) != 0u) {
            d->stats.malformed_pes_dropped++;
            d->audio_len = 0u;
            return;
        }

        size_t frames = pcm_bytes / 4u;
        size_t total_samples = frames * 2u;
        if (total_samples > d->pcm_scratch_samples) {
            d->stats.oversize_pes_dropped++;
            d->audio_len = 0u;
            return;
        }

        const uint8_t *src = d->audio_buf + 4u;
        for (size_t i = 0u; i < total_samples; i++) {
            uint16_t be = lume_mc_get_be16(src + i * 2u);
            d->pcm_scratch[i] = (int16_t)be;
        }

        d->stats.audio_frames_emitted++;
        if (d->audio_cb) {
            LumeAudioFrame af;
            af.tile_id = d->tile_id;
            af.sample_rate_hz = LUME_AUDIO_SAMPLE_RATE;
            af.channels = LUME_AUDIO_CHANNELS;
            af.reserved = 0u;
            af.codec = LUME_AUDIO_CODEC_PCM_S16;
            af.pts_us = d->audio_has_pts ? d->audio_mono_pts_us : 0u;
            af.data = d->pcm_scratch;
            af.data_bytes = pcm_bytes;
            af.frames = (uint32_t)frames;
            d->audio_cb(d->cb_ctx, &af);
        }
    } else {
        /* AAC or other audio elementary stream without an in-process decoder: count explicitly. */
        d->stats.unsupported_audio_pes_dropped++;
    }

    d->audio_len = 0u;
    d->audio_overflow = false;
}

/* ---- PSI (PAT / PMT) parsing ---- */

static void parse_pat(LumeWfdMpegTsDemux *d, const uint8_t *payload, size_t len, bool pusi) {
    if (!pusi || len < 1u) {
        return;
    }
    uint8_t ptr = payload[0];
    if (1u + (size_t)ptr >= len) {
        d->stats.ts_packets_malformed++;
        return;
    }
    const uint8_t *sec = payload + 1u + (size_t)ptr;
    size_t rem = len - 1u - (size_t)ptr;
    if (rem < 12u || sec[0] != 0x00u) {
        d->stats.ts_packets_malformed++;
        return;
    }
    uint16_t section_len = (uint16_t)(((uint16_t)(sec[1] & 0x0Fu) << 8) | sec[2]);
    if (section_len < 9u || 3u + (size_t)section_len > rem) {
        d->stats.ts_packets_malformed++;
        return;
    }
    size_t entries_len = (size_t)section_len - 5u - 4u; /* 5-byte syntax + 4-byte CRC32 */
    const uint8_t *p = sec + 8u;
    for (size_t off = 0u; off + 4u <= entries_len; off += 4u) {
        uint16_t prog_num = lume_mc_get_be16(p + off);
        uint16_t pid = (uint16_t)(lume_mc_get_be16(p + off + 2u) & 0x1FFFu);
        if (prog_num != 0u && pid != LUME_TS_PID_PAT && pid != LUME_TS_PID_NULL) {
            d->pmt_pid = pid;
            d->stats.pat_updates++;
            break;
        }
    }
}

static void parse_pmt(LumeWfdMpegTsDemux *d, const uint8_t *payload, size_t len, bool pusi) {
    if (!pusi || len < 1u) {
        return;
    }
    uint8_t ptr = payload[0];
    if (1u + (size_t)ptr >= len) {
        d->stats.ts_packets_malformed++;
        return;
    }
    const uint8_t *sec = payload + 1u + (size_t)ptr;
    size_t rem = len - 1u - (size_t)ptr;
    if (rem < 16u || sec[0] != 0x02u) {
        d->stats.ts_packets_malformed++;
        return;
    }
    uint16_t section_len = (uint16_t)(((uint16_t)(sec[1] & 0x0Fu) << 8) | sec[2]);
    if (section_len < 13u || 3u + (size_t)section_len > rem) {
        d->stats.ts_packets_malformed++;
        return;
    }
    uint16_t prog_info_len = (uint16_t)(lume_mc_get_be16(sec + 10u) & 0x0FFFu);
    size_t pos = 12u + (size_t)prog_info_len;
    size_t end = 3u + (size_t)section_len - 4u; /* exclude CRC32 */
    if (pos > end) {
        d->stats.ts_packets_malformed++;
        return;
    }

    uint16_t prev_vpid = d->video_pid;
    uint8_t prev_vcodec = d->video_codec;
    uint16_t prev_apid = d->audio_pid;
    uint8_t prev_atype = d->audio_stream_type;

    while (pos + 5u <= end) {
        uint8_t stream_type = sec[pos];
        uint16_t es_pid = (uint16_t)(lume_mc_get_be16(sec + pos + 1u) & 0x1FFFu);
        uint16_t es_info_len = (uint16_t)(lume_mc_get_be16(sec + pos + 3u) & 0x0FFFu);
        if (pos + 5u + (size_t)es_info_len > end) {
            d->stats.ts_packets_malformed++;
            return;
        }
        if (es_pid != LUME_TS_PID_PAT && es_pid != LUME_TS_PID_NULL) {
            if (stream_type == LUME_WFD_STREAM_TYPE_H264) {
                d->video_pid = es_pid;
                d->video_codec = LUME_WFD_VIDEO_CODEC_H264;
            } else if (stream_type == LUME_WFD_STREAM_TYPE_H265) {
                d->video_pid = es_pid;
                d->video_codec = LUME_WFD_VIDEO_CODEC_H265;
            } else if (stream_type == LUME_WFD_STREAM_TYPE_WFD_LPCM ||
                       stream_type == LUME_WFD_STREAM_TYPE_AAC_ADTS) {
                d->audio_pid = es_pid;
                d->audio_stream_type = stream_type;
            }
        }
        pos += 5u + (size_t)es_info_len;
    }

    /* Clear cached parameter sets and stale partial PES when video/audio stream changes. */
    if (d->video_pid != prev_vpid || d->video_codec != prev_vcodec) {
        d->param_sets_len = 0u;
        d->video_active = false;
        d->video_len = 0u;
        d->video_has_expected_len = false;
    }
    if (d->audio_pid != prev_apid || d->audio_stream_type != prev_atype) {
        d->audio_active = false;
        d->audio_len = 0u;
        d->audio_has_expected_len = false;
    }
    d->stats.pmt_updates++;
}

/* ---- Strict ISO/IEC 13818-1 PES header parser ---- */

static int parse_pes_header(const uint8_t *payload,
                            size_t len,
                            bool *out_has_pts,
                            uint64_t *out_pts90,
                            bool *out_has_expected_len,
                            size_t *out_expected_es_len,
                            size_t *out_data_off) {
    if (len < 9u || payload[0] != 0x00u || payload[1] != 0x00u || payload[2] != 0x01u) {
        return -EBADMSG;
    }
    if ((payload[6] & 0xC0u) != 0x80u) {
        return -EBADMSG;
    }

    uint16_t pes_len = lume_mc_get_be16(payload + 4u);
    uint8_t pts_dts_flags = (uint8_t)((payload[7] >> 6) & 0x03u);
    uint8_t hdr_data_len = payload[8];

    /* Forbidden PTS_DTS_flags value 0b01 per ISO/IEC 13818-1 Table 2-17. */
    if (pts_dts_flags == 0x01u) {
        return -EBADMSG;
    }
    if (9u + (size_t)hdr_data_len > len) {
        return -EBADMSG;
    }

    if (pes_len != 0u) {
        if ((size_t)pes_len < 3u + (size_t)hdr_data_len) {
            return -EBADMSG;
        }
        *out_has_expected_len = true;
        *out_expected_es_len = (size_t)pes_len - 3u - (size_t)hdr_data_len;
    } else {
        *out_has_expected_len = false;
        *out_expected_es_len = 0u;
    }

    *out_has_pts = false;
    *out_pts90 = 0u;
    if (pts_dts_flags == 0x02u) {
        if (hdr_data_len < 5u) {
            return -EBADMSG;
        }
        const uint8_t *p = payload + 9u;
        if ((p[0] & 0xF0u) != 0x20u ||
            (p[0] & 0x01u) == 0u || (p[2] & 0x01u) == 0u || (p[4] & 0x01u) == 0u) {
            return -EBADMSG;
        }
        *out_pts90 =
            (((uint64_t)(p[0] & 0x0Eu)) << 29) |
            (((uint64_t)p[1]) << 22) |
            (((uint64_t)(p[2] & 0xFEu)) << 14) |
            (((uint64_t)p[3]) << 7) |
            (((uint64_t)p[4]) >> 1);
        *out_has_pts = true;
    } else if (pts_dts_flags == 0x03u) {
        if (hdr_data_len < 10u) {
            return -EBADMSG;
        }
        const uint8_t *p = payload + 9u;
        if ((p[0] & 0xF0u) != 0x30u ||
            (p[0] & 0x01u) == 0u || (p[2] & 0x01u) == 0u || (p[4] & 0x01u) == 0u ||
            (p[5] & 0xF0u) != 0x10u ||
            (p[5] & 0x01u) == 0u || (p[7] & 0x01u) == 0u || (p[9] & 0x01u) == 0u) {
            return -EBADMSG;
        }
        *out_pts90 =
            (((uint64_t)(p[0] & 0x0Eu)) << 29) |
            (((uint64_t)p[1]) << 22) |
            (((uint64_t)(p[2] & 0xFEu)) << 14) |
            (((uint64_t)p[3]) << 7) |
            (((uint64_t)p[4]) >> 1);
        *out_has_pts = true;
    }

    *out_data_off = 9u + (size_t)hdr_data_len;
    return 0;
}

static void handle_video_ts_payload(LumeWfdMpegTsDemux *d,
                                    const uint8_t *payload,
                                    size_t len,
                                    bool pusi,
                                    uint64_t now_mono_us) {
    if (pusi) {
        flush_video_pes(d, now_mono_us);
        bool has_pts = false;
        uint64_t pts90 = 0u;
        bool has_exp = false;
        size_t exp_len = 0u;
        size_t off = 0u;
        if (parse_pes_header(payload, len, &has_pts, &pts90, &has_exp, &exp_len, &off) != 0) {
            d->stats.malformed_pes_dropped++;
            return;
        }
        d->video_active = true;
        d->video_overflow = false;
        d->video_len = 0u;
        d->video_has_expected_len = has_exp;
        d->video_expected_len = exp_len;
        d->video_has_pts = has_pts;
        d->video_raw_pts90 = pts90;
        d->video_mono_pts_us = has_pts ? lume_wfd_pts_mapper_map(&d->program_pts, pts90, now_mono_us) : 0u;
        payload += off;
        len -= off;
    }
    if (!d->video_active || d->video_overflow) {
        return;
    }
    size_t to_copy = len;
    if (d->video_has_expected_len) {
        size_t rem_exp = (d->video_expected_len > d->video_len)
                             ? (d->video_expected_len - d->video_len)
                             : 0u;
        if (to_copy > rem_exp) {
            to_copy = rem_exp;
        }
    }
    if (to_copy > 0u) {
        if (to_copy > LUME_WFD_MAX_VIDEO_AU_BYTES - d->video_len) {
            d->video_overflow = true;
            d->stats.oversize_pes_dropped++;
            return;
        }
        memcpy(d->video_buf + d->video_len, payload, to_copy);
        d->video_len += to_copy;
    }
    if (d->video_has_expected_len && d->video_len >= d->video_expected_len) {
        flush_video_pes(d, now_mono_us);
    }
}

static void handle_audio_ts_payload(LumeWfdMpegTsDemux *d,
                                    const uint8_t *payload,
                                    size_t len,
                                    bool pusi,
                                    uint64_t now_mono_us) {
    if (pusi) {
        flush_audio_pes(d);
        bool has_pts = false;
        uint64_t pts90 = 0u;
        bool has_exp = false;
        size_t exp_len = 0u;
        size_t off = 0u;
        if (parse_pes_header(payload, len, &has_pts, &pts90, &has_exp, &exp_len, &off) != 0) {
            d->stats.malformed_pes_dropped++;
            return;
        }
        d->audio_active = true;
        d->audio_overflow = false;
        d->audio_len = 0u;
        d->audio_has_expected_len = has_exp;
        d->audio_expected_len = exp_len;
        d->audio_has_pts = has_pts;
        d->audio_mono_pts_us = has_pts ? lume_wfd_pts_mapper_map(&d->program_pts, pts90, now_mono_us) : 0u;
        payload += off;
        len -= off;
    }
    if (!d->audio_active || d->audio_overflow) {
        return;
    }
    size_t to_copy = len;
    if (d->audio_has_expected_len) {
        size_t rem_exp = (d->audio_expected_len > d->audio_len)
                             ? (d->audio_expected_len - d->audio_len)
                             : 0u;
        if (to_copy > rem_exp) {
            to_copy = rem_exp;
        }
    }
    if (to_copy > 0u) {
        if (to_copy > LUME_WFD_MAX_AUDIO_PES_BYTES - d->audio_len) {
            d->audio_overflow = true;
            d->stats.oversize_pes_dropped++;
            return;
        }
        memcpy(d->audio_buf + d->audio_len, payload, to_copy);
        d->audio_len += to_copy;
    }
    if (d->audio_has_expected_len && d->audio_len >= d->audio_expected_len) {
        flush_audio_pes(d);
    }
}

static int process_one_ts_packet(LumeWfdMpegTsDemux *d,
                                 const uint8_t pkt[LUME_WFD_TS_PACKET_SIZE],
                                 uint64_t now_mono_us) {
    if (pkt[0] != LUME_WFD_TS_SYNC_BYTE) {
        d->stats.ts_packets_malformed++;
        return -EBADMSG;
    }
    if ((pkt[1] & 0x80u) != 0u) {
        /* Transport Error Indicator set: discard corrupt packet cleanly. */
        d->stats.ts_packets_malformed++;
        return -EBADMSG;
    }

    bool pusi = (pkt[1] & 0x40u) != 0u;
    uint16_t pid = (uint16_t)(((uint16_t)(pkt[1] & 0x1Fu) << 8) | pkt[2]);
    uint8_t afc = (uint8_t)((pkt[3] >> 4) & 0x03u);

    size_t offset = 4u;
    if (afc == 0u || afc == 2u) {
        if (afc == 2u && (5u + (size_t)pkt[4] > LUME_WFD_TS_PACKET_SIZE)) {
            d->stats.ts_packets_malformed++;
            return -EBADMSG;
        }
        d->stats.ts_packets_ok++;
        return 0;
    }
    if (afc == 3u) {
        uint8_t af_len = pkt[4];
        if (5u + (size_t)af_len >= LUME_WFD_TS_PACKET_SIZE) {
            d->stats.ts_packets_malformed++;
            return -EBADMSG;
        }
        offset = 5u + (size_t)af_len;
    }

    const uint8_t *payload = pkt + offset;
    size_t payload_len = LUME_WFD_TS_PACKET_SIZE - offset;
    d->stats.ts_packets_ok++;

    if (pid == LUME_TS_PID_PAT) {
        parse_pat(d, payload, payload_len, pusi);
    } else if (pid != LUME_TS_PID_INVALID && pid == d->pmt_pid) {
        parse_pmt(d, payload, payload_len, pusi);
    } else if (pid != LUME_TS_PID_INVALID && pid == d->video_pid) {
        handle_video_ts_payload(d, payload, payload_len, pusi, now_mono_us);
    } else if (pid != LUME_TS_PID_INVALID && pid == d->audio_pid) {
        handle_audio_ts_payload(d, payload, payload_len, pusi, now_mono_us);
    }
    return 0;
}

/* ---- Public API ---- */

int lume_wfd_mpegts_create(uint32_t tile_id,
                           LumeWfdVideoAuFn video_cb,
                           LumeWfdAudioFrameFn audio_cb,
                           void *cb_ctx,
                           LumeWfdMpegTsDemux **out) {
    if (!out || tile_id == 0u) {
        return -EINVAL;
    }
    *out = NULL;

    LumeWfdMpegTsDemux *d = (LumeWfdMpegTsDemux *)calloc(1u, sizeof(*d));
    if (!d) {
        return -ENOMEM;
    }
    d->video_buf = (uint8_t *)malloc(LUME_WFD_MAX_VIDEO_AU_BYTES);
    d->audio_buf = (uint8_t *)malloc(LUME_WFD_MAX_AUDIO_PES_BYTES);
    d->pcm_scratch_samples = LUME_WFD_MAX_AUDIO_PES_BYTES / 2u;
    d->pcm_scratch = (int16_t *)malloc(d->pcm_scratch_samples * sizeof(int16_t));
    if (!d->video_buf || !d->audio_buf || !d->pcm_scratch) {
        lume_wfd_mpegts_destroy(d);
        return -ENOMEM;
    }

    d->tile_id = tile_id;
    d->video_cb = video_cb;
    d->audio_cb = audio_cb;
    d->cb_ctx = cb_ctx;
    lume_wfd_mpegts_reset(d);
    *out = d;
    return 0;
}

void lume_wfd_mpegts_destroy(LumeWfdMpegTsDemux *d) {
    if (!d) {
        return;
    }
    free(d->video_buf);
    free(d->audio_buf);
    free(d->pcm_scratch);
    free(d);
}

void lume_wfd_mpegts_reset(LumeWfdMpegTsDemux *d) {
    if (!d) {
        return;
    }
    d->have_rtp_seq = false;
    d->last_rtp_seq = 0u;
    d->pmt_pid = LUME_TS_PID_INVALID;
    d->video_pid = LUME_TS_PID_INVALID;
    d->video_codec = 0u;
    d->audio_pid = LUME_TS_PID_INVALID;
    d->audio_stream_type = 0u;
    d->param_sets_len = 0u;
    abort_open_pes(d);
    lume_wfd_pts_mapper_reset(&d->program_pts);
    memset(&d->stats, 0, sizeof(d->stats));
}

int lume_wfd_mpegts_push_ts(LumeWfdMpegTsDemux *d,
                            const uint8_t *ts_bytes,
                            size_t ts_len,
                            uint64_t now_mono_us) {
    if (!d || !ts_bytes || ts_len == 0u || (ts_len % LUME_WFD_TS_PACKET_SIZE) != 0u) {
        return -EINVAL;
    }
    int first_err = 0;
    for (size_t off = 0u; off < ts_len; off += LUME_WFD_TS_PACKET_SIZE) {
        int rc = process_one_ts_packet(d, ts_bytes + off, now_mono_us);
        if (rc != 0 && first_err == 0) {
            first_err = rc;
        }
    }
    return first_err;
}

int lume_wfd_mpegts_push_rtp(LumeWfdMpegTsDemux *d,
                             const uint8_t *rtp_pkt,
                             size_t rtp_len,
                             uint64_t now_mono_us) {
    if (!d || !rtp_pkt) {
        return -EINVAL;
    }
    if (rtp_len < LUME_WFD_RTP_MIN_HEADER) {
        d->stats.rtp_packets_malformed++;
        return -EBADMSG;
    }

    uint8_t ver = (uint8_t)((rtp_pkt[0] >> 6) & 0x03u);
    bool has_pad = (rtp_pkt[0] & 0x20u) != 0u;
    bool has_ext = (rtp_pkt[0] & 0x10u) != 0u;
    uint8_t csrc_count = rtp_pkt[0] & 0x0Fu;
    uint8_t pt = rtp_pkt[1] & 0x7Fu;

    if (ver != 2u || (pt != LUME_WFD_RTP_PT_MP2T && pt < 96u)) {
        d->stats.rtp_packets_malformed++;
        return -EBADMSG;
    }

    size_t hdr_len = LUME_WFD_RTP_MIN_HEADER + (size_t)csrc_count * 4u;
    if (hdr_len > rtp_len) {
        d->stats.rtp_packets_malformed++;
        return -EBADMSG;
    }

    if (has_ext) {
        if (rtp_len - hdr_len < 4u) {
            d->stats.rtp_packets_malformed++;
            return -EBADMSG;
        }
        uint16_t ext_words = lume_mc_get_be16(rtp_pkt + hdr_len + 2u);
        size_t ext_bytes = 4u + (size_t)ext_words * 4u;
        if (ext_bytes > rtp_len - hdr_len) {
            d->stats.rtp_packets_malformed++;
            return -EBADMSG;
        }
        hdr_len += ext_bytes;
    }

    size_t payload_end = rtp_len;
    if (has_pad) {
        if (payload_end <= hdr_len) {
            d->stats.rtp_packets_malformed++;
            return -EBADMSG;
        }
        uint8_t pad_len = rtp_pkt[payload_end - 1u];
        if (pad_len == 0u || (size_t)pad_len > payload_end - hdr_len) {
            d->stats.rtp_packets_malformed++;
            return -EBADMSG;
        }
        payload_end -= (size_t)pad_len;
    }

    size_t ts_len = payload_end - hdr_len;
    if (ts_len == 0u || (ts_len % LUME_WFD_TS_PACKET_SIZE) != 0u) {
        d->stats.rtp_packets_malformed++;
        return -EBADMSG;
    }

    uint16_t seq = lume_mc_get_be16(rtp_pkt + 2u);
    if (d->have_rtp_seq) {
        uint16_t expected = (uint16_t)(d->last_rtp_seq + 1u);
        if (seq != expected) {
            d->stats.rtp_seq_gaps++;
            /* Abort any open partial PES so lost packets never emit truncated/corrupt AUs. */
            abort_open_pes(d);
        }
    }
    d->have_rtp_seq = true;
    d->last_rtp_seq = seq;
    d->stats.rtp_packets_ok++;

    return lume_wfd_mpegts_push_ts(d, rtp_pkt + hdr_len, ts_len, now_mono_us);
}

void lume_wfd_mpegts_flush(LumeWfdMpegTsDemux *d, uint64_t now_mono_us) {
    if (!d) {
        return;
    }
    flush_video_pes(d, now_mono_us);
    flush_audio_pes(d);
}

void lume_wfd_mpegts_get_stats(const LumeWfdMpegTsDemux *d, LumeWfdMpegTsStats *out) {
    if (!d || !out) {
        return;
    }
    *out = d->stats;
}

void lume_wfd_mpegts_get_pids(const LumeWfdMpegTsDemux *d,
                              uint16_t *out_pmt_pid,
                              uint16_t *out_video_pid,
                              uint8_t *out_video_codec,
                              uint16_t *out_audio_pid) {
    if (!d) {
        return;
    }
    if (out_pmt_pid) *out_pmt_pid = d->pmt_pid;
    if (out_video_pid) *out_video_pid = d->video_pid;
    if (out_video_codec) *out_video_codec = d->video_codec;
    if (out_audio_pid) *out_audio_pid = d->audio_pid;
}
