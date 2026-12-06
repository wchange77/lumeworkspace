/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_AIRPLAY_LAU1_FRAME_H
#define LUME_AIRPLAY_LAU1_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LUME_LAU1_HEADER_SIZE 44u
#define LUME_LAU1_VERSION 1u
#define LUME_LAU1_TYPE_AU 1u
#define LUME_LAU1_CODEC_H264 1u
#define LUME_LAU1_CODEC_H265 2u
#define LUME_LAU1_FLAG_IRAP 1u
/* Matches LUME_AU_DEFAULT_MAX_AU in rtc/include/lume_au_receiver.h so frames never trigger oversize closes. */
#define LUME_LAU1_MAX_PAYLOAD (1024u * 1024u)

static inline void lume_put_be16(uint8_t *dst, uint16_t v) {
    dst[0] = (uint8_t)((v >> 8) & 0xffu);
    dst[1] = (uint8_t)(v & 0xffu);
}

static inline void lume_put_be32(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)((v >> 24) & 0xffu);
    dst[1] = (uint8_t)((v >> 16) & 0xffu);
    dst[2] = (uint8_t)((v >> 8) & 0xffu);
    dst[3] = (uint8_t)(v & 0xffu);
}

static inline void lume_put_be64(uint8_t *dst, uint64_t v) {
    dst[0] = (uint8_t)((v >> 56) & 0xffu);
    dst[1] = (uint8_t)((v >> 48) & 0xffu);
    dst[2] = (uint8_t)((v >> 40) & 0xffu);
    dst[3] = (uint8_t)((v >> 32) & 0xffu);
    dst[4] = (uint8_t)((v >> 24) & 0xffu);
    dst[5] = (uint8_t)((v >> 16) & 0xffu);
    dst[6] = (uint8_t)((v >> 8) & 0xffu);
    dst[7] = (uint8_t)(v & 0xffu);
}

/**
 * Builds a 44-byte big-endian LAU1 TCP access-unit frame header aligned with
 * rtc/include/lume_au_receiver.h and rtc/src/au_wire.c.
 */
static inline bool lume_lau1_build_header(
    uint8_t out[LUME_LAU1_HEADER_SIZE],
    uint32_t tile_id,
    uint32_t stream_id,
    uint64_t seq,
    uint64_t capture_ts_us,
    uint8_t codec,
    uint8_t flags,
    uint32_t payload_len
) {
    if (!out || tile_id == 0 || payload_len == 0 || payload_len > LUME_LAU1_MAX_PAYLOAD) {
        return false;
    }
    if ((flags & ~LUME_LAU1_FLAG_IRAP) != 0u) {
        return false;
    }
    if (codec != LUME_LAU1_CODEC_H264 && codec != LUME_LAU1_CODEC_H265) {
        return false;
    }
    out[0] = 'L';
    out[1] = 'A';
    out[2] = 'U';
    out[3] = '1';
    out[4] = LUME_LAU1_VERSION;
    out[5] = LUME_LAU1_TYPE_AU;
    out[6] = codec;
    out[7] = flags;
    lume_put_be32(out + 8, tile_id);
    lume_put_be32(out + 12, stream_id);
    lume_put_be64(out + 16, seq);
    lume_put_be64(out + 24, capture_ts_us);
    lume_put_be32(out + 32, payload_len);
    lume_put_be16(out + 36, 0u);  /* frag_index */
    lume_put_be16(out + 38, 1u);  /* frag_count = 1 for TCP single-AU framing */
    lume_put_be16(out + 40, 0u);  /* frag_size = 0 when frag_count == 1 */
    lume_put_be16(out + 42, 0u);  /* reserved */
    return true;
}

static inline bool lume_lau1_is_param_nal(uint8_t codec, uint8_t hdr) {
    if (codec == LUME_LAU1_CODEC_H264) {
        uint8_t t = hdr & 0x1fu;
        return t == 7u || t == 8u;
    }
    if (codec == LUME_LAU1_CODEC_H265) {
        uint8_t t = (hdr >> 1) & 0x3fu;
        return t == 32u || t == 33u || t == 34u;
    }
    return false;
}

static inline bool lume_lau1_is_irap_nal(uint8_t codec, uint8_t hdr) {
    if (codec == LUME_LAU1_CODEC_H264) {
        return (hdr & 0x1fu) == 5u;
    }
    if (codec == LUME_LAU1_CODEC_H265) {
        uint8_t t = (hdr >> 1) & 0x3fu;
        return t >= 16u && t <= 21u; /* BLA/IDR/CRA IRAP NAL unit types */
    }
    return false;
}

static inline bool lume_lau1_is_vcl_nal(uint8_t codec, uint8_t hdr) {
    if (codec == LUME_LAU1_CODEC_H264) {
        uint8_t t = hdr & 0x1fu;
        return t >= 1u && t <= 5u;
    }
    if (codec == LUME_LAU1_CODEC_H265) {
        uint8_t t = (hdr >> 1) & 0x3fu;
        return t <= 31u;
    }
    return false;
}

static inline size_t lume_lau1_find_start_code(const uint8_t *data, size_t len, size_t from, size_t *out_sc_len) {
    for (size_t i = from; i + 2 < len; i++) {
        if (data[i] == 0x00u && data[i + 1] == 0x00u) {
            if (data[i + 2] == 0x01u) {
                if (out_sc_len) *out_sc_len = 3u;
                return i;
            }
            if (i + 3 < len && data[i + 2] == 0x00u && data[i + 3] == 0x01u) {
                if (out_sc_len) *out_sc_len = 4u;
                return i;
            }
        }
    }
    if (out_sc_len) *out_sc_len = 0u;
    return len;
}

/**
 * Inspects Annex-B start codes in [data, data + len) and returns true if the
 * access unit carries an actual VCL IDR/IRAP slice NAL unit.
 */
static inline bool lume_lau1_detect_irap(uint8_t codec, const uint8_t *data, size_t len) {
    if (!data || len < 4) {
        return false;
    }
    size_t pos = 0;
    while (pos < len) {
        size_t sc = 0;
        size_t start = lume_lau1_find_start_code(data, len, pos, &sc);
        if (sc == 0u || start + sc >= len) break;
        if (lume_lau1_is_irap_nal(codec, data[start + sc])) {
            return true;
        }
        pos = start + sc + 1u;
    }
    return false;
}

/**
 * Returns true if the Annex-B buffer contains at least one codec parameter set
 * (H.264 SPS/PPS or H.265 VPS/SPS/PPS).
 */
static inline bool lume_lau1_has_param_sets(uint8_t codec, const uint8_t *data, size_t len) {
    if (!data || len < 4) {
        return false;
    }
    size_t pos = 0;
    while (pos < len) {
        size_t sc = 0;
        size_t start = lume_lau1_find_start_code(data, len, pos, &sc);
        if (sc == 0u || start + sc >= len) break;
        if (lume_lau1_is_param_nal(codec, data[start + sc])) {
            return true;
        }
        pos = start + sc + 1u;
    }
    return false;
}

/**
 * Returns true if the Annex-B buffer contains at least one VCL coded slice NAL unit
 * (H.264 types 1..5 or H.265 types 0..31). Parameter-set-only packets return false.
 */
static inline bool lume_lau1_has_vcl(uint8_t codec, const uint8_t *data, size_t len) {
    if (!data || len < 4) {
        return false;
    }
    size_t pos = 0;
    while (pos < len) {
        size_t sc = 0;
        size_t start = lume_lau1_find_start_code(data, len, pos, &sc);
        if (sc == 0u || start + sc >= len) break;
        if (lume_lau1_is_vcl_nal(codec, data[start + sc])) {
            return true;
        }
        pos = start + sc + 1u;
    }
    return false;
}

/**
 * Extracts all Annex-B parameter-set NAL units (with their start codes) from
 * [data, data + len) into out[0..out_cap). Returns true if at least one parameter
 * set was extracted and fit inside out_cap.
 */
static inline bool lume_lau1_extract_param_sets(
    uint8_t codec,
    const uint8_t *data,
    size_t len,
    uint8_t *out,
    size_t out_cap,
    size_t *out_len
) {
    if (!data || !out || !out_len || len < 4 || out_cap == 0) {
        return false;
    }
    size_t written = 0;
    size_t pos = 0;
    while (pos < len) {
        size_t sc = 0;
        size_t start = lume_lau1_find_start_code(data, len, pos, &sc);
        if (sc == 0u || start + sc >= len) break;
        size_t next_sc = 0;
        size_t next = lume_lau1_find_start_code(data, len, start + sc, &next_sc);
        if (lume_lau1_is_param_nal(codec, data[start + sc])) {
            size_t nal_bytes = next - start;
            if (written + nal_bytes > out_cap) {
                return false;
            }
            memcpy(out + written, data + start, nal_bytes);
            written += nal_bytes;
        }
        pos = next;
    }
    if (written == 0) {
        return false;
    }
    *out_len = written;
    return true;
}

/**
 * Escapes arbitrary UTF-8 bytes into a safe JSON string body (without surrounding quotes).
 * Always NUL-terminates dst when dst_cap > 0 and never splits a multibyte UTF-8 sequence.
 */
static inline size_t lume_airplay_json_escape(char *dst, size_t dst_cap, const char *src, size_t src_len) {
    if (!dst || dst_cap == 0) {
        return 0;
    }
    size_t out = 0;
    size_t i = 0;
    while (i < src_len && out + 1 < dst_cap) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (out + 2 >= dst_cap) break;
            dst[out++] = '\\';
            dst[out++] = (char)c;
            i++;
        } else if (c == '\n') {
            if (out + 2 >= dst_cap) break;
            dst[out++] = '\\';
            dst[out++] = 'n';
            i++;
        } else if (c == '\r') {
            if (out + 2 >= dst_cap) break;
            dst[out++] = '\\';
            dst[out++] = 'r';
            i++;
        } else if (c == '\t') {
            if (out + 2 >= dst_cap) break;
            dst[out++] = '\\';
            dst[out++] = 't';
            i++;
        } else if (c < 0x20u) {
            if (out + 6 >= dst_cap) break;
            out += (size_t)snprintf(dst + out, dst_cap - out, "\\u%04x", (unsigned int)c);
            i++;
        } else if (c >= 0x80u) {
            size_t seq_len = 1u;
            if ((c & 0xE0u) == 0xC0u) seq_len = 2u;
            else if ((c & 0xF0u) == 0xE0u) seq_len = 3u;
            else if ((c & 0xF8u) == 0xF0u) seq_len = 4u;
            if (i + seq_len > src_len) {
                i++;
                continue;
            }
            if (out + seq_len >= dst_cap) break;
            for (size_t k = 0; k < seq_len; k++) {
                dst[out++] = src[i + k];
            }
            i += seq_len;
        } else {
            dst[out++] = (char)c;
            i++;
        }
    }
    dst[out] = '\0';
    return out;
}

/**
 * Parses a stdin control command of the form "PORT <0..65535>" (optional CR/LF).
 */
static inline bool lume_airplay_parse_port_cmd(const char *line, uint16_t *out_port) {
    if (!line || !out_port) {
        return false;
    }
    if (strncmp(line, "PORT ", 5) != 0) {
        return false;
    }
    const char *p = line + 5;
    if (*p < '0' || *p > '9') {
        return false;
    }
    unsigned long val = 0;
    while (*p >= '0' && *p <= '9') {
        val = val * 10ul + (unsigned long)(*p - '0');
        if (val > 65535ul) {
            return false;
        }
        p++;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p != '\0') {
        return false;
    }
    *out_port = (uint16_t)val;
    return true;
}

/* Bounded GOP catch-up buffer holding the latest IRAP (index 0) plus any subsequent
 * P-frames received before the loopback media receiver connects. Because AirPlay
 * Mirroring uses an open-ended GOP without PLI/IDR feedback, replaying [IRAP, P1..Pk]
 * preserves an unbroken H.264/H.265 reference chain across the startup handshake. */
#define LUME_AIRPLAY_MAX_GOP_FRAMES 300u
#define LUME_AIRPLAY_MAX_GOP_BYTES (16u * 1024u * 1024u)

typedef struct {
    uint8_t *data;
    size_t len;
    uint8_t codec;
    bool irap;
    uint64_t ts_us;
    uint64_t media_pts_us;
} lume_gop_frame_t;

typedef struct {
    lume_gop_frame_t *frames;
    size_t count;
    size_t cap;
    size_t total_bytes;
    bool tail_dropped;
} lume_gop_cache_t;

static inline void lume_gop_cache_clear(lume_gop_cache_t *c) {
    if (!c) return;
    for (size_t i = 0; i < c->count; i++) {
        free(c->frames[i].data);
        c->frames[i].data = NULL;
    }
    c->count = 0;
    c->total_bytes = 0;
    c->tail_dropped = false;
}

static inline void lume_gop_cache_destroy(lume_gop_cache_t *c) {
    if (!c) return;
    lume_gop_cache_clear(c);
    free(c->frames);
    c->frames = NULL;
    c->cap = 0;
}

static inline void lume_gop_cache_clear_tail(lume_gop_cache_t *c) {
    if (!c || c->count <= 1u) return;
    for (size_t i = 1u; i < c->count; i++) {
        free(c->frames[i].data);
        c->frames[i].data = NULL;
    }
    c->count = 1u;
    c->total_bytes = c->frames[0].len;
}

static inline bool lume_gop_cache_push_copy_pts(
    lume_gop_cache_t *c,
    uint8_t codec,
    bool irap,
    uint64_t ts_us,
    uint64_t media_pts_us,
    const uint8_t *prefix,
    size_t prefix_len,
    const uint8_t *data,
    size_t len
) {
    if (!c || !data || len == 0 || (prefix_len > 0u && !prefix) ||
        prefix_len > LUME_LAU1_MAX_PAYLOAD || len > LUME_LAU1_MAX_PAYLOAD - prefix_len) {
        return false;
    }
    size_t total_len = prefix_len + len;
    if (c->count >= c->cap) {
        size_t next_cap = c->cap == 0 ? 16u : c->cap * 2u;
        if (next_cap > LUME_AIRPLAY_MAX_GOP_FRAMES) next_cap = LUME_AIRPLAY_MAX_GOP_FRAMES;
        if (next_cap <= c->count) return false;
        lume_gop_frame_t *grown = (lume_gop_frame_t *)realloc(c->frames, next_cap * sizeof(*grown));
        if (!grown) return false;
        c->frames = grown;
        c->cap = next_cap;
    }
    uint8_t *copy = (uint8_t *)malloc(total_len);
    if (!copy) return false;
    if (prefix_len > 0 && prefix) {
        memcpy(copy, prefix, prefix_len);
    }
    memcpy(copy + prefix_len, data, len);
    c->frames[c->count].data = copy;
    c->frames[c->count].len = total_len;
    c->frames[c->count].codec = codec;
    c->frames[c->count].irap = irap;
    c->frames[c->count].ts_us = ts_us;
    c->frames[c->count].media_pts_us = media_pts_us;
    c->count++;
    c->total_bytes += total_len;
    return true;
}

static inline bool lume_gop_cache_push_copy(
    lume_gop_cache_t *c,
    uint8_t codec,
    bool irap,
    uint64_t ts_us,
    const uint8_t *prefix,
    size_t prefix_len,
    const uint8_t *data,
    size_t len
) {
    return lume_gop_cache_push_copy_pts(c, codec, irap, ts_us, ts_us, prefix, prefix_len, data, len);
}

static inline bool lume_gop_cache_set_irap_pts(
    lume_gop_cache_t *c,
    uint8_t codec,
    uint64_t ts_us,
    uint64_t media_pts_us,
    const uint8_t *prefix,
    size_t prefix_len,
    const uint8_t *data,
    size_t len
) {
    if (!c) return false;
    lume_gop_cache_clear(c);
    return lume_gop_cache_push_copy_pts(c, codec, true, ts_us, media_pts_us, prefix, prefix_len, data, len);
}

static inline bool lume_gop_cache_set_irap(
    lume_gop_cache_t *c,
    uint8_t codec,
    uint64_t ts_us,
    const uint8_t *prefix,
    size_t prefix_len,
    const uint8_t *data,
    size_t len
) {
    return lume_gop_cache_set_irap_pts(c, codec, ts_us, ts_us, prefix, prefix_len, data, len);
}

static inline bool lume_gop_cache_append_pframe_pts(
    lume_gop_cache_t *c,
    uint8_t codec,
    uint64_t ts_us,
    uint64_t media_pts_us,
    const uint8_t *data,
    size_t len
) {
    if (!c || c->count == 0 || !data || len == 0) return false;
    if (c->tail_dropped || c->frames[0].codec != codec ||
        c->count >= LUME_AIRPLAY_MAX_GOP_FRAMES ||
        len > LUME_LAU1_MAX_PAYLOAD ||
        len > LUME_AIRPLAY_MAX_GOP_BYTES ||
        c->total_bytes > LUME_AIRPLAY_MAX_GOP_BYTES - len) {
        c->tail_dropped = true;
        lume_gop_cache_clear_tail(c);
        return false;
    }
    if (!lume_gop_cache_push_copy_pts(c, codec, false, ts_us, media_pts_us, NULL, 0u, data, len)) {
        c->tail_dropped = true;
        lume_gop_cache_clear_tail(c);
        return false;
    }
    return true;
}

static inline bool lume_gop_cache_append_pframe(
    lume_gop_cache_t *c,
    uint8_t codec,
    uint64_t ts_us,
    const uint8_t *data,
    size_t len
) {
    return lume_gop_cache_append_pframe_pts(c, codec, ts_us, ts_us, data, len);
}

#endif /* LUME_AIRPLAY_LAU1_FRAME_H */
