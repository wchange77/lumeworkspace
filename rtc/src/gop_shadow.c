/* SPDX-License-Identifier: GPL-3.0-only */
/* Bounded 1-GOP shadow buffer implementation (portable C11). */

#include "lume_gop_shadow.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "lume_annexb.h"
#include "lume_rtc_wire.h"

struct LumeGopShadow {
    size_t max_bytes;
    uint8_t* buf;
    size_t cap;
    size_t used;
    LumeGopShadowFrame frames[LUME_GOP_SHADOW_MAX_FRAMES];
    uint32_t count;
    uint64_t last_seq;
    bool overflowed;
    uint8_t param_buf[LUME_GOP_SHADOW_MAX_PARAM_BYTES];
    size_t param_len;
    LumeGopShadowStats st;
};

static bool au_has_param_sets(const uint8_t* au, size_t len, uint32_t codec) {
    size_t i = 0;
    while (len - i >= 3) {
        if (au[i + 2] > 1) {
            i += 3;
            continue;
        }
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) {
            size_t p = i + 3;
            if (p < len) {
                if (codec == LUME_CODEC_H265) {
                    if (len - p >= 2) {
                        int t = (au[p] >> 1) & 0x3f;
                        if (t == 32 || t == 33 || t == 34) {
                            return true;
                        }
                    }
                } else if (codec == LUME_CODEC_H264) {
                    int t = au[p] & 0x1f;
                    if (t == 7 || t == 8) {
                        return true;
                    }
                }
            }
            i += 3;
            continue;
        }
        i++;
    }
    return false;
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
        if (len <= LUME_GOP_SHADOW_MAX_PARAM_BYTES && len <= s->max_bytes) {
            memcpy(s->param_buf, au, len);
            s->param_len = len;
        }
        return 0;
    }

    bool is_key = lume_annexb_is_key(au, len, codec);
    if (is_key) {
        bool need_prefix = (s->param_len > 0) && !au_has_param_sets(au, len, codec);
        size_t prefix_len = need_prefix ? s->param_len : 0;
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
        if (prefix_len > 0) {
            memcpy(s->buf, s->param_buf, prefix_len);
        }
        memcpy(s->buf + prefix_len, au, len);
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
