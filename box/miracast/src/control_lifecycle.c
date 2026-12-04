/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "lume_miracast_lifecycle.h"
#include "miracast_internal.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

/* ---- Shared Monotonic Time & UTF-8 / JSON Escape Helpers ---- */

uint64_t lume_mc_mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

uint64_t lume_mc_mono_ms(void) {
    return lume_mc_mono_us() / 1000u;
}

bool lume_mc_is_valid_utf8_seq(const unsigned char *s, size_t rem, size_t *out_len) {
    if (!s || rem == 0u || !out_len) {
        return false;
    }
    unsigned char b0 = s[0];
    if (b0 < 0x80u) {
        *out_len = 1u;
        return true;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if (rem < 2u || (s[1] & 0xC0u) != 0x80u) return false;
        *out_len = 2u;
        return true;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        if (rem < 3u || (s[1] & 0xC0u) != 0x80u || (s[2] & 0xC0u) != 0x80u) return false;
        if (b0 == 0xE0u && s[1] < 0xA0u) return false; /* overlong */
        if (b0 == 0xEDu && s[1] >= 0xA0u) return false; /* UTF-16 surrogates */
        *out_len = 3u;
        return true;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (rem < 4u || (s[1] & 0xC0u) != 0x80u ||
            (s[2] & 0xC0u) != 0x80u || (s[3] & 0xC0u) != 0x80u) return false;
        if (b0 == 0xF0u && s[1] < 0x90u) return false; /* overlong */
        if (b0 == 0xF4u && s[1] > 0x8Fu) return false; /* > U+10FFFF */
        *out_len = 4u;
        return true;
    }
    return false;
}

bool lume_mc_is_valid_utf8(const char *s, size_t len) {
    if (!s) {
        return false;
    }
    size_t i = 0u;
    while (i < len) {
        size_t n = 0u;
        if (!lume_mc_is_valid_utf8_seq((const unsigned char *)s + i, len - i, &n)) {
            return false;
        }
        i += n;
    }
    return true;
}

size_t lume_mc_json_escape(char *dst, size_t dst_cap, const char *src, size_t src_len) {
    if (!dst || dst_cap == 0u) {
        return 0u;
    }
    if (!src || src_len == 0u) {
        dst[0] = '\0';
        return 0u;
    }
    size_t out = 0u;
    size_t i = 0u;
    while (i < src_len && out + 1u < dst_cap) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (out + 2u >= dst_cap) break;
            dst[out++] = '\\';
            dst[out++] = (char)c;
            i++;
        } else if (c == '\n') {
            if (out + 2u >= dst_cap) break;
            dst[out++] = '\\';
            dst[out++] = 'n';
            i++;
        } else if (c == '\r') {
            if (out + 2u >= dst_cap) break;
            dst[out++] = '\\';
            dst[out++] = 'r';
            i++;
        } else if (c == '\t') {
            if (out + 2u >= dst_cap) break;
            dst[out++] = '\\';
            dst[out++] = 't';
            i++;
        } else if (c < 0x20u || c == 0x7Fu) {
            if (out + 6u >= dst_cap) break;
            char ubuf[16];
            int w = snprintf(ubuf, sizeof(ubuf), "\\u%04x", (unsigned)c);
            if (w != 6) break;
            memcpy(dst + out, ubuf, 6u);
            out += 6u;
            i++;
        } else if (c >= 0x80u) {
            size_t seq_len = 0u;
            if (!lume_mc_is_valid_utf8_seq((const unsigned char *)src + i, src_len - i, &seq_len)) {
                i++;
                continue;
            }
            if (out + seq_len >= dst_cap) break;
            memcpy(dst + out, src + i, seq_len);
            out += seq_len;
            i += seq_len;
        } else {
            dst[out++] = (char)c;
            i++;
        }
    }
    dst[out] = '\0';
    return out;
}

/* ---- Field Validators ---- */

static bool valid_req_id(const char *id) {
    if (!id || id[0] == '\0') return false;
    size_t len = strlen(id);
    if (len > LUME_MIRACAST_REQ_ID_MAX) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)id[i];
        if (c < 0x21u || c > 0x7Eu) return false;
    }
    return true;
}

static bool valid_text_field(const char *s, size_t max_len) {
    if (!s || s[0] == '\0') return false;
    size_t len = strlen(s);
    if (len > max_len || !lume_mc_is_valid_utf8(s, len)) return false;
    bool has_non_space = false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20u || c == 0x7Fu) return false;
        if (c != ' ') has_non_space = true;
    }
    return has_non_space;
}

const char *lume_miracast_auth_strength_str(LumeMiracastAuthStrength auth) {
    return (auth == LUME_MIRACAST_AUTH_TOKEN) ? "token" : "none";
}

const char *lume_miracast_adapter_state_str(LumeMiracastAdapterState st) {
    switch (st) {
        case LUME_ADAPTER_STATE_STARTING: return "starting";
        case LUME_ADAPTER_STATE_ACTIVE:   return "active";
        case LUME_ADAPTER_STATE_IDLE:     return "idle";
        case LUME_ADAPTER_STATE_DRAINING: return "draining";
        case LUME_ADAPTER_STATE_STOPPED:  return "stopped";
        default:                          return "stopped";
    }
}

/* ---- Contract 3 NDJSON Builders ---- */

int lume_miracast_build_source_request(const char *req_id,
                                       const char *peer_id,
                                       const char *label,
                                       LumeMiracastAuthStrength auth_strength,
                                       char *out,
                                       size_t out_cap,
                                       size_t *out_len) {
    if (!out || out_cap == 0u) return -EINVAL;
    if (auth_strength != LUME_MIRACAST_AUTH_NONE && auth_strength != LUME_MIRACAST_AUTH_TOKEN) {
        return -EINVAL;
    }
    if (!valid_req_id(req_id) ||
        !valid_text_field(peer_id, LUME_MIRACAST_PEER_ID_MAX) ||
        !valid_text_field(label, LUME_MIRACAST_LABEL_MAX)) {
        return -EINVAL;
    }

    char esc_req[LUME_MIRACAST_REQ_ID_MAX * 2u + 1u];
    char esc_peer[LUME_MIRACAST_PEER_ID_MAX * 2u + 1u];
    char esc_label[LUME_MIRACAST_LABEL_MAX * 2u + 1u];
    (void)lume_mc_json_escape(esc_req, sizeof(esc_req), req_id, strlen(req_id));
    (void)lume_mc_json_escape(esc_peer, sizeof(esc_peer), peer_id, strlen(peer_id));
    (void)lume_mc_json_escape(esc_label, sizeof(esc_label), label, strlen(label));

    int n = snprintf(
        out, out_cap,
        "{\"v\":%u,\"type\":\"source.request\",\"req_id\":\"%s\",\"protocol\":\"miracast\","
        "\"peer_id\":\"%s\",\"label\":\"%s\",\"auth_strength\":\"%s\"}",
        LUME_MIRACAST_BUS_VERSION,
        esc_req,
        esc_peer,
        esc_label,
        lume_miracast_auth_strength_str(auth_strength));
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) *out_len = (size_t)n;
    return 0;
}

int lume_miracast_build_tile_upsert(uint32_t tile_id,
                                    const char *label,
                                    uint32_t width,
                                    uint32_t height,
                                    bool online,
                                    bool audio_active,
                                    char *out,
                                    size_t out_cap,
                                    size_t *out_len) {
    if (!out || out_cap == 0u || tile_id == 0u) return -EINVAL;
    if (!valid_text_field(label, LUME_MIRACAST_LABEL_MAX)) return -EINVAL;
    if (online && (width == 0u || height == 0u)) return -EINVAL;

    char esc_label[LUME_MIRACAST_LABEL_MAX * 2u + 1u];
    (void)lume_mc_json_escape(esc_label, sizeof(esc_label), label, strlen(label));

    int n = snprintf(
        out, out_cap,
        "{\"v\":%u,\"type\":\"tile.upsert\",\"tile_id\":%u,\"kind\":\"miracast\","
        "\"label\":\"%s\",\"width\":%u,\"height\":%u,\"online\":%s,"
        "\"audio_active\":%s,\"single_window\":false}",
        LUME_MIRACAST_BUS_VERSION,
        (unsigned)tile_id,
        esc_label,
        (unsigned)width,
        (unsigned)height,
        online ? "true" : "false",
        audio_active ? "true" : "false");
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) *out_len = (size_t)n;
    return 0;
}

/* ---- Strict Flat JSON Object Parser for Contract 3 / Contract 6 ---- */

typedef struct {
    const char *p;
    const char *end;
} StrictCur;

static void sc_skip_ws(StrictCur *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n')) {
        c->p++;
    }
}

static int hex_nibble(unsigned char c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

static int parse_u16_hex4(const char *p, const char *end, uint32_t *out) {
    if ((size_t)(end - p) < 4u) return -EBADMSG;
    uint32_t v = 0u;
    for (size_t i = 0u; i < 4u; i++) {
        int nib = hex_nibble((unsigned char)p[i]);
        if (nib < 0) return -EBADMSG;
        v = (v << 4) | (uint32_t)nib;
    }
    *out = v;
    return 0;
}

static int append_utf8_codepoint(uint32_t cp, char *out, size_t out_cap, size_t *w) {
    if (!out || out_cap == 0u) {
        return 0;
    }
    uint8_t tmp[4];
    size_t n = 0u;
    if (cp < 0x80u) {
        tmp[0] = (uint8_t)cp;
        n = 1u;
    } else if (cp < 0x800u) {
        tmp[0] = (uint8_t)(0xC0u | (cp >> 6));
        tmp[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        n = 2u;
    } else if (cp < 0x10000u) {
        tmp[0] = (uint8_t)(0xE0u | (cp >> 12));
        tmp[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        n = 3u;
    } else if (cp <= 0x10FFFFu) {
        tmp[0] = (uint8_t)(0xF0u | (cp >> 18));
        tmp[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
        tmp[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
        n = 4u;
    } else {
        return -EBADMSG;
    }
    if (*w + n >= out_cap) {
        return -EMSGSIZE;
    }
    memcpy(out + *w, tmp, n);
    *w += n;
    return 0;
}

int lume_mc_json_parse_string(const char **pp, const char *end, char *out, size_t out_cap) {
    if (!pp || !*pp || *pp >= end || **pp != '"') {
        return -EBADMSG;
    }
    const char *p = *pp + 1;
    size_t w = 0u;
    while (p < end && *p != '"') {
        unsigned char ch = (unsigned char)*p++;
        if (ch < 0x20u) {
            return -EBADMSG;
        }
        if (ch == '\\') {
            if (p >= end) return -EBADMSG;
            char esc = *p++;
            if (esc == 'u') {
                uint32_t u1 = 0u;
                if (parse_u16_hex4(p, end, &u1) != 0) return -EBADMSG;
                p += 4;
                uint32_t cp = u1;
                if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                    if ((size_t)(end - p) < 6u || p[0] != '\\' || p[1] != 'u') return -EBADMSG;
                    p += 2;
                    uint32_t u2 = 0u;
                    if (parse_u16_hex4(p, end, &u2) != 0) return -EBADMSG;
                    p += 4;
                    if (u2 < 0xDC00u || u2 > 0xDFFFu) return -EBADMSG;
                    cp = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
                } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
                    return -EBADMSG;
                }
                if (cp == 0u) return -EBADMSG;
                int rc = append_utf8_codepoint(cp, out, out_cap, &w);
                if (rc != 0) return rc;
                continue;
            }
            switch (esc) {
                case '"':  ch = '"';  break;
                case '\\': ch = '\\'; break;
                case '/':  ch = '/';  break;
                case 'b':  ch = '\b'; break;
                case 'f':  ch = '\f'; break;
                case 'n':  ch = '\n'; break;
                case 'r':  ch = '\r'; break;
                case 't':  ch = '\t'; break;
                default:   return -EBADMSG;
            }
        }
        if (out && out_cap > 0u) {
            if (w + 1u >= out_cap) return -EMSGSIZE;
            out[w++] = (char)ch;
        }
    }
    if (p >= end || *p != '"') {
        return -EBADMSG;
    }
    p++;
    if (out && out_cap > 0u) {
        out[w] = '\0';
    }
    *pp = p;
    return 0;
}

static int sc_parse_str(StrictCur *c, char *out, size_t out_cap) {
    sc_skip_ws(c);
    return lume_mc_json_parse_string(&c->p, c->end, out, out_cap);
}

static int sc_parse_u64(StrictCur *c, uint64_t *out) {
    sc_skip_ws(c);
    if (c->p >= c->end || *c->p < '0' || *c->p > '9') return -EBADMSG;
    if (*c->p == '0' && (c->p + 1 < c->end) && c->p[1] >= '0' && c->p[1] <= '9') {
        return -EBADMSG; /* leading zero invalid in JSON */
    }
    uint64_t v = 0u;
    while (c->p < c->end && *c->p >= '0' && *c->p <= '9') {
        uint64_t d = (uint64_t)(*c->p++ - '0');
        if (v > (UINT64_MAX - d) / 10u) return -ERANGE;
        v = v * 10u + d;
    }
    *out = v;
    return 0;
}

static int sc_parse_u32(StrictCur *c, uint32_t *out) {
    uint64_t v = 0u;
    int rc = sc_parse_u64(c, &v);
    if (rc != 0) return rc;
    if (v > UINT32_MAX) return -ERANGE;
    *out = (uint32_t)v;
    return 0;
}

int lume_miracast_parse_source_decision(const char *json,
                                        size_t json_len,
                                        LumeMiracastSourceDecision *out) {
    if (!json || !out || json_len == 0u || json_len > 4096u || memchr(json, '\0', json_len)) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    StrictCur cur = {json, json + json_len};
    sc_skip_ws(&cur);
    if (cur.p >= cur.end || *cur.p != '{') return -EBADMSG;
    cur.p++;

    bool has_v = false, has_type = false, has_req = false, has_action = false, has_base = false;
    uint32_t v = 0u;

    for (;;) {
        char key[32];
        int rc = sc_parse_str(&cur, key, sizeof(key));
        if (rc != 0) return rc;
        sc_skip_ws(&cur);
        if (cur.p >= cur.end || *cur.p != ':') return -EBADMSG;
        cur.p++;

        if (strcmp(key, "v") == 0) {
            if (has_v || sc_parse_u32(&cur, &v) != 0) return -EBADMSG;
            has_v = true;
        } else if (strcmp(key, "type") == 0) {
            char t[32];
            if (has_type || sc_parse_str(&cur, t, sizeof(t)) != 0 ||
                strcmp(t, "source.decision") != 0) return -EBADMSG;
            has_type = true;
        } else if (strcmp(key, "req_id") == 0) {
            if (has_req || sc_parse_str(&cur, out->req_id, sizeof(out->req_id)) != 0) return -EBADMSG;
            has_req = true;
        } else if (strcmp(key, "action") == 0) {
            char act[32];
            if (has_action || sc_parse_str(&cur, act, sizeof(act)) != 0) return -EBADMSG;
            if (strcmp(act, "allow") == 0)               out->action = LUME_CONSENT_ACTION_ALLOW;
            else if (strcmp(act, "allow_remember") == 0) out->action = LUME_CONSENT_ACTION_ALLOW_REMEMBER;
            else if (strcmp(act, "deny") == 0)           out->action = LUME_CONSENT_ACTION_DENY;
            else return -EINVAL;
            has_action = true;
        } else if (strcmp(key, "base_rev") == 0) {
            if (has_base || sc_parse_u64(&cur, &out->base_rev) != 0) return -EBADMSG;
            has_base = true;
        } else {
            return -EBADMSG; /* additionalProperties: false */
        }

        sc_skip_ws(&cur);
        if (cur.p >= cur.end) return -EBADMSG;
        if (*cur.p == ',') { cur.p++; continue; }
        if (*cur.p == '}') { cur.p++; break; }
        return -EBADMSG;
    }

    sc_skip_ws(&cur);
    if (cur.p != cur.end || !has_v || v != LUME_MIRACAST_BUS_VERSION ||
        !has_type || !has_req || !has_action || !valid_req_id(out->req_id)) {
        return -EBADMSG;
    }
    return 0;
}

int lume_miracast_parse_source_evict(const char *json,
                                     size_t json_len,
                                     LumeMiracastSourceEvict *out) {
    if (!json || !out || json_len == 0u || json_len > 4096u || memchr(json, '\0', json_len)) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    StrictCur cur = {json, json + json_len};
    sc_skip_ws(&cur);
    if (cur.p >= cur.end || *cur.p != '{') return -EBADMSG;
    cur.p++;

    bool has_v = false, has_type = false, has_tid = false, has_reason = false, has_rep = false;
    uint32_t v = 0u;

    for (;;) {
        char key[32];
        int rc = sc_parse_str(&cur, key, sizeof(key));
        if (rc != 0) return rc;
        sc_skip_ws(&cur);
        if (cur.p >= cur.end || *cur.p != ':') return -EBADMSG;
        cur.p++;

        if (strcmp(key, "v") == 0) {
            if (has_v || sc_parse_u32(&cur, &v) != 0) return -EBADMSG;
            has_v = true;
        } else if (strcmp(key, "type") == 0) {
            char t[32];
            if (has_type || sc_parse_str(&cur, t, sizeof(t)) != 0 ||
                strcmp(t, "source.evict") != 0) return -EBADMSG;
            has_type = true;
        } else if (strcmp(key, "tile_id") == 0) {
            if (has_tid || sc_parse_u32(&cur, &out->tile_id) != 0) return -EBADMSG;
            has_tid = true;
        } else if (strcmp(key, "reason") == 0) {
            char r[32];
            if (has_reason || sc_parse_str(&cur, r, sizeof(r)) != 0) return -EBADMSG;
            if (strcmp(r, "fifo_capacity") == 0)       out->reason = LUME_EVICT_REASON_FIFO_CAPACITY;
            else if (strcmp(r, "operator_close") == 0) out->reason = LUME_EVICT_REASON_OPERATOR_CLOSE;
            else if (strcmp(r, "revoked") == 0)        out->reason = LUME_EVICT_REASON_REVOKED;
            else return -EINVAL;
            has_reason = true;
        } else if (strcmp(key, "replaced_by_tile_id") == 0) {
            if (has_rep || sc_parse_u32(&cur, &out->replaced_by_tile_id) != 0) return -EBADMSG;
            has_rep = true;
        } else {
            return -EBADMSG;
        }

        sc_skip_ws(&cur);
        if (cur.p >= cur.end) return -EBADMSG;
        if (*cur.p == ',') { cur.p++; continue; }
        if (*cur.p == '}') { cur.p++; break; }
        return -EBADMSG;
    }

    sc_skip_ws(&cur);
    if (cur.p != cur.end || !has_v || v != LUME_MIRACAST_BUS_VERSION ||
        !has_type || !has_tid || !has_reason || !has_rep || out->tile_id == 0u ||
        (out->replaced_by_tile_id != 0u && out->replaced_by_tile_id == out->tile_id)) {
        return -EBADMSG;
    }
    return 0;
}

int lume_miracast_parse_tile_qos(const char *json,
                                 size_t json_len,
                                 LumeMiracastTileQos *out) {
    if (!json || !out || json_len == 0u || json_len > 4096u || memchr(json, '\0', json_len)) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    StrictCur cur = {json, json + json_len};
    sc_skip_ws(&cur);
    if (cur.p >= cur.end || *cur.p != '{') return -EBADMSG;
    cur.p++;

    bool has_v = false, has_type = false, has_tid = false, has_vis = false;
    bool has_fps = false, has_w = false, has_br = false, has_base = false;
    uint32_t v = 0u;

    for (;;) {
        char key[32];
        int rc = sc_parse_str(&cur, key, sizeof(key));
        if (rc != 0) return rc;
        sc_skip_ws(&cur);
        if (cur.p >= cur.end || *cur.p != ':') return -EBADMSG;
        cur.p++;

        if (strcmp(key, "v") == 0) {
            if (has_v || sc_parse_u32(&cur, &v) != 0) return -EBADMSG;
            has_v = true;
        } else if (strcmp(key, "type") == 0) {
            char t[32];
            if (has_type || sc_parse_str(&cur, t, sizeof(t)) != 0 ||
                strcmp(t, "tile.qos") != 0) return -EBADMSG;
            has_type = true;
        } else if (strcmp(key, "tile_id") == 0) {
            if (has_tid || sc_parse_u32(&cur, &out->tile_id) != 0) return -EBADMSG;
            has_tid = true;
        } else if (strcmp(key, "visibility") == 0) {
            char vis[32];
            if (has_vis || sc_parse_str(&cur, vis, sizeof(vis)) != 0) return -EBADMSG;
            if (strcmp(vis, "focus") == 0)           out->visibility = LUME_VISIBILITY_FOCUS;
            else if (strcmp(vis, "peripheral") == 0) out->visibility = LUME_VISIBILITY_PERIPHERAL;
            else if (strcmp(vis, "hidden") == 0)     out->visibility = LUME_VISIBILITY_HIDDEN;
            else return -EINVAL;
            has_vis = true;
        } else if (strcmp(key, "target_fps") == 0) {
            if (has_fps || sc_parse_u32(&cur, &out->target_fps) != 0) return -EBADMSG;
            has_fps = true;
        } else if (strcmp(key, "max_width") == 0) {
            if (has_w || sc_parse_u32(&cur, &out->max_width) != 0) return -EBADMSG;
            has_w = true;
        } else if (strcmp(key, "max_bitrate_kbps") == 0) {
            if (has_br || sc_parse_u32(&cur, &out->max_bitrate_kbps) != 0) return -EBADMSG;
            has_br = true;
        } else if (strcmp(key, "base_rev") == 0) {
            if (has_base || sc_parse_u64(&cur, &out->base_rev) != 0) return -EBADMSG;
            has_base = true;
        } else {
            return -EBADMSG;
        }

        sc_skip_ws(&cur);
        if (cur.p >= cur.end) return -EBADMSG;
        if (*cur.p == ',') { cur.p++; continue; }
        if (*cur.p == '}') { cur.p++; break; }
        return -EBADMSG;
    }

    sc_skip_ws(&cur);
    if (cur.p != cur.end || !has_v || v != LUME_MIRACAST_BUS_VERSION ||
        !has_type || !has_tid || !has_vis || !has_fps || !has_w || !has_br ||
        out->tile_id == 0u) {
        return -EBADMSG;
    }
    return 0;
}

/* ---- Fail-Closed Consent Gate ---- */

void lume_miracast_consent_init(LumeMiracastConsentGate *g) {
    if (!g) return;
    memset(g, 0, sizeof(*g));
    g->state = LUME_CONSENT_IDLE;
    g->auth_strength = LUME_MIRACAST_AUTH_NONE;
}

int lume_miracast_consent_begin(LumeMiracastConsentGate *g,
                                const char *req_id,
                                const char *peer_id,
                                const char *label,
                                bool pin_verified,
                                uint32_t tile_id,
                                char *req_json_out,
                                size_t req_json_cap,
                                size_t *req_json_len) {
    if (!g || tile_id == 0u) return -EINVAL;
    LumeMiracastAuthStrength auth = pin_verified ? LUME_MIRACAST_AUTH_TOKEN
                                                 : LUME_MIRACAST_AUTH_NONE;
    int rc = lume_miracast_build_source_request(req_id, peer_id, label, auth,
                                                req_json_out, req_json_cap, req_json_len);
    if (rc != 0) {
        return rc;
    }

    g->state = LUME_CONSENT_PENDING;
    g->auth_strength = auth;
    g->active_tile_id = tile_id;
    g->teardown_requested = false;
    snprintf(g->pending_req_id, sizeof(g->pending_req_id), "%s", req_id);
    snprintf(g->peer_id, sizeof(g->peer_id), "%s", peer_id);
    snprintf(g->label, sizeof(g->label), "%s", label);
    return 0;
}

int lume_miracast_consent_apply_decision(LumeMiracastConsentGate *g,
                                         const LumeMiracastSourceDecision *dec) {
    if (!g || !dec) return -EINVAL;
    if (g->state != LUME_CONSENT_PENDING || strcmp(g->pending_req_id, dec->req_id) != 0) {
        return -ENOENT;
    }
    if (dec->action == LUME_CONSENT_ACTION_ALLOW_REMEMBER) {
        /* Contract 3 v0.3 hard invariant: Miracast auth_strength ("none" / "token") is
         * NEVER "cryptographic", so allow_remember MUST be rejected (remember_forbidden)
         * while preserving PENDING state fail-closed so the operator can still choose
         * single-use allow or deny. */
        g->remember_forbidden_count++;
        return -EPERM;
    }
    if (dec->action == LUME_CONSENT_ACTION_ALLOW) {
        g->state = LUME_CONSENT_APPROVED;
        g->teardown_requested = false;
        return 0;
    }
    if (dec->action == LUME_CONSENT_ACTION_DENY) {
        g->state = LUME_CONSENT_DENIED;
        g->teardown_requested = true;
        return 0;
    }
    return -EINVAL;
}

int lume_miracast_consent_apply_evict(LumeMiracastConsentGate *g,
                                      const LumeMiracastSourceEvict *ev) {
    if (!g || !ev || ev->tile_id == 0u) return -EINVAL;
    if (g->active_tile_id != 0u && ev->tile_id != g->active_tile_id) {
        return -ENOENT;
    }
    g->state = LUME_CONSENT_EVICTED;
    g->teardown_requested = true;
    g->last_evict_reason = ev->reason;
    return 0;
}

bool lume_miracast_consent_media_allowed(const LumeMiracastConsentGate *g) {
    return g && g->state == LUME_CONSENT_APPROVED && !g->teardown_requested;
}

/* ---- Contract 6 On-Demand Lifecycle & Heartbeat ---- */

int lume_miracast_lifecycle_init(LumeMiracastLifecycle *lc,
                                 uint32_t idle_timeout_ms,
                                 uint32_t heartbeat_interval_ms,
                                 uint64_t now_ms) {
    if (!lc) return -EINVAL;
    if (idle_timeout_ms == 0u) idle_timeout_ms = LUME_MIRACAST_DEFAULT_IDLE_MS;
    if (heartbeat_interval_ms == 0u) heartbeat_interval_ms = LUME_MIRACAST_DEFAULT_HEARTBEAT_MS;
    if (idle_timeout_ms < LUME_MIRACAST_MIN_IDLE_MS ||
        idle_timeout_ms > LUME_MIRACAST_MAX_IDLE_MS ||
        heartbeat_interval_ms < LUME_MIRACAST_MIN_HEARTBEAT_MS ||
        heartbeat_interval_ms > LUME_MIRACAST_MAX_HEARTBEAT_MS) {
        return -EINVAL;
    }
    memset(lc, 0, sizeof(*lc));
    lc->state = LUME_ADAPTER_STATE_STARTING;
    lc->auth_strength = LUME_MIRACAST_AUTH_NONE;
    lc->idle_timeout_ms = idle_timeout_ms;
    lc->heartbeat_interval_ms = heartbeat_interval_ms;
    lc->started_at_ms = now_ms;
    lc->idle_since_ms = now_ms;
    lc->last_heartbeat_ms = now_ms;
    return 0;
}

void lume_miracast_lifecycle_set_auth_strength(LumeMiracastLifecycle *lc,
                                               LumeMiracastAuthStrength auth) {
    if (!lc) return;
    lc->auth_strength = (auth == LUME_MIRACAST_AUTH_TOKEN)
                            ? LUME_MIRACAST_AUTH_TOKEN
                            : LUME_MIRACAST_AUTH_NONE;
}

int lume_miracast_lifecycle_mark_ready(LumeMiracastLifecycle *lc, uint64_t now_ms) {
    if (!lc) return -EINVAL;
    if (lc->state == LUME_ADAPTER_STATE_STOPPED) return -EPIPE;
    if (lc->active_tiles > 0u) {
        lc->state = LUME_ADAPTER_STATE_ACTIVE;
    } else {
        lc->state = LUME_ADAPTER_STATE_IDLE;
        lc->idle_since_ms = now_ms;
    }
    return 0;
}

int lume_miracast_lifecycle_on_session_start(LumeMiracastLifecycle *lc, uint64_t now_ms) {
    (void)now_ms;
    if (!lc) return -EINVAL;
    if (lc->state == LUME_ADAPTER_STATE_DRAINING || lc->state == LUME_ADAPTER_STATE_STOPPED) {
        return -EPIPE;
    }
    if (lc->active_tiles >= LUME_MIRACAST_MAX_TILES) {
        return -ENOSPC;
    }
    lc->active_tiles++;
    lc->state = LUME_ADAPTER_STATE_ACTIVE;
    return 0;
}

int lume_miracast_lifecycle_on_session_end(LumeMiracastLifecycle *lc, uint64_t now_ms) {
    if (!lc) return -EINVAL;
    if (lc->active_tiles > 0u) {
        lc->active_tiles--;
    }
    if (lc->active_tiles == 0u && lc->state == LUME_ADAPTER_STATE_ACTIVE) {
        lc->state = LUME_ADAPTER_STATE_IDLE;
        lc->idle_since_ms = now_ms;
    }
    return 0;
}

int lume_miracast_lifecycle_tick(LumeMiracastLifecycle *lc,
                                 uint64_t now_ms,
                                 bool *out_heartbeat_due) {
    if (!lc) return -EINVAL;
    bool hb_due = false;
    if (now_ms >= lc->last_heartbeat_ms &&
        (now_ms - lc->last_heartbeat_ms) >= (uint64_t)lc->heartbeat_interval_ms) {
        hb_due = true;
        lc->last_heartbeat_ms = now_ms;
    }

    if (lc->state == LUME_ADAPTER_STATE_IDLE && lc->active_tiles == 0u) {
        uint64_t idle_ms = (now_ms >= lc->idle_since_ms) ? (now_ms - lc->idle_since_ms) : 0u;
        if (idle_ms >= (uint64_t)lc->idle_timeout_ms) {
            lc->state = LUME_ADAPTER_STATE_DRAINING;
            lc->exit_requested = true;
            hb_due = true;
        }
    } else if (lc->state == LUME_ADAPTER_STATE_DRAINING && lc->active_tiles == 0u) {
        lc->state = LUME_ADAPTER_STATE_STOPPED;
        lc->exit_requested = true;
        hb_due = true;
    }

    if (out_heartbeat_due) {
        *out_heartbeat_due = hb_due;
    }
    return 0;
}

void lume_miracast_lifecycle_begin_drain(LumeMiracastLifecycle *lc) {
    if (!lc) return;
    if (lc->state != LUME_ADAPTER_STATE_STOPPED) {
        lc->state = LUME_ADAPTER_STATE_DRAINING;
        lc->exit_requested = true;
    }
}

void lume_miracast_lifecycle_mark_stopped(LumeMiracastLifecycle *lc) {
    if (!lc) return;
    lc->active_tiles = 0u;
    lc->state = LUME_ADAPTER_STATE_STOPPED;
    lc->exit_requested = true;
}

void lume_miracast_query_proc_metrics(uint32_t *out_rss_mb, uint32_t *out_open_fds) {
    uint32_t rss_mb = 0u;
    uint32_t open_fds = 0u;

#if defined(__linux__)
    FILE *f = fopen("/proc/self/statm", "r");
    if (f) {
        unsigned long size_pages = 0ul, resident_pages = 0ul;
        if (fscanf(f, "%lu %lu", &size_pages, &resident_pages) == 2) {
            long page_sz = sysconf(_SC_PAGESIZE);
            if (page_sz > 0) {
                uint64_t bytes = (uint64_t)resident_pages * (uint64_t)page_sz;
                rss_mb = (uint32_t)((bytes + (1024u * 1024u - 1u)) / (1024u * 1024u));
            }
        }
        fclose(f);
    }
    DIR *d = opendir("/proc/self/fd");
#elif defined(__APPLE__)
    struct mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  (task_info_t)&info, &count) == KERN_SUCCESS) {
        rss_mb = (uint32_t)((info.resident_size + (1024u * 1024u - 1u)) / (1024u * 1024u));
    }
    DIR *d = opendir("/dev/fd");
#else
    DIR *d = NULL;
#endif
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (ent->d_name[0] != '.') {
                open_fds++;
            }
        }
        closedir(d);
        if (open_fds > 0u) {
            open_fds--; /* exclude DIR fd itself */
        }
    }

    if (out_rss_mb) *out_rss_mb = rss_mb;
    if (out_open_fds) *out_open_fds = open_fds;
}

int lume_miracast_build_heartbeat(const LumeMiracastLifecycle *lc,
                                  uint64_t now_ms,
                                  uint32_t rss_mb,
                                  uint32_t open_fds,
                                  char *out,
                                  size_t out_cap,
                                  size_t *out_len) {
    if (!lc || !out || out_cap == 0u) return -EINVAL;
    uint64_t idle_ms = 0u;
    if (lc->active_tiles == 0u &&
        (lc->state == LUME_ADAPTER_STATE_IDLE ||
         lc->state == LUME_ADAPTER_STATE_DRAINING ||
         lc->state == LUME_ADAPTER_STATE_STOPPED)) {
        idle_ms = (now_ms >= lc->idle_since_ms) ? (now_ms - lc->idle_since_ms) : 0u;
    }

    int n = snprintf(
        out, out_cap,
        "{\"v\":%u,\"type\":\"adapter.heartbeat\",\"adapter\":\"%s\",\"state\":\"%s\","
        "\"auth_strength\":\"%s\",\"idle_ms\":%llu,\"rss_mb\":%u,\"open_fds\":%u,\"active_tiles\":%u}",
        LUME_MIRACAST_BUS_VERSION,
        LUME_MIRACAST_ADAPTER_NAME,
        lume_miracast_adapter_state_str(lc->state),
        lume_miracast_auth_strength_str(lc->auth_strength),
        (unsigned long long)idle_ms,
        (unsigned)rss_mb,
        (unsigned)open_fds,
        (unsigned)lc->active_tiles);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) *out_len = (size_t)n;
    return 0;
}

/* ---- Contract 6 adapter-manifest.json Strict Validator ---- */

int lume_miracast_validate_manifest_json(const char *json, size_t json_len) {
    if (!json || json_len == 0u || json_len > 4096u || memchr(json, '\0', json_len)) {
        return -EINVAL;
    }
    StrictCur cur = {json, json + json_len};
    sc_skip_ws(&cur);
    if (cur.p >= cur.end || *cur.p != '{') return -EBADMSG;
    cur.p++;

    bool has_adapter = false, has_act = false, has_iso = false;
    bool has_idle = false, has_hb = false, has_rss = false, has_fds = false, has_auth = false;

    for (;;) {
        char key[32];
        int rc = sc_parse_str(&cur, key, sizeof(key));
        if (rc != 0) return rc;
        sc_skip_ws(&cur);
        if (cur.p >= cur.end || *cur.p != ':') return -EBADMSG;
        cur.p++;

        if (strcmp(key, "adapter") == 0) {
            char val[65];
            if (has_adapter || sc_parse_str(&cur, val, sizeof(val)) != 0 ||
                strcmp(val, "miracast") != 0) return -EINVAL;
            has_adapter = true;
        } else if (strcmp(key, "activation") == 0) {
            char val[32];
            if (has_act || sc_parse_str(&cur, val, sizeof(val)) != 0 ||
                strcmp(val, "on_demand") != 0) return -EINVAL;
            has_act = true;
        } else if (strcmp(key, "isolation") == 0) {
            char val[32];
            if (has_iso || sc_parse_str(&cur, val, sizeof(val)) != 0 ||
                strcmp(val, "separate_process") != 0) return -EINVAL;
            has_iso = true;
        } else if (strcmp(key, "idle_timeout_ms") == 0) {
            uint32_t v = 0u;
            if (has_idle || sc_parse_u32(&cur, &v) != 0 ||
                v < LUME_MIRACAST_MIN_IDLE_MS || v > LUME_MIRACAST_MAX_IDLE_MS) return -EINVAL;
            has_idle = true;
        } else if (strcmp(key, "heartbeat_interval_ms") == 0) {
            uint32_t v = 0u;
            if (has_hb || sc_parse_u32(&cur, &v) != 0 ||
                v < LUME_MIRACAST_MIN_HEARTBEAT_MS || v > LUME_MIRACAST_MAX_HEARTBEAT_MS) return -EINVAL;
            has_hb = true;
        } else if (strcmp(key, "max_rss_mb") == 0) {
            uint32_t v = 0u;
            if (has_rss || sc_parse_u32(&cur, &v) != 0 || v < 16u || v > 2048u) return -EINVAL;
            has_rss = true;
        } else if (strcmp(key, "max_fds") == 0) {
            uint32_t v = 0u;
            if (has_fds || sc_parse_u32(&cur, &v) != 0 || v < 16u || v > 4096u) return -EINVAL;
            has_fds = true;
        } else if (strcmp(key, "auth_strength") == 0) {
            char val[32];
            if (has_auth || sc_parse_str(&cur, val, sizeof(val)) != 0 ||
                (strcmp(val, "none") != 0 && strcmp(val, "token") != 0)) return -EINVAL;
            has_auth = true;
        } else {
            return -EBADMSG; /* additionalProperties: false */
        }

        sc_skip_ws(&cur);
        if (cur.p >= cur.end) return -EBADMSG;
        if (*cur.p == ',') { cur.p++; continue; }
        if (*cur.p == '}') { cur.p++; break; }
        return -EBADMSG;
    }

    sc_skip_ws(&cur);
    if (cur.p != cur.end || !has_adapter || !has_act || !has_iso ||
        !has_idle || !has_hb || !has_rss || !has_fds || !has_auth) {
        return -EBADMSG;
    }
    return 0;
}
