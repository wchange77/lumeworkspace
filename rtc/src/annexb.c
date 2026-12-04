/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_annexb.h"

#include <limits.h>
#include <stdlib.h>

typedef struct NalInfo {
    bool vcl;
    bool irap;
    bool first_slice; /* first slice of a new picture */
    bool au_prefix;   /* NAL type that may only open an AU (AUD, parameter sets, prefix SEI) */
} NalInfo;

/* Returns the index of the payload byte after the next start code at or after
 * i and sets *sc to the start code's first byte (a leading zero of a 4-byte
 * code included); returns len and sets *sc = len when there is none. */
static size_t next_nal(const uint8_t* b, size_t len, size_t i, size_t* sc) {
    while (len - i >= 3) {
        if (b[i + 2] > 1) { /* no start code can begin at i, i+1 or i+2 */
            i += 3;
            continue;
        }
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) {
            *sc = (i > 0 && b[i - 1] == 0) ? i - 1 : i;
            return i + 3;
        }
        ++i;
    }
    *sc = len;
    return len;
}

static NalInfo classify(const uint8_t* p, size_t n, uint32_t codec) {
    NalInfo r = {false, false, false, false};
    if (codec == LUME_CODEC_H265) {
        if (n < 3) {
            return r;
        }
        int t = (p[0] >> 1) & 0x3f;
        r.vcl = t < 32;
        r.irap = t >= 16 && t <= 21 && (p[0] & 0x80) == 0 && (p[1] & 7) != 0;
        r.first_slice = r.vcl && (p[2] & 0x80) != 0; /* first_slice_segment_in_pic_flag */
        r.au_prefix = (t >= 32 && t <= 35) || t == 39 || (t >= 41 && t <= 44) ||
                      (t >= 48 && t <= 55);
    } else {
        if (n < 2) {
            return r;
        }
        int t = p[0] & 0x1f;
        r.vcl = t >= 1 && t <= 5;
        r.irap = t == 5 && (p[0] & 0x80) == 0 && (p[0] & 0x60) != 0;
        r.first_slice = r.vcl && (p[1] & 0x80) != 0; /* first_mb_in_slice == 0 */
        r.au_prefix = (t >= 6 && t <= 9) || (t >= 14 && t <= 18);
    }
    return r;
}

static bool push(LumeAu** v, size_t* cap, long* n, LumeAu au) {
    if (*n == LONG_MAX) {
        return false;
    }
    if ((size_t)*n == *cap) {
        size_t nc = *cap ? *cap * 2 : 256;
        if (nc <= *cap || nc > SIZE_MAX / sizeof **v) {
            return false;
        }
        LumeAu* nv = realloc(*v, nc * sizeof **v);
        if (nv == NULL) {
            return false;
        }
        *v = nv;
        *cap = nc;
    }
    (*v)[(*n)++] = au;
    return true;
}

long lume_annexb_split(const uint8_t* buf, size_t len, uint32_t codec, LumeAu** out) {
    LumeAu* v = NULL;
    size_t cap = 0;
    long n = 0;
    *out = NULL;
    if (buf == NULL) {
        return 0;
    }

    size_t sc;
    size_t p = next_nal(buf, len, 0, &sc);
    bool open = false;
    bool has_vcl = false;
    LumeAu cur = {0, 0, false};
    while (p < len) {
        size_t next_sc;
        size_t np = next_nal(buf, len, p, &next_sc);
        NalInfo ni = classify(buf + p, next_sc - p, codec);
        if (!open || (has_vcl && (ni.au_prefix || ni.first_slice))) {
            if (open) {
                cur.len = sc - cur.off;
                if (!push(&v, &cap, &n, cur)) {
                    free(v);
                    return -1;
                }
            }
            cur.off = sc;
            cur.key = false;
            open = true;
            has_vcl = false;
        }
        if (ni.vcl) {
            if (!has_vcl) {
                cur.key = ni.irap;
            }
            has_vcl = true;
        }
        sc = next_sc;
        p = np;
    }
    if (open) {
        cur.len = len - cur.off;
        if (!push(&v, &cap, &n, cur)) {
            free(v);
            return -1;
        }
    }
    *out = v;
    return n;
}

bool lume_annexb_is_key(const uint8_t* au, size_t len, uint32_t codec) {
    if (au == NULL) {
        return false;
    }
    size_t sc;
    size_t p = next_nal(au, len, 0, &sc);
    while (p < len) {
        size_t next_sc;
        size_t np = next_nal(au, len, p, &next_sc);
        NalInfo ni = classify(au + p, next_sc - p, codec);
        if (ni.vcl) {
            return ni.irap;
        }
        p = np;
    }
    return false;
}

bool lume_annexb_is_nonref(const uint8_t* au, size_t len, uint32_t codec) {
    if (au == NULL || len == 0) {
        return false;
    }
    bool saw_vcl = false;
    size_t sc;
    size_t p = next_nal(au, len, 0, &sc);
    while (p < len) {
        size_t next_sc;
        size_t np = next_nal(au, len, p, &next_sc);
        size_t n = next_sc - p;
        const uint8_t* nal = au + p;
        if (codec == LUME_CODEC_H265) {
            if (n < 2) {
                return false;
            }
            int t = (nal[0] >> 1) & 0x3f;
            if (t == 32 || t == 33 || t == 34) {
                return false; /* VPS/SPS/PPS must never be dropped */
            }
            if (t < 32) {
                bool forbidden = (nal[0] & 0x80) != 0;
                bool bad_tid = (nal[1] & 7) == 0;
                bool nonref_type = (t == 0 || t == 2 || t == 4 || t == 6 || t == 8);
                if (forbidden || bad_tid || !nonref_type) {
                    return false;
                }
                saw_vcl = true;
            }
        } else if (codec == LUME_CODEC_H264) {
            if (n < 1) {
                return false;
            }
            int t = nal[0] & 0x1f;
            if (t == 7 || t == 8 || t == 13 || t == 15) {
                return false; /* SPS/PPS must never be dropped */
            }
            if (t >= 1 && t <= 5) {
                bool forbidden = (nal[0] & 0x80) != 0;
                bool nonref_idc = (nal[0] & 0x60) == 0;
                if (forbidden || t == 5 || !nonref_idc) {
                    return false;
                }
                saw_vcl = true;
            }
        } else {
            return false;
        }
        p = np;
    }
    return saw_vcl;
}

bool lume_annexb_is_param_only(const uint8_t* au, size_t len, uint32_t codec) {
    if (au == NULL || len == 0) {
        return false;
    }
    bool saw_param = false;
    size_t sc;
    size_t p = next_nal(au, len, 0, &sc);
    while (p < len) {
        size_t next_sc;
        size_t np = next_nal(au, len, p, &next_sc);
        size_t n = next_sc - p;
        const uint8_t* nal = au + p;
        if (codec == LUME_CODEC_H265) {
            if (n >= 2) {
                int t = (nal[0] >> 1) & 0x3f;
                if (t < 32) {
                    return false;
                }
                if (t == 32 || t == 33 || t == 34) {
                    saw_param = true;
                }
            }
        } else if (codec == LUME_CODEC_H264) {
            if (n >= 1) {
                int t = nal[0] & 0x1f;
                if (t >= 1 && t <= 5) {
                    return false;
                }
                if (t == 7 || t == 8 || t == 13 || t == 15) {
                    saw_param = true;
                }
            }
        } else {
            return false;
        }
        p = np;
    }
    return saw_param;
}
