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

#define PES_HEADER_MAX (9u + 255u)
#define WFD_LPCM_PCM_BYTES (6u * 80u * 2u * 2u)

typedef struct {
    uint8_t *bytes;
    size_t len;
    size_t offset;
    size_t expected;
    uint64_t pts90;
    uint64_t pts_us;
    bool active;
    bool bounded;
    bool has_pts;
    uint8_t cc;
} Pes;

typedef struct {
    size_t len;
    uint8_t bytes[LUME_WFD_MAX_PARAM_SET_BYTES];
} ParameterSet;

struct LumeWfdMpegTsDemux {
    uint32_t tile_id;
    LumeWfdVideoAuFn video_cb;
    LumeWfdAudioFrameFn audio_cb;
    void *cb_ctx;

    bool have_rtp_seq;
    uint16_t last_rtp_seq;
    uint32_t rtp_ssrc;
    bool ts_aligned;
    size_t ts_tail_len;
    uint8_t ts_tail[LUME_WFD_TS_PACKET_SIZE - 1u];

    uint16_t pmt_pid;
    uint16_t video_pid;
    uint8_t video_codec;
    uint16_t audio_pid;
    uint8_t audio_stream_type;

    /* Single shared program 90 kHz -> CLOCK_MONOTONIC PTS anchor across video & audio. */
    LumeWfdPtsMapper program_pts;

    Pes video;
    Pes audio;
    bool need_irap;
    ParameterSet vps, sps, pps;

    /* Scratch buffer for byte-swapped 48 kHz stereo PCM S16 emission. */
    int16_t pcm_scratch[WFD_LPCM_PCM_BYTES / 2u];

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

typedef struct {
    const uint8_t *bytes;
    size_t len;
} Nal;

static bool inspect_access_unit(uint8_t codec, const uint8_t *bytes, size_t len, Nal sets[3],
                                bool *has_picture, bool *irap) {
    size_t start_len;
    size_t start = find_start_code(bytes, len, 0u, &start_len);
    if (start == len) return false;
    for (size_t i = 0u; i < start; ++i) {
        if (bytes[i] != 0u) return false;
    }

    bool avc = codec == LUME_WFD_VIDEO_CODEC_H264;
    while (start < len) {
        size_t nal = start + start_len;
        size_t next_len;
        size_t next = find_start_code(bytes, len, nal, &next_len);
        if (next - nal <= (avc ? 1u : 2u) || (bytes[nal] & 0x80u) ||
            (!avc && (bytes[nal + 1u] & 7u) == 0u)) {
            return false;
        }
        unsigned type = avc ? bytes[nal] & 31u : (bytes[nal] >> 1) & 63u;
        if ((avc && type >= 1u && type <= 5u) || (!avc && type < 32u)) {
            *has_picture = true;
            *irap |= is_irap_nal(codec, bytes[nal]);
        }
        if (avc && (type == 7u || type == 8u)) {
            sets[type - 6u] = (Nal){bytes + start, next - start};
        } else if (!avc && type >= 32u && type <= 34u) {
            sets[type - 32u] = (Nal){bytes + start, next - start};
        }
        start = next;
        start_len = next_len;
    }
    return true;
}

void lume_wfd_mpegts_mark_discontinuity(LumeWfdMpegTsDemux *d) {
    if (!d) return;
    d->video.active = false;
    d->audio.active = false;
    d->need_irap = true;
    d->ts_aligned = false;
    d->ts_tail_len = 0u;
}

static bool finish_pes(LumeWfdMpegTsDemux *d, Pes *pes) {
    if (!pes->active) return false;
    pes->active = false;
    if (pes->offset == 0u || (pes->bounded && pes->len - pes->offset != pes->expected)) {
        d->stats.malformed_pes_dropped++;
        if (pes == &d->video) d->need_irap = true;
        return false;
    }
    return pes->len > pes->offset;
}

static void flush_video_pes(LumeWfdMpegTsDemux *d, uint64_t now_mono_us) {
    Pes *pes = &d->video;
    if (!finish_pes(d, pes)) return;
    const uint8_t *bytes = pes->bytes + pes->offset;
    size_t len = pes->len - pes->offset;

    Nal sets[3] = {{0}};
    bool picture = false, irap = false;
    if (!inspect_access_unit(d->video_codec, bytes, len, sets, &picture, &irap)) {
        d->stats.malformed_pes_dropped++;
        d->need_irap = true;
        return;
    }

    ParameterSet *cached[3] = {&d->vps, &d->sps, &d->pps};
    size_t first_set = d->video_codec == LUME_WFD_VIDEO_CODEC_H264 ? 1u : 0u;
    size_t prefix = 0u;
    bool missing = false;
    bool complete = true;
    for (size_t i = first_set; i < 3u; ++i) {
        if (sets[i].len != 0u) {
            if (sets[i].len > sizeof(cached[i]->bytes)) {
                cached[i]->len = 0u;
                d->need_irap = true;
                d->stats.oversize_pes_dropped++;
                return;
            }
            memcpy(cached[i]->bytes, sets[i].bytes, sets[i].len);
            cached[i]->len = sets[i].len;
        } else {
            missing = true;
        }
        complete &= cached[i]->len != 0u;
        prefix += cached[i]->len;
    }

    if (!picture || (d->need_irap && !irap)) return;
    if (irap && !complete) {
        d->need_irap = true;
        return;
    }

    uint8_t *combined = NULL;
    if (irap && missing) {
        if (prefix > LUME_WFD_MAX_VIDEO_AU_BYTES - len) {
            d->stats.oversize_pes_dropped++;
            d->need_irap = true;
            return;
        }
        combined = malloc(prefix + len);
        if (!combined) {
            d->need_irap = true;
            return;
        }
        size_t pos = 0u;
        for (size_t i = first_set; i < 3u; ++i) {
            memcpy(combined + pos, cached[i]->bytes, cached[i]->len);
            pos += cached[i]->len;
        }
        memcpy(combined + pos, bytes, len);
        bytes = combined;
        len += prefix;
    }
    if (irap) {
        d->need_irap = false;
        d->stats.video_iraps_emitted++;
    }
    d->stats.video_aus_emitted++;
    if (d->video_cb) {
        const LumeWfdVideoAu au = {
            .codec = d->video_codec,
            .is_irap = irap,
            .capture_ts_us = now_mono_us,
            .media_pts_us = pes->pts_us,
            .raw_pts_90khz = pes->pts90,
            .has_pts = pes->has_pts,
            .data = bytes,
            .len = len
        };
        d->video_cb(d->cb_ctx, &au);
    }
    free(combined);
}

static void flush_audio_pes(LumeWfdMpegTsDemux *d) {
    Pes *pes = &d->audio;
    if (!finish_pes(d, pes)) return;
    if (d->audio_stream_type != LUME_WFD_STREAM_TYPE_WFD_LPCM) {
        d->stats.unsupported_audio_pes_dropped++;
        return;
    }
    const uint8_t *es = pes->bytes + pes->offset;
    size_t len = pes->len - pes->offset;
    /* WFD Table 106: private stream 1, 6 AUs of 80 stereo samples, 48 kHz/16 bit. */
    if (pes->bytes[3] != 0xBDu || !pes->has_pts || len != 4u + WFD_LPCM_PCM_BYTES ||
        es[0] != 0xA0u || es[1] != 6u || (es[2] & 0xFEu) != 0u || es[3] != 0x11u) {
        d->stats.malformed_pes_dropped++;
        return;
    }

    size_t pcm_bytes = len - 4u;
    for (size_t i = 0u; i < pcm_bytes / 2u; ++i) {
        d->pcm_scratch[i] = (int16_t)lume_mc_get_be16(es + 4u + i * 2u);
    }
    d->stats.audio_frames_emitted++;
    if (d->audio_cb) {
        const LumeAudioFrame frame = {
            .tile_id = d->tile_id,
            .sample_rate_hz = LUME_AUDIO_SAMPLE_RATE,
            .channels = LUME_AUDIO_CHANNELS,
            .codec = LUME_AUDIO_CODEC_PCM_S16,
            .pts_us = pes->pts_us,
            .data = d->pcm_scratch,
            .data_bytes = pcm_bytes,
            .frames = (uint32_t)(pcm_bytes / 4u)
        };
        d->audio_cb(d->cb_ctx, &frame);
    }
}

/* ---- PSI (PAT / PMT) parsing ---- */

/* shortcut: single-TS PSI sections for one WFD program. Reassemble PSI if a source spans TS packets. */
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
    if (section_len < 9u || (section_len - 9u) % 4u != 0u ||
        3u + (size_t)section_len > rem || (sec[1] & 0xF0u) != 0xB0u ||
        (sec[5] & 1u) == 0u || lume_mc_mpeg_crc32(sec, 3u + section_len) != 0u) {
        d->stats.ts_packets_malformed++;
        return;
    }
    size_t entries_len = (size_t)section_len - 5u - 4u; /* 5-byte syntax + 4-byte CRC32 */
    const uint8_t *p = sec + 8u;
    for (size_t off = 0u; off + 4u <= entries_len; off += 4u) {
        uint16_t prog_num = lume_mc_get_be16(p + off);
        uint16_t pid = (uint16_t)(lume_mc_get_be16(p + off + 2u) & 0x1FFFu);
        if (prog_num != 0u && pid != LUME_TS_PID_PAT && pid != LUME_TS_PID_NULL) {
            if (d->pmt_pid != pid) {
                d->pmt_pid = pid;
                d->video_pid = LUME_TS_PID_INVALID;
                d->audio_pid = LUME_TS_PID_INVALID;
                d->vps.len = d->sps.len = d->pps.len = 0u;
                d->video.active = d->audio.active = false;
                d->need_irap = true;
            }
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
    if (section_len < 13u || 3u + (size_t)section_len > rem || (sec[1] & 0xF0u) != 0xB0u ||
        (sec[5] & 1u) == 0u || lume_mc_mpeg_crc32(sec, 3u + section_len) != 0u) {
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

    uint16_t video_pid = LUME_TS_PID_INVALID, audio_pid = LUME_TS_PID_INVALID;
    uint8_t video_codec = 0u, audio_type = 0u;

    while (pos + 5u <= end) {
        uint8_t stream_type = sec[pos];
        uint16_t es_pid = (uint16_t)(lume_mc_get_be16(sec + pos + 1u) & 0x1FFFu);
        uint16_t es_info_len = (uint16_t)(lume_mc_get_be16(sec + pos + 3u) & 0x0FFFu);
        if (pos + 5u + (size_t)es_info_len > end) {
            d->stats.ts_packets_malformed++;
            return;
        }
        if (es_pid != LUME_TS_PID_PAT && es_pid != LUME_TS_PID_NULL && es_pid != d->pmt_pid) {
            if (video_pid == LUME_TS_PID_INVALID &&
                (stream_type == LUME_WFD_STREAM_TYPE_H264 || stream_type == LUME_WFD_STREAM_TYPE_H265)) {
                video_pid = es_pid;
                video_codec = stream_type == LUME_WFD_STREAM_TYPE_H264 ? LUME_WFD_VIDEO_CODEC_H264
                                                                     : LUME_WFD_VIDEO_CODEC_H265;
            } else if (stream_type == LUME_WFD_STREAM_TYPE_WFD_LPCM ||
                       (audio_pid == LUME_TS_PID_INVALID && stream_type == LUME_WFD_STREAM_TYPE_AAC_ADTS)) {
                audio_pid = es_pid;
                audio_type = stream_type;
            }
        }
        pos += 5u + (size_t)es_info_len;
    }

    if (pos != end || (video_pid != LUME_TS_PID_INVALID && video_pid == audio_pid)) {
        d->stats.ts_packets_malformed++;
        return;
    }
    if (d->video_pid != video_pid || d->video_codec != video_codec) {
        d->vps.len = d->sps.len = d->pps.len = 0u;
        d->video.active = false;
        d->need_irap = true;
    }
    if (d->audio_pid != audio_pid || d->audio_stream_type != audio_type) {
        d->audio.active = false;
    }
    d->video_pid = video_pid;
    d->video_codec = video_codec;
    d->audio_pid = audio_pid;
    d->audio_stream_type = audio_type;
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

static void flush_stream(LumeWfdMpegTsDemux *d, bool video, uint64_t now) {
    if (video) flush_video_pes(d, now);
    else flush_audio_pes(d);
}

static void push_pes(LumeWfdMpegTsDemux *d, bool video, const uint8_t *payload, size_t len,
                     bool pusi, uint8_t cc, uint64_t now) {
    Pes *pes = video ? &d->video : &d->audio;
    size_t limit = video ? LUME_WFD_MAX_VIDEO_AU_BYTES : LUME_WFD_MAX_AUDIO_PES_BYTES;
    if (pusi) {
        flush_stream(d, video, now);
        *pes = (Pes){.bytes = pes->bytes, .active = true, .cc = cc};
    } else if (!pes->active || pes->cc == cc) {
        return;
    } else if (((pes->cc + 1u) & 15u) != cc) {
        pes->active = false;
        if (video) d->need_irap = true;
        return;
    }
    pes->cc = cc;

    if (len > limit + PES_HEADER_MAX - pes->len) {
        d->stats.oversize_pes_dropped++;
        pes->active = false;
        if (video) d->need_irap = true;
        return;
    }
    memcpy(pes->bytes + pes->len, payload, len);
    pes->len += len;

    if (pes->offset == 0u) {
        if (pes->len < 9u || pes->len < 9u + (size_t)pes->bytes[8]) return;
        uint8_t stream_id = pes->bytes[3];
        bool type_ok = video ? (stream_id >= 0xE0u && stream_id <= 0xEFu)
                             : (stream_id == 0xBDu || (stream_id >= 0xC0u && stream_id <= 0xDFu));
        if (!type_ok ||
            parse_pes_header(pes->bytes, pes->len, &pes->has_pts, &pes->pts90,
                             &pes->bounded, &pes->expected, &pes->offset) != 0) {
            d->stats.malformed_pes_dropped++;
            pes->active = false;
            if (video) d->need_irap = true;
            return;
        }
        if (pes->has_pts) pes->pts_us = lume_wfd_pts_mapper_map(&d->program_pts, pes->pts90, now);
    }

    if (pes->bounded && pes->len - pes->offset >= pes->expected) {
        pes->len = pes->offset + pes->expected;
        flush_stream(d, video, now);
    } else if (pes->len - pes->offset > limit) {
        d->stats.oversize_pes_dropped++;
        pes->active = false;
        if (video) d->need_irap = true;
    }
}

static int process_one_ts_packet(LumeWfdMpegTsDemux *d,
                                 const uint8_t pkt[LUME_WFD_TS_PACKET_SIZE],
                                 uint64_t now_mono_us) {
    if (pkt[0] != LUME_WFD_TS_SYNC_BYTE) {
        d->stats.ts_packets_malformed++;
        return -EBADMSG;
    }
    if ((pkt[1] & 0x80u) != 0u || (pkt[3] & 0xC0u) != 0u) {
        /* Reject transport errors and scrambled packets before touching the PES. */
        d->stats.ts_packets_malformed++;
        return -EBADMSG;
    }

    bool pusi = (pkt[1] & 0x40u) != 0u;
    uint16_t pid = (uint16_t)(((uint16_t)(pkt[1] & 0x1Fu) << 8) | pkt[2]);
    uint8_t afc = (uint8_t)((pkt[3] >> 4) & 0x03u);

    size_t offset = 4u;
    if (afc == 0u) {
        d->stats.ts_packets_malformed++;
        return -EBADMSG;
    }
    if (afc >= 2u) {
        offset = 5u + (size_t)pkt[4];
        if (offset > LUME_WFD_TS_PACKET_SIZE ||
            (afc == 3u && offset == LUME_WFD_TS_PACKET_SIZE)) {
            d->stats.ts_packets_malformed++;
            return -EBADMSG;
        }
        if (pkt[4] != 0u && (pkt[5] & 0x80u) != 0u) {
            if (pid == d->video_pid) {
                d->video.active = false;
                d->need_irap = true;
            } else if (pid == d->audio_pid) {
                d->audio.active = false;
            }
        }
        if (afc == 2u) {
            d->stats.ts_packets_ok++;
            return 0;
        }
    }

    const uint8_t *payload = pkt + offset;
    size_t payload_len = LUME_WFD_TS_PACKET_SIZE - offset;
    d->stats.ts_packets_ok++;

    if (pid == LUME_TS_PID_PAT) {
        parse_pat(d, payload, payload_len, pusi);
    } else if (pid != LUME_TS_PID_INVALID && pid == d->pmt_pid) {
        parse_pmt(d, payload, payload_len, pusi);
    } else if (pid != LUME_TS_PID_INVALID && pid == d->video_pid) {
        push_pes(d, true, payload, payload_len, pusi, pkt[3] & 15u, now_mono_us);
    } else if (pid != LUME_TS_PID_INVALID && pid == d->audio_pid) {
        push_pes(d, false, payload, payload_len, pusi, pkt[3] & 15u, now_mono_us);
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
    d->video.bytes = malloc(LUME_WFD_MAX_VIDEO_AU_BYTES + PES_HEADER_MAX);
    d->audio.bytes = malloc(LUME_WFD_MAX_AUDIO_PES_BYTES + PES_HEADER_MAX);
    if (!d->video.bytes || !d->audio.bytes) {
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
    free(d->video.bytes);
    free(d->audio.bytes);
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
    d->vps.len = d->sps.len = d->pps.len = 0u;
    lume_wfd_mpegts_mark_discontinuity(d);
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
        if (rc != 0) {
            lume_wfd_mpegts_mark_discontinuity(d);
            if (first_err == 0) first_err = rc;
        }
    }
    return first_err;
}

static int push_ts_fragment(LumeWfdMpegTsDemux *d, const uint8_t *data, size_t len,
                            uint64_t now_us) {
    const size_t stride = LUME_WFD_TS_PACKET_SIZE;
    uint8_t bytes[sizeof(d->ts_tail) + LUME_WFD_RTP_MAX_DATAGRAM];
    size_t total = d->ts_tail_len + len;
    memcpy(bytes, d->ts_tail, d->ts_tail_len);
    memcpy(bytes + d->ts_tail_len, data, len);
    int status = 0;
    size_t pos = 0u;
    while (total - pos >= stride) {
        if (bytes[pos] != LUME_WFD_TS_SYNC_BYTE ||
            (!d->ts_aligned && total - pos > stride && bytes[pos + stride] != LUME_WFD_TS_SYNC_BYTE)) {
            if (d->ts_aligned) {
                d->stats.ts_packets_malformed++;
                lume_wfd_mpegts_mark_discontinuity(d);
                status = -EBADMSG;
            }
            ++pos;
            continue;
        }
        if (process_one_ts_packet(d, bytes + pos, now_us) != 0) {
            lume_wfd_mpegts_mark_discontinuity(d);
            status = -EBADMSG;
        } else {
            d->ts_aligned = true;
        }
        pos += stride;
    }
    d->ts_tail_len = total - pos;
    memcpy(d->ts_tail, bytes + pos, d->ts_tail_len);
    return status;
}

static int malformed_rtp(LumeWfdMpegTsDemux *d) {
    d->stats.rtp_packets_malformed++;
    lume_wfd_mpegts_mark_discontinuity(d);
    return -EBADMSG;
}

int lume_wfd_mpegts_push_rtp(LumeWfdMpegTsDemux *d,
                             const uint8_t *rtp_pkt,
                             size_t rtp_len,
                             uint64_t now_mono_us) {
    if (!d || !rtp_pkt) {
        return -EINVAL;
    }
    if (rtp_len < LUME_WFD_RTP_MIN_HEADER || rtp_len > LUME_WFD_RTP_MAX_DATAGRAM) {
        return malformed_rtp(d);
    }

    uint8_t ver = (uint8_t)((rtp_pkt[0] >> 6) & 0x03u);
    bool has_pad = (rtp_pkt[0] & 0x20u) != 0u;
    bool has_ext = (rtp_pkt[0] & 0x10u) != 0u;
    uint8_t csrc_count = rtp_pkt[0] & 0x0Fu;
    uint8_t pt = rtp_pkt[1] & 0x7Fu;

    if (ver != 2u || pt != LUME_WFD_RTP_PT_MP2T) {
        return malformed_rtp(d);
    }

    size_t hdr_len = LUME_WFD_RTP_MIN_HEADER + (size_t)csrc_count * 4u;
    if (hdr_len > rtp_len) {
        return malformed_rtp(d);
    }

    if (has_ext) {
        if (rtp_len - hdr_len < 4u) {
            return malformed_rtp(d);
        }
        uint16_t ext_words = lume_mc_get_be16(rtp_pkt + hdr_len + 2u);
        size_t ext_bytes = 4u + (size_t)ext_words * 4u;
        if (ext_bytes > rtp_len - hdr_len) {
            return malformed_rtp(d);
        }
        hdr_len += ext_bytes;
    }

    size_t payload_end = rtp_len;
    if (has_pad) {
        if (payload_end <= hdr_len) {
            return malformed_rtp(d);
        }
        uint8_t pad_len = rtp_pkt[payload_end - 1u];
        if (pad_len == 0u || (size_t)pad_len > payload_end - hdr_len) {
            return malformed_rtp(d);
        }
        payload_end -= (size_t)pad_len;
    }

    size_t ts_len = payload_end - hdr_len;
    if (ts_len == 0u) return malformed_rtp(d);

    uint32_t ssrc = lume_mc_get_be32(rtp_pkt + 8u);
    uint16_t seq = lume_mc_get_be16(rtp_pkt + 2u);
    if (d->have_rtp_seq) {
        if (ssrc != d->rtp_ssrc) return -EPROTO;
        uint16_t ahead = (uint16_t)(seq - (uint16_t)(d->last_rtp_seq + 1u));
        if (ahead >= 0x8000u) return -EAGAIN;  // Duplicate or late packet.
        if (ahead != 0u) {
            d->stats.rtp_seq_gaps++;
            lume_wfd_mpegts_mark_discontinuity(d);
        }
    }
    d->have_rtp_seq = true;
    d->rtp_ssrc = ssrc;
    d->last_rtp_seq = seq;
    d->stats.rtp_packets_ok++;

    return push_ts_fragment(d, rtp_pkt + hdr_len, ts_len, now_mono_us);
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
