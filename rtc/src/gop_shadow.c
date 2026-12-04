/* SPDX-License-Identifier: GPL-3.0-only */
/* Bounded 1-GOP shadow buffer implementation (portable C11). */

#include "lume_gop_shadow.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "lume_annexb.h"
#include "lume_rtc_wire.h"

#define PARAM_BIT_VPS (1u << 0)
#define PARAM_BIT_SPS (1u << 1)
#define PARAM_BIT_PPS (1u << 2)

struct LumeGopShadow {
    size_t max_bytes;
    uint8_t* buf;
    size_t cap;
    size_t used;
    LumeGopShadowFrame frames[LUME_GOP_SHADOW_MAX_FRAMES];
    uint32_t count;
    uint64_t last_seq;
    bool overflowed;
    uint32_t param_codec;
    uint8_t vps_buf[LUME_GOP_SHADOW_MAX_PARAM_BYTES];
    size_t vps_len;
    uint8_t sps_buf[LUME_GOP_SHADOW_MAX_PARAM_BYTES];
    size_t sps_len;
    uint8_t pps_buf[LUME_GOP_SHADOW_MAX_PARAM_BYTES];
    size_t pps_len;
    LumeGopShadowStats st;
};

static bool find_next_sc(const uint8_t* au, size_t len, size_t pos, size_t* sc_start, size_t* hdr_pos) {
    for (size_t i = pos; i + 2u < len; ++i) {
        if (au[i] == 0u && au[i + 1u] == 0u) {
            if (au[i + 2u] == 1u) {
                *sc_start = i;
                *hdr_pos = i + 3u;
                return true;
            }
            if (i + 3u < len && au[i + 2u] == 0u && au[i + 3u] == 1u) {
                *sc_start = i;
                *hdr_pos = i + 4u;
                return true;
            }
        }
    }
    return false;
}

static uint32_t nalu_param_bit(const uint8_t* au, size_t hdr_pos, size_t nalu_end, uint32_t codec) {
    if (hdr_pos >= nalu_end) {
        return 0u;
    }
    if (codec == LUME_CODEC_H265) {
        if (nalu_end - hdr_pos < 2u) {
            return 0u;
        }
        int t = (au[hdr_pos] >> 1) & 0x3f;
        if (t == 32) {
            return PARAM_BIT_VPS;
        }
        if (t == 33) {
            return PARAM_BIT_SPS;
        }
        if (t == 34) {
            return PARAM_BIT_PPS;
        }
        return 0u;
    }
    if (codec == LUME_CODEC_H264) {
        int t = au[hdr_pos] & 0x1f;
        if (t == 7) {
            return PARAM_BIT_SPS;
        }
        if (t == 8) {
            return PARAM_BIT_PPS;
        }
    }
    return 0u;
}

static uint32_t au_param_mask(const uint8_t* au, size_t len, uint32_t codec) {
    uint32_t mask = 0u;
    size_t sc = 0u, hdr = 0u;
    if (!find_next_sc(au, len, 0u, &sc, &hdr)) {
        return 0u;
    }
    for (;;) {
        size_t next_sc = 0u, next_hdr = 0u;
        bool has_next = find_next_sc(au, len, hdr, &next_sc, &next_hdr);
        size_t end = has_next ? next_sc : len;
        mask |= nalu_param_bit(au, hdr, end, codec);
        if (!has_next) {
            break;
        }
        sc = next_sc;
        hdr = next_hdr;
    }
    return mask;
}

static void reset_param_cache(LumeGopShadow* s, uint32_t codec) {
    s->param_codec = codec;
    s->vps_len = 0u;
    s->sps_len = 0u;
    s->pps_len = 0u;
}

static void store_param_slot(LumeGopShadow* s, uint8_t* dst, size_t* dst_len,
                             size_t other_bytes, const uint8_t* src, size_t nlen) {
    if (nlen == 0u || nlen > LUME_GOP_SHADOW_MAX_PARAM_BYTES ||
        other_bytes > LUME_GOP_SHADOW_MAX_PARAM_BYTES - nlen ||
        other_bytes + nlen > s->max_bytes) {
        return;
    }
    memcpy(dst, src, nlen);
    *dst_len = nlen;
}

static void cache_param_nalus(LumeGopShadow* s, uint32_t codec, const uint8_t* au, size_t len) {
    if (s->param_codec != codec) {
        reset_param_cache(s, codec);
    }
    size_t sc = 0u, hdr = 0u;
    if (!find_next_sc(au, len, 0u, &sc, &hdr)) {
        return;
    }
    for (;;) {
        size_t next_sc = 0u, next_hdr = 0u;
        bool has_next = find_next_sc(au, len, hdr, &next_sc, &next_hdr);
        size_t end = has_next ? next_sc : len;
        uint32_t bit = nalu_param_bit(au, hdr, end, codec);
        size_t nlen = end - sc;
        if (bit == PARAM_BIT_VPS) {
            store_param_slot(s, s->vps_buf, &s->vps_len, s->sps_len + s->pps_len, au + sc, nlen);
        } else if (bit == PARAM_BIT_SPS) {
            store_param_slot(s, s->sps_buf, &s->sps_len, s->vps_len + s->pps_len, au + sc, nlen);
        } else if (bit == PARAM_BIT_PPS) {
            store_param_slot(s, s->pps_buf, &s->pps_len, s->vps_len + s->sps_len, au + sc, nlen);
        }
        if (!has_next) {
            break;
        }
        sc = next_sc;
        hdr = next_hdr;
    }
}

static int ensure_cap(LumeGopShadow* s, size_t needed) {
    if (needed > s->max_bytes) {
        return -ENOSPC;
    }
    if (needed <= s->cap) {
        return 0;
    }
    size_t nc = s->cap != 0 ? s->cap : 65536u;
    while (nc < needed) {
        if (nc > s->max_bytes / 2u) {
            nc = s->max_bytes;
            break;
        }
        nc *= 2u;
    }
    if (nc > s->max_bytes) {
        nc = s->max_bytes;
    }
    uint8_t* nb = realloc(s->buf, nc);
    if (nb == NULL) {
        return -ENOMEM;
    }
    s->buf = nb;
    s->cap = nc;
    return 0;
}

int lume_gop_shadow_create(size_t max_bytes, LumeGopShadow** out) {
    if (out == NULL || max_bytes > LUME_GOP_SHADOW_MAX_BYTES) {
        return -EINVAL;
    }
    *out = NULL;
    LumeGopShadow* s = calloc(1, sizeof *s);
    if (s == NULL) {
        return -ENOMEM;
    }
    s->max_bytes = max_bytes != 0 ? max_bytes : LUME_GOP_SHADOW_MAX_BYTES;
    s->st.max_bytes = s->max_bytes;
    *out = s;
    return 0;
}

void lume_gop_shadow_destroy(LumeGopShadow* s) {
    if (s == NULL) {
        return;
    }
    free(s->buf);
    free(s);
}

void lume_gop_shadow_clear(LumeGopShadow* s) {
    if (s == NULL) {
        return;
    }
    s->count = 0;
    s->used = 0;
    s->overflowed = false;
    reset_param_cache(s, 0u);
    s->st.frame_count = 0;
    s->st.bytes_used = 0;
}

int lume_gop_shadow_push(LumeGopShadow* s, uint32_t codec, uint64_t seq,
                         uint64_t capture_ts_us, uint64_t media_pts_us,
                         const uint8_t* au, size_t len) {
    if (s == NULL || au == NULL || len == 0 ||
        (codec != LUME_CODEC_H264 && codec != LUME_CODEC_H265)) {
        return -EINVAL;
    }

    if (lume_annexb_is_param_only(au, len, codec)) {
        cache_param_nalus(s, codec, au, len);
        if (s->count > 0) {
            if (seq == s->last_seq + 1u) {
                s->last_seq = seq;
            } else {
                s->count = 0;
                s->used = 0;
                s->st.frame_count = 0;
                s->st.bytes_used = 0;
                s->st.frames_dropped_gap++;
            }
        }
        return 0;
    }

    bool is_key = lume_annexb_is_key(au, len, codec);
    if (is_key) {
        if (s->param_codec != codec) {
            reset_param_cache(s, codec);
        }
        uint32_t have = au_param_mask(au, len, codec);
        uint32_t required = (codec == LUME_CODEC_H265)
                                ? (PARAM_BIT_VPS | PARAM_BIT_SPS | PARAM_BIT_PPS)
                                : (PARAM_BIT_SPS | PARAM_BIT_PPS);
        uint32_t missing = required & ~have;
        bool add_vps = ((missing & PARAM_BIT_VPS) != 0u) && s->vps_len > 0u;
        bool add_sps = ((missing & PARAM_BIT_SPS) != 0u) && s->sps_len > 0u;
        bool add_pps = ((missing & PARAM_BIT_PPS) != 0u) && s->pps_len > 0u;
        size_t prefix_len = (add_vps ? s->vps_len : 0u) +
                            (add_sps ? s->sps_len : 0u) +
                            (add_pps ? s->pps_len : 0u);
        if (s->count > 0) {
            s->st.gops_overwritten++;
        }
        s->count = 0;
        s->used = 0;
        s->overflowed = false;

        if (len > s->max_bytes || prefix_len > s->max_bytes - len) {
            s->overflowed = true;
            s->st.gops_overflow_dropped++;
            s->st.frames_dropped_overflow++;
            s->st.frame_count = 0;
            s->st.bytes_used = 0;
            return -ENOSPC;
        }
        size_t total = prefix_len + len;
        int rc = ensure_cap(s, total);
        if (rc != 0) {
            s->overflowed = true;
            s->st.gops_overflow_dropped++;
            s->st.frames_dropped_overflow++;
            s->st.frame_count = 0;
            s->st.bytes_used = 0;
            return rc;
        }
        size_t pos = 0u;
        if (add_vps) {
            memcpy(s->buf + pos, s->vps_buf, s->vps_len);
            pos += s->vps_len;
        }
        if (add_sps) {
            memcpy(s->buf + pos, s->sps_buf, s->sps_len);
            pos += s->sps_len;
        }
        if (add_pps) {
            memcpy(s->buf + pos, s->pps_buf, s->pps_len);
            pos += s->pps_len;
        }
        memcpy(s->buf + pos, au, len);
        if (have != 0u) {
            cache_param_nalus(s, codec, au, len);
        }
        s->frames[0] = (LumeGopShadowFrame){
            .seq = seq,
            .capture_ts_us = capture_ts_us,
            .media_pts_us = media_pts_us,
            .offset = 0,
            .len = total,
            .is_key = true,
        };
        s->count = 1;
        s->used = total;
        s->last_seq = seq;
        s->st.gops_started++;
        s->st.frames_recorded++;
        s->st.frame_count = s->count;
        s->st.bytes_used = s->used;
        return 0;
    }

    if (s->count == 0) {
        if (s->overflowed) {
            s->st.frames_dropped_overflow++;
        } else {
            s->st.frames_dropped_no_idr++;
        }
        return 0;
    }

    if (seq != s->last_seq + 1u) {
        /* Sequence gap breaks GOP reference chain: drop incomplete GOP cleanly. */
        s->count = 0;
        s->used = 0;
        s->st.frame_count = 0;
        s->st.bytes_used = 0;
        s->st.frames_dropped_gap++;
        return 0;
    }

    if (s->count >= LUME_GOP_SHADOW_MAX_FRAMES || len > s->max_bytes - s->used) {
        /* Hard 4 MiB / frame-count bound: discard GOP safely without OOM. */
        s->count = 0;
        s->used = 0;
        s->overflowed = true;
        s->st.gops_overflow_dropped++;
        s->st.frames_dropped_overflow++;
        s->st.frame_count = 0;
        s->st.bytes_used = 0;
        return -ENOSPC;
    }

    size_t next_used = s->used + len;
    int rc = ensure_cap(s, next_used);
    if (rc != 0) {
        s->count = 0;
        s->used = 0;
        s->overflowed = true;
        s->st.gops_overflow_dropped++;
        s->st.frames_dropped_overflow++;
        s->st.frame_count = 0;
        s->st.bytes_used = 0;
        return rc;
    }

    memcpy(s->buf + s->used, au, len);
    s->frames[s->count] = (LumeGopShadowFrame){
        .seq = seq,
        .capture_ts_us = capture_ts_us,
        .media_pts_us = media_pts_us,
        .offset = s->used,
        .len = len,
        .is_key = false,
    };
    s->count++;
    s->used = next_used;
    s->last_seq = seq;
    s->st.frames_recorded++;
    s->st.frame_count = s->count;
    s->st.bytes_used = s->used;
    return 0;
}

bool lume_gop_shadow_has_gop(const LumeGopShadow* s) {
    return s != NULL && s->count > 0 && s->frames[0].is_key;
}

int lume_gop_shadow_snapshot(LumeGopShadow* s, LumeGopShadowSnapshot* out) {
    if (s == NULL || out == NULL) {
        return -EINVAL;
    }
    memset(out, 0, sizeof *out);
    if (s->count == 0 || s->used == 0 || !s->frames[0].is_key) {
        return -ENOENT;
    }
    uint8_t* data = malloc(s->used);
    LumeGopShadowFrame* frames = malloc((size_t)s->count * sizeof *frames);
    if (data == NULL || frames == NULL) {
        free(data);
        free(frames);
        return -ENOMEM;
    }
    memcpy(data, s->buf, s->used);
    memcpy(frames, s->frames, (size_t)s->count * sizeof *frames);
    out->data = data;
    out->frames = frames;
    out->count = s->count;
    out->target_seq = s->frames[s->count - 1u].seq;
    s->st.catchups_triggered++;
    s->st.catchup_frames_replayed += s->count;
    return 0;
}

void lume_gop_shadow_snapshot_free(LumeGopShadowSnapshot* snap) {
    if (snap == NULL) {
        return;
    }
    free(snap->data);
    free(snap->frames);
    memset(snap, 0, sizeof *snap);
}

void lume_gop_shadow_get_stats(const LumeGopShadow* s, LumeGopShadowStats* out) {
    if (s == NULL || out == NULL) {
        return;
    }
    *out = s->st;
}
