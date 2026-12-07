/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_ml_lifecycle.h"
#include "ml_internal.h"

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

/* ---- Monotonic Time & UTF-8 / JSON Helpers ---- */

uint64_t lume_ml_mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

uint64_t lume_ml_mono_ms(void) {
    return lume_ml_mono_us() / 1000ULL;
}

static bool valid_utf8_seq(const unsigned char *s, size_t rem, size_t *out_len) {
    if (!s || rem == 0u || !out_len) return false;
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
        if (b0 == 0xE0u && s[1] < 0xA0u) return false;
        if (b0 == 0xEDu && s[1] >= 0xA0u) return false;
        *out_len = 3u;
        return true;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (rem < 4u || (s[1] & 0xC0u) != 0x80u ||
            (s[2] & 0xC0u) != 0x80u || (s[3] & 0xC0u) != 0x80u) return false;
        if (b0 == 0xF0u && s[1] < 0x90u) return false;
        if (b0 == 0xF4u && s[1] > 0x8Fu) return false;
        *out_len = 4u;
        return true;
    }
    return false;
}

bool lume_ml_is_valid_utf8(const char *s, size_t len) {
    if (!s) return false;
    size_t i = 0u;
    while (i < len) {
        size_t n = 0u;
        if (!valid_utf8_seq((const unsigned char *)s + i, len - i, &n)) return false;
        i += n;
    }
    return true;
}

size_t lume_ml_json_escape(char *dst, size_t dst_cap, const char *src, size_t src_len) {
    if (!dst || dst_cap == 0u) return 0u;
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
        } else if (c == '\n' || c == '\r' || c == '\t') {
            if (out + 2u >= dst_cap) break;
            dst[out++] = '\\';
            dst[out++] = (c == '\n') ? 'n' : ((c == '\r') ? 'r' : 't');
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
            if (!valid_utf8_seq((const unsigned char *)src + i, src_len - i, &seq_len)) {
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

/* ---- Strict JSON Cursor ---- */

typedef struct {
    const char *p;
    const char *end;
} JsonCur;

static void jskip(JsonCur *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n')) {
        c->p++;
    }
}

static bool jconsume(JsonCur *c, char ch) {
    jskip(c);
    if (c->p < c->end && *c->p == ch) {
        c->p++;
        return true;
    }
    return false;
}

static int jhex(unsigned char c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

static int jparse_hex4(const char *p, const char *end, uint32_t *out) {
    if ((size_t)(end - p) < 4u) return -EBADMSG;
    uint32_t cp = 0u;
    for (int i = 0; i < 4; i++) {
        int n = jhex((unsigned char)p[i]);
        if (n < 0) return -EBADMSG;
        cp = (cp << 4) | (uint32_t)n;
    }
    *out = cp;
    return 0;
}

static int jappend_utf8(uint32_t cp, char *out, size_t cap, size_t *w) {
    uint8_t tmp[4];
    size_t n = 0u;
    if (cp == 0u || cp > 0x10FFFFu) return -EBADMSG;
    if (cp >= 0xD800u && cp <= 0xDFFFu) return -EBADMSG;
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
    } else {
        tmp[0] = (uint8_t)(0xF0u | (cp >> 18));
        tmp[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
        tmp[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
        n = 4u;
    }
    if (out && cap > 0u) {
        if (*w + n >= cap) return -EMSGSIZE;
        memcpy(out + *w, tmp, n);
        *w += n;
    }
    return 0;
}

static int jparse_str(JsonCur *c, char *out, size_t cap) {
    jskip(c);
    if (c->p >= c->end || *c->p != '"') return -EBADMSG;
    c->p++;
    size_t w = 0u;
    while (c->p < c->end && *c->p != '"') {
        unsigned char ch = (unsigned char)*c->p;
        if (ch < 0x20u) return -EBADMSG;
        if (ch == '\\') {
            c->p++;
            if (c->p >= c->end) return -EBADMSG;
            char esc = *c->p++;
            if (esc == 'u') {
                uint32_t u1 = 0u;
                if (jparse_hex4(c->p, c->end, &u1) != 0) return -EBADMSG;
                c->p += 4;
                uint32_t cp = u1;
                if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                    if ((size_t)(c->end - c->p) < 6u || c->p[0] != '\\' || c->p[1] != 'u') {
                        return -EBADMSG;
                    }
                    c->p += 2;
                    uint32_t u2 = 0u;
                    if (jparse_hex4(c->p, c->end, &u2) != 0) return -EBADMSG;
                    c->p += 4;
                    if (u2 < 0xDC00u || u2 > 0xDFFFu) return -EBADMSG;
                    cp = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
                } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
                    return -EBADMSG;
                }
                int rc = jappend_utf8(cp, out, cap, &w);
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
                default: return -EBADMSG;
            }
            if (out && cap > 0u) {
                if (w + 1u >= cap) return -EMSGSIZE;
                out[w++] = (char)ch;
            }
            continue;
        }
        if (ch >= 0x80u) {
            size_t seq_len = 0u;
            if (!valid_utf8_seq((const unsigned char *)c->p, (size_t)(c->end - c->p), &seq_len)) {
                return -EBADMSG;
            }
            if (out && cap > 0u) {
                if (w + seq_len >= cap) return -EMSGSIZE;
                memcpy(out + w, c->p, seq_len);
                w += seq_len;
            }
            c->p += seq_len;
            continue;
        }
        c->p++;
        if (out && cap > 0u) {
            if (w + 1u >= cap) return -EMSGSIZE;
            out[w++] = (char)ch;
        }
    }
    if (c->p >= c->end || *c->p != '"') return -EBADMSG;
    c->p++;
    if (out && cap > 0u) out[w] = '\0';
    return 0;
}

static int jparse_u64(JsonCur *c, uint64_t *out) {
    jskip(c);
    if (c->p >= c->end || *c->p < '0' || *c->p > '9') return -EBADMSG;
    if (*c->p == '0' && c->p + 1 < c->end && c->p[1] >= '0' && c->p[1] <= '9') {
        return -EBADMSG;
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

static int jparse_double(JsonCur *c, double *out) {
    jskip(c);
    if (c->p >= c->end) return -EBADMSG;
    const char *start = c->p;
    if (*c->p == '-') c->p++;
    if (c->p >= c->end || *c->p < '0' || *c->p > '9') return -EBADMSG;
    if (*c->p == '0' && c->p + 1 < c->end && c->p[1] >= '0' && c->p[1] <= '9') return -EBADMSG;
    while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
    if (c->p < c->end && *c->p == '.') {
        c->p++;
        if (c->p >= c->end || *c->p < '0' || *c->p > '9') return -EBADMSG;
        while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
    }
    if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
        c->p++;
        if (c->p < c->end && (*c->p == '+' || *c->p == '-')) c->p++;
        if (c->p >= c->end || *c->p < '0' || *c->p > '9') return -EBADMSG;
        while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
    }
    size_t n = (size_t)(c->p - start);
    if (n == 0u || n >= 64u) return -EBADMSG;
    char tmp[64];
    memcpy(tmp, start, n);
    tmp[n] = '\0';
    char *end = NULL;
    errno = 0;
    double val = strtod(tmp, &end);
    if (errno != 0 || !end || *end != '\0' || !isfinite(val)) return -EBADMSG;
    *out = val;
    return 0;
}

static int jparse_bool(JsonCur *c, bool *out) {
    jskip(c);
    if ((size_t)(c->end - c->p) >= 4u && memcmp(c->p, "true", 4u) == 0) {
        c->p += 4;
        *out = true;
        return 0;
    }
    if ((size_t)(c->end - c->p) >= 5u && memcmp(c->p, "false", 5u) == 0) {
        c->p += 5;
        *out = false;
        return 0;
    }
    return -EBADMSG;
}

/* ---- Contract 6 Manifest & Lifecycle ---- */

const char *lume_ml_adapter_state_str(LumeMlAdapterState state) {
    switch (state) {
        case LUME_ML_STATE_STARTING: return "starting";
        case LUME_ML_STATE_ACTIVE:   return "active";
        case LUME_ML_STATE_IDLE:     return "idle";
        case LUME_ML_STATE_DRAINING: return "draining";
        case LUME_ML_STATE_STOPPED:  return "stopped";
        default:                     return "stopped";
    }
}

const char *lume_ml_auth_strength_str(LumeMlAuthStrength auth) {
    switch (auth) {
        case LUME_ML_AUTH_CRYPTOGRAPHIC: return "cryptographic";
        case LUME_ML_AUTH_TOKEN:         return "token";
        case LUME_ML_AUTH_NONE:
        default:                         return "none";
    }
}

static bool valid_adapter_name(const char *s) {
    if (!s || s[0] == '\0') return false;
    size_t len = strlen(s);
    if (len > 64u) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  (i > 0u && (c == '_' || c == '-'));
        if (!ok) return false;
    }
    return true;
}

static bool valid_req_id(const char *s) {
    if (!s || s[0] == '\0') return false;
    size_t len = strlen(s);
    if (len > LUME_ML_REQ_ID_MAX) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x21u || c > 0x7Eu) return false;
    }
    return true;
}

static bool valid_text_field(const char *s, size_t max_len) {
    if (!s || s[0] == '\0') return false;
    size_t len = strlen(s);
    if (len > max_len || !lume_ml_is_valid_utf8(s, len)) return false;
    bool has_non_space = false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20u || c == 0x7Fu) return false;
        if (c != ' ') has_non_space = true;
    }
    return has_non_space;
}

void lume_ml_manifest_init_default(LumeMlAdapterManifest *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    snprintf(out->adapter, sizeof(out->adapter), "%s", LUME_ML_ADAPTER_NAME);
    snprintf(out->activation, sizeof(out->activation), "%s", "on_demand");
    snprintf(out->isolation, sizeof(out->isolation), "%s", "separate_process");
    out->idle_timeout_ms = LUME_ML_IDLE_DEFAULT_MS;
    out->heartbeat_interval_ms = LUME_ML_HB_DEFAULT_MS;
    out->max_rss_mb = LUME_ML_RSS_DEFAULT_MB;
    out->max_fds = LUME_ML_FDS_DEFAULT;
    snprintf(out->auth_strength, sizeof(out->auth_strength), "%s", "cryptographic");
}

int lume_ml_manifest_validate(const LumeMlAdapterManifest *m) {
    if (!m) return -EINVAL;
    if (!valid_adapter_name(m->adapter)) return -EINVAL;
    if (strcmp(m->activation, "on_demand") != 0 && strcmp(m->activation, "always_on") != 0) {
        return -EINVAL;
    }
    if (strcmp(m->isolation, "separate_process") != 0) return -EINVAL;
    if (m->idle_timeout_ms < LUME_ML_IDLE_MIN_MS || m->idle_timeout_ms > LUME_ML_IDLE_MAX_MS) {
        return -EINVAL;
    }
    if (m->heartbeat_interval_ms < LUME_ML_HB_MIN_MS || m->heartbeat_interval_ms > LUME_ML_HB_MAX_MS) {
        return -EINVAL;
    }
    if (m->max_rss_mb < LUME_ML_RSS_MIN_MB || m->max_rss_mb > LUME_ML_RSS_MAX_MB) return -EINVAL;
    if (m->max_fds < LUME_ML_FDS_MIN || m->max_fds > LUME_ML_FDS_MAX) return -EINVAL;
    if (strcmp(m->auth_strength, "cryptographic") != 0 &&
        strcmp(m->auth_strength, "token") != 0 &&
        strcmp(m->auth_strength, "none") != 0) {
        return -EINVAL;
    }
    return 0;
}

int lume_ml_manifest_parse_json(const char *json, size_t json_len, LumeMlAdapterManifest *out) {
    if (!json || json_len == 0u || !out || memchr(json, '\0', json_len) != NULL) return -EINVAL;
    LumeMlAdapterManifest tmp;
    memset(&tmp, 0, sizeof(tmp));

    JsonCur c = { json, json + json_len };
    if (!jconsume(&c, '{')) return -EBADMSG;

    uint32_t seen = 0u;
    if (!jconsume(&c, '}')) {
        for (;;) {
            char key[64];
            if (jparse_str(&c, key, sizeof(key)) != 0) return -EBADMSG;
            if (!jconsume(&c, ':')) return -EBADMSG;

            uint32_t bit = 0u;
            if (strcmp(key, "adapter") == 0) {
                bit = 1u << 0;
                if (jparse_str(&c, tmp.adapter, sizeof(tmp.adapter)) != 0) return -EBADMSG;
            } else if (strcmp(key, "activation") == 0) {
                bit = 1u << 1;
                if (jparse_str(&c, tmp.activation, sizeof(tmp.activation)) != 0) return -EBADMSG;
            } else if (strcmp(key, "isolation") == 0) {
                bit = 1u << 2;
                if (jparse_str(&c, tmp.isolation, sizeof(tmp.isolation)) != 0) return -EBADMSG;
            } else if (strcmp(key, "idle_timeout_ms") == 0) {
                bit = 1u << 3;
                uint64_t v = 0u;
                if (jparse_u64(&c, &v) != 0 || v > UINT32_MAX) return -EBADMSG;
                tmp.idle_timeout_ms = (uint32_t)v;
            } else if (strcmp(key, "heartbeat_interval_ms") == 0) {
                bit = 1u << 4;
                uint64_t v = 0u;
                if (jparse_u64(&c, &v) != 0 || v > UINT32_MAX) return -EBADMSG;
                tmp.heartbeat_interval_ms = (uint32_t)v;
            } else if (strcmp(key, "max_rss_mb") == 0) {
                bit = 1u << 5;
                uint64_t v = 0u;
                if (jparse_u64(&c, &v) != 0 || v > UINT32_MAX) return -EBADMSG;
                tmp.max_rss_mb = (uint32_t)v;
            } else if (strcmp(key, "max_fds") == 0) {
                bit = 1u << 6;
                uint64_t v = 0u;
                if (jparse_u64(&c, &v) != 0 || v > UINT32_MAX) return -EBADMSG;
                tmp.max_fds = (uint32_t)v;
            } else if (strcmp(key, "auth_strength") == 0) {
                bit = 1u << 7;
                if (jparse_str(&c, tmp.auth_strength, sizeof(tmp.auth_strength)) != 0) return -EBADMSG;
            } else {
                return -EBADMSG; /* additionalProperties: false */
            }

            if ((seen & bit) != 0u) return -EBADMSG;
            seen |= bit;

            if (jconsume(&c, '}')) break;
            if (!jconsume(&c, ',')) return -EBADMSG;
        }
    }

    jskip(&c);
    if (c.p != c.end || seen != 0xFFu) return -EBADMSG;

    int rc = lume_ml_manifest_validate(&tmp);
    if (rc != 0) return rc;
    *out = tmp;
    return 0;
}

int lume_ml_manifest_load_file(const char *path, LumeMlAdapterManifest *out) {
    if (!path || !out) return -EINVAL;
    FILE *fp = fopen(path, "rb");
    if (!fp) return -errno;
    char buf[4096];
    size_t n = fread(buf, 1u, sizeof(buf) - 1u, fp);
    int ferr = ferror(fp);
    bool eof = feof(fp) != 0;
    fclose(fp);
    if (ferr || (!eof && n == sizeof(buf) - 1u)) return -EIO;
    buf[n] = '\0';
    return lume_ml_manifest_parse_json(buf, n, out);
}

int lume_ml_manifest_format_json(const LumeMlAdapterManifest *m,
                                 char *out,
                                 size_t out_cap,
                                 size_t *out_len) {
    if (!m || !out || out_cap == 0u) return -EINVAL;
    int rc = lume_ml_manifest_validate(m);
    if (rc != 0) return rc;
    int n = snprintf(
        out, out_cap,
        "{\"adapter\":\"%s\",\"activation\":\"%s\",\"isolation\":\"%s\","
        "\"idle_timeout_ms\":%u,\"heartbeat_interval_ms\":%u,"
        "\"max_rss_mb\":%u,\"max_fds\":%u,\"auth_strength\":\"%s\"}",
        m->adapter, m->activation, m->isolation,
        m->idle_timeout_ms, m->heartbeat_interval_ms,
        m->max_rss_mb, m->max_fds, m->auth_strength);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) *out_len = (size_t)n;
    return 0;
}

int lume_ml_lifecycle_init(LumeMlLifecycle *lc,
                           const LumeMlAdapterManifest *manifest,
                           uint64_t now_ms) {
    if (!lc) return -EINVAL;
    LumeMlAdapterManifest m;
    if (manifest) {
        m = *manifest;
        int rc = lume_ml_manifest_validate(&m);
        if (rc != 0) return rc;
    } else {
        lume_ml_manifest_init_default(&m);
    }
    memset(lc, 0, sizeof(*lc));
    lc->manifest = m;
    lc->state = LUME_ML_STATE_STARTING;
    lc->stop_reason = LUME_ML_STOP_NONE;
    /* Fail-closed: active session auth_strength starts at NONE until cert pin verification succeeds. */
    lc->active_auth_strength = LUME_ML_AUTH_NONE;
    lc->started_ms = now_ms;
    lc->idle_since_ms = now_ms;
    lc->last_heartbeat_ms = now_ms;
    return 0;
}

int lume_ml_lifecycle_mark_ready(LumeMlLifecycle *lc, uint64_t now_ms) {
    if (!lc || lc->state != LUME_ML_STATE_STARTING) return -EINVAL;
    if (lc->active_tiles > 0u) {
        lc->state = LUME_ML_STATE_ACTIVE;
    } else {
        lc->state = LUME_ML_STATE_IDLE;
        lc->idle_since_ms = now_ms;
    }
    return 0;
}

int lume_ml_lifecycle_set_active_tiles(LumeMlLifecycle *lc,
                                       uint32_t active_tiles,
                                       uint64_t now_ms) {
    if (!lc || active_tiles > LUME_ML_MAX_TILES) return -EINVAL;
    lc->active_tiles = active_tiles;
    if (lc->state == LUME_ML_STATE_DRAINING || lc->state == LUME_ML_STATE_STOPPED) {
        return 0;
    }
    if (active_tiles > 0u) {
        lc->state = LUME_ML_STATE_ACTIVE;
        lc->idle_since_ms = now_ms;
    } else if (lc->state == LUME_ML_STATE_ACTIVE) {
        lc->state = LUME_ML_STATE_IDLE;
        lc->idle_since_ms = now_ms;
    }
    return 0;
}

void lume_ml_lifecycle_set_auth_strength(LumeMlLifecycle *lc, LumeMlAuthStrength auth) {
    if (!lc) return;
    lc->active_auth_strength = auth;
}

void lume_ml_lifecycle_request_drain(LumeMlLifecycle *lc, LumeMlStopReason reason) {
    if (!lc) return;
    if (lc->state != LUME_ML_STATE_STOPPED) {
        lc->state = LUME_ML_STATE_DRAINING;
        if (lc->stop_reason == LUME_ML_STOP_NONE) {
            lc->stop_reason = reason;
        }
    }
}

void lume_ml_lifecycle_mark_stopped(LumeMlLifecycle *lc) {
    if (!lc) return;
    lc->active_tiles = 0u;
    lc->state = LUME_ML_STATE_STOPPED;
}

int lume_ml_lifecycle_tick(LumeMlLifecycle *lc,
                           uint64_t now_ms,
                           uint32_t rss_mb,
                           uint32_t open_fds,
                           bool *emit_hb_out,
                           LumeMlHeartbeat *hb_out) {
    if (!lc) return -EINVAL;
    lc->last_rss_mb = rss_mb;
    lc->last_open_fds = open_fds;

    bool state_changed = false;
    if (lc->state != LUME_ML_STATE_DRAINING && lc->state != LUME_ML_STATE_STOPPED) {
        if (rss_mb > lc->manifest.max_rss_mb) {
            lc->state = LUME_ML_STATE_DRAINING;
            lc->stop_reason = LUME_ML_STOP_RSS_LIMIT;
            state_changed = true;
        } else if (open_fds > lc->manifest.max_fds) {
            lc->state = LUME_ML_STATE_DRAINING;
            lc->stop_reason = LUME_ML_STOP_FD_LIMIT;
            state_changed = true;
        } else if (lc->state == LUME_ML_STATE_IDLE &&
                   strcmp(lc->manifest.activation, "on_demand") == 0) {
            uint64_t idle_ms = (now_ms >= lc->idle_since_ms) ? (now_ms - lc->idle_since_ms) : 0u;
            if (idle_ms >= lc->manifest.idle_timeout_ms) {
                lc->state = LUME_ML_STATE_DRAINING;
                lc->stop_reason = LUME_ML_STOP_IDLE_TIMEOUT;
                state_changed = true;
            }
        }
    }

    uint64_t idle_ms = 0u;
    if (lc->state == LUME_ML_STATE_IDLE ||
        (lc->state == LUME_ML_STATE_DRAINING && lc->active_tiles == 0u)) {
        idle_ms = (now_ms >= lc->idle_since_ms) ? (now_ms - lc->idle_since_ms) : 0u;
    }

    bool due = !lc->has_emitted_hb || state_changed ||
               (now_ms >= lc->last_heartbeat_ms &&
                (now_ms - lc->last_heartbeat_ms) >= lc->manifest.heartbeat_interval_ms);

    if (emit_hb_out) *emit_hb_out = due;
    if (due) {
        lc->has_emitted_hb = true;
        lc->last_heartbeat_ms = now_ms;
        if (hb_out) {
            memset(hb_out, 0, sizeof(*hb_out));
            snprintf(hb_out->adapter, sizeof(hb_out->adapter), "%s", lc->manifest.adapter);
            hb_out->state = lc->state;
            hb_out->auth_strength = lc->active_auth_strength;
            hb_out->idle_ms = idle_ms;
            hb_out->rss_mb = rss_mb;
            hb_out->open_fds = open_fds;
            hb_out->active_tiles = lc->active_tiles;
        }
    }
    return 0;
}

int lume_ml_sample_resources(uint32_t *rss_mb_out, uint32_t *open_fds_out) {
    uint32_t rss_mb = 0u;
    uint32_t open_fds = 0u;

#if defined(__linux__)
    FILE *fp = fopen("/proc/self/statm", "r");
    if (fp) {
        unsigned long size_pages = 0ul;
        unsigned long res_pages = 0ul;
        if (fscanf(fp, "%lu %lu", &size_pages, &res_pages) == 2) {
            long pg = sysconf(_SC_PAGESIZE);
            if (pg > 0) {
                uint64_t bytes = (uint64_t)res_pages * (uint64_t)pg;
                rss_mb = (uint32_t)(bytes / (1024u * 1024u));
            }
        }
        fclose(fp);
    }
    DIR *dir = opendir("/proc/self/fd");
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (de->d_name[0] != '.') open_fds++;
        }
        closedir(dir);
        if (open_fds > 0u) open_fds--;
    }
#elif defined(__APPLE__)
    struct mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
        rss_mb = (uint32_t)(info.resident_size / (1024u * 1024u));
    } else {
        struct rusage ru;
        if (getrusage(RUSAGE_SELF, &ru) == 0) {
            rss_mb = (uint32_t)((uint64_t)ru.ru_maxrss / (1024u * 1024u));
        }
    }
    DIR *dir = opendir("/dev/fd");
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (de->d_name[0] != '.') open_fds++;
        }
        closedir(dir);
        if (open_fds > 0u) open_fds--;
    }
#else
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        rss_mb = (uint32_t)((uint64_t)ru.ru_maxrss / 1024u);
    }
    open_fds = 3u;
#endif

    if (rss_mb_out) *rss_mb_out = rss_mb;
    if (open_fds_out) *open_fds_out = open_fds;
    return 0;
}

int lume_ml_format_heartbeat_json(const LumeMlHeartbeat *hb,
                                  char *out,
                                  size_t out_cap,
                                  size_t *out_len) {
    if (!hb || !out || out_cap == 0u) return -EINVAL;
    if (!valid_adapter_name(hb->adapter) || hb->active_tiles > LUME_ML_MAX_TILES) return -EINVAL;
    int n = snprintf(
        out, out_cap,
        "{\"v\":%u,\"type\":\"adapter.heartbeat\",\"adapter\":\"%s\",\"state\":\"%s\","
        "\"auth_strength\":\"%s\",\"idle_ms\":%llu,\"rss_mb\":%u,\"open_fds\":%u,"
        "\"active_tiles\":%u}",
        LUME_ML_BUS_VERSION,
        hb->adapter,
        lume_ml_adapter_state_str(hb->state),
        lume_ml_auth_strength_str(hb->auth_strength),
        (unsigned long long)hb->idle_ms,
        hb->rss_mb,
        hb->open_fds,
        hb->active_tiles);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) *out_len = (size_t)n;
    return 0;
}

/* ---- Contract 3 Builders & Parser ---- */

int lume_ml_format_source_request(const char *req_id,
                                  const char *peer_id,
                                  const char *label,
                                  bool verified_crypto_pin,
                                  char *out,
                                  size_t out_cap,
                                  size_t *out_len) {
    if (!out || out_cap == 0u) return -EINVAL;
    /* Fail-closed invariant: NEVER claim cryptographic auth without verified pinned cert. */
    if (!verified_crypto_pin) {
        out[0] = '\0';
        return -EACCES;
    }
    if (!valid_req_id(req_id) ||
        !valid_text_field(peer_id, LUME_ML_PEER_ID_MAX) ||
        !valid_text_field(label, LUME_ML_BUS_LABEL_MAX)) {
        return -EINVAL;
    }

    char esc_req[LUME_ML_REQ_ID_MAX * 2u + 1u];
    char esc_peer[LUME_ML_PEER_ID_MAX * 2u + 1u];
    char esc_label[LUME_ML_BUS_LABEL_MAX * 2u + 1u];
    (void)lume_ml_json_escape(esc_req, sizeof(esc_req), req_id, strlen(req_id));
    (void)lume_ml_json_escape(esc_peer, sizeof(esc_peer), peer_id, strlen(peer_id));
    (void)lume_ml_json_escape(esc_label, sizeof(esc_label), label, strlen(label));

    int n = snprintf(
        out, out_cap,
        "{\"v\":%u,\"type\":\"source.request\",\"req_id\":\"%s\",\"protocol\":\"moonlight\","
        "\"peer_id\":\"%s\",\"label\":\"%s\",\"auth_strength\":\"cryptographic\"}",
        LUME_ML_BUS_VERSION, esc_req, esc_peer, esc_label);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) *out_len = (size_t)n;
    return 0;
}

int lume_ml_format_tile_upsert(uint32_t tile_id,
                               const char *label,
                               uint32_t width,
                               uint32_t height,
                               bool online,
                               bool audio_active,
                               char *out,
                               size_t out_cap,
                               size_t *out_len) {
    if (!out || out_cap == 0u || tile_id == 0u || !valid_text_field(label, LUME_ML_BUS_LABEL_MAX)) {
        return -EINVAL;
    }
    if (online && (width == 0u || height == 0u)) return -EINVAL;

    char esc_label[LUME_ML_BUS_LABEL_MAX * 2u + 1u];
    (void)lume_ml_json_escape(esc_label, sizeof(esc_label), label, strlen(label));

    int n = snprintf(
        out, out_cap,
        "{\"v\":%u,\"type\":\"tile.upsert\",\"tile_id\":%u,\"kind\":\"moonlight\","
        "\"label\":\"%s\",\"width\":%u,\"height\":%u,\"online\":%s,"
        "\"audio_active\":%s,\"single_window\":false}",
        LUME_ML_BUS_VERSION, tile_id, esc_label, width, height,
        online ? "true" : "false", audio_active ? "true" : "false");
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) *out_len = (size_t)n;
    return 0;
}

int lume_ml_format_input_release_all(uint32_t tile_id,
                                     uint64_t base_rev,
                                     char *out,
                                     size_t out_cap,
                                     size_t *out_len) {
    if (!out || out_cap == 0u) return -EINVAL;
    int n = snprintf(
        out, out_cap,
        "{\"v\":%u,\"type\":\"input.release_all\",\"tile_id\":%u,\"base_rev\":%llu}",
        LUME_ML_BUS_VERSION, tile_id, (unsigned long long)base_rev);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) *out_len = (size_t)n;
    return 0;
}

int lume_ml_bus_parse_line(const char *line, size_t line_len, LumeMlBusMsg *out) {
    if (!line || line_len == 0u || line_len > LUME_ML_BUS_LINE_MAX || !out ||
        memchr(line, '\0', line_len) != NULL) {
        return -EINVAL;
    }

    LumeMlBusMsg msg;
    memset(&msg, 0, sizeof(msg));

    JsonCur c = { line, line + line_len };
    if (!jconsume(&c, '{')) return -EBADMSG;

    uint64_t ver = 0u;
    uint32_t seen = 0u;
    char type_str[32] = {0};
    char kind_str[32] = {0};
    char action_str[32] = {0};
    char reason_str[32] = {0};
    bool has_nx = false, has_ny = false, has_code = false, has_down = false;
    bool has_tid = false, has_rep = false, has_fps = false, has_w = false, has_br = false;
    bool has_ok = false, has_text = false;

    if (!jconsume(&c, '}')) {
        for (;;) {
            char key[48];
            if (jparse_str(&c, key, sizeof(key)) != 0) return -EBADMSG;
            if (!jconsume(&c, ':')) return -EBADMSG;

            uint32_t bit = 0u;
            if (strcmp(key, "v") == 0) {
                bit = 1u << 0;
                if (jparse_u64(&c, &ver) != 0) return -EBADMSG;
            } else if (strcmp(key, "type") == 0) {
                bit = 1u << 1;
                if (jparse_str(&c, type_str, sizeof(type_str)) != 0) return -EBADMSG;
            } else if (strcmp(key, "tile_id") == 0) {
                bit = 1u << 2;
                uint64_t v = 0u;
                if (jparse_u64(&c, &v) != 0 || v > UINT32_MAX) return -EBADMSG;
                msg.tile_id = (uint32_t)v;
                msg.input_event.tile_id = (uint32_t)v;
                has_tid = true;
            } else if (strcmp(key, "req_id") == 0) {
                bit = 1u << 3;
                if (jparse_str(&c, msg.req_id, sizeof(msg.req_id)) != 0) return -EBADMSG;
            } else if (strcmp(key, "action") == 0) {
                bit = 1u << 4;
                if (jparse_str(&c, action_str, sizeof(action_str)) != 0) return -EBADMSG;
            } else if (strcmp(key, "reason") == 0) {
                bit = 1u << 5;
                if (jparse_str(&c, reason_str, sizeof(reason_str)) != 0) return -EBADMSG;
            } else if (strcmp(key, "replaced_by_tile_id") == 0) {
                bit = 1u << 6;
                uint64_t v = 0u;
                if (jparse_u64(&c, &v) != 0 || v > UINT32_MAX) return -EBADMSG;
                msg.replaced_by_tile_id = (uint32_t)v;
                has_rep = true;
            } else if (strcmp(key, "kind") == 0) {
                bit = 1u << 7;
                if (jparse_str(&c, kind_str, sizeof(kind_str)) != 0) return -EBADMSG;
            } else if (strcmp(key, "nx") == 0) {
                bit = 1u << 8;
                if (jparse_double(&c, &msg.input_event.nx) != 0) return -EBADMSG;
                has_nx = true;
            } else if (strcmp(key, "ny") == 0) {
                bit = 1u << 9;
                if (jparse_double(&c, &msg.input_event.ny) != 0) return -EBADMSG;
                has_ny = true;
            } else if (strcmp(key, "code") == 0) {
                bit = 1u << 10;
                uint64_t v = 0u;
                if (jparse_u64(&c, &v) != 0 || v > UINT32_MAX) return -EBADMSG;
                msg.input_event.code = (uint32_t)v;
                has_code = true;
            } else if (strcmp(key, "down") == 0) {
                bit = 1u << 11;
                if (jparse_bool(&c, &msg.input_event.down) != 0) return -EBADMSG;
                has_down = true;
            } else if (strcmp(key, "text") == 0) {
                bit = 1u << 12;
                if (jparse_str(&c, msg.input_event.text, sizeof(msg.input_event.text)) != 0) return -EBADMSG;
                has_text = true;
            } else if (strcmp(key, "base_rev") == 0) {
                bit = 1u << 13;
                if (jparse_u64(&c, &msg.base_rev) != 0) return -EBADMSG;
            } else if (strcmp(key, "state_rev") == 0) {
                bit = 1u << 14;
                if (jparse_u64(&c, &msg.state_rev) != 0) return -EBADMSG;
            } else if (strcmp(key, "visibility") == 0) {
                bit = 1u << 15;
                if (jparse_str(&c, msg.visibility, sizeof(msg.visibility)) != 0) return -EBADMSG;
            } else if (strcmp(key, "target_fps") == 0) {
                bit = 1u << 16;
                uint64_t v = 0u;
                if (jparse_u64(&c, &v) != 0 || v > UINT32_MAX) return -EBADMSG;
                msg.target_fps = (uint32_t)v;
                has_fps = true;
            } else if (strcmp(key, "max_width") == 0) {
                bit = 1u << 17;
                uint64_t v = 0u;
                if (jparse_u64(&c, &v) != 0 || v > UINT32_MAX) return -EBADMSG;
                msg.max_width = (uint32_t)v;
                has_w = true;
            } else if (strcmp(key, "max_bitrate_kbps") == 0) {
                bit = 1u << 18;
                uint64_t v = 0u;
                if (jparse_u64(&c, &v) != 0 || v > UINT32_MAX) return -EBADMSG;
                msg.max_bitrate_kbps = (uint32_t)v;
                has_br = true;
            } else if (strcmp(key, "ok") == 0) {
                bit = 1u << 19;
                if (jparse_bool(&c, &msg.ack_ok) != 0) return -EBADMSG;
                has_ok = true;
            } else if (strcmp(key, "error_code") == 0) {
                bit = 1u << 20;
                if (jparse_str(&c, msg.error_code, sizeof(msg.error_code)) != 0) return -EBADMSG;
            } else if (strcmp(key, "error") == 0) {
                bit = 1u << 21;
                if (jparse_str(&c, msg.error, sizeof(msg.error)) != 0) return -EBADMSG;
            } else if (strcmp(key, "nonce") == 0) {
                bit = 1u << 22;
                if (jparse_str(&c, msg.nonce, sizeof(msg.nonce)) != 0) return -EBADMSG;
            } else {
                return -EBADMSG; /* Strict additionalProperties: false */
            }

            if ((seen & bit) != 0u) return -EBADMSG;
            seen |= bit;

            if (jconsume(&c, '}')) break;
            if (!jconsume(&c, ',')) return -EBADMSG;
        }
    }

    jskip(&c);
    if (c.p != c.end || (seen & 3u) != 3u || ver != LUME_ML_BUS_VERSION) {
        return -EBADMSG;
    }

    /* Per-message-type strict allowed key bitmasks matching docs/contracts/tile-control-bus.schema.json
     * (enforces additionalProperties: false even for keys belonging to OTHER message types). */
    const uint32_t k_allow_input_event =
        (1u << 0) | (1u << 1) | (1u << 2) | (1u << 7) | (1u << 8) |
        (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12);
    const uint32_t k_allow_input_release_all =
        (1u << 0) | (1u << 1) | (1u << 2) | (1u << 13);
    const uint32_t k_allow_source_evict =
        (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 6);
    const uint32_t k_allow_source_decision =
        (1u << 0) | (1u << 1) | (1u << 3) | (1u << 4) | (1u << 13);
    const uint32_t k_allow_tile_qos =
        (1u << 0) | (1u << 1) | (1u << 2) | (1u << 13) | (1u << 15) |
        (1u << 16) | (1u << 17) | (1u << 18);
    const uint32_t k_allow_ack =
        (1u << 0) | (1u << 1) | (1u << 14) | (1u << 19) |
        (1u << 20) | (1u << 21) | (1u << 22);

    if (strcmp(type_str, "input.event") == 0) {
        if ((seen & ~k_allow_input_event) != 0u) return -EBADMSG;
        if (!has_tid || msg.tile_id == 0u || !has_nx || !has_ny || !has_code || !has_down) {
            return -EBADMSG;
        }
        if (strcmp(kind_str, "pointer_abs") == 0)      msg.input_event.kind = LUME_ML_INPUT_POINTER_ABS;
        else if (strcmp(kind_str, "pointer_rel") == 0) msg.input_event.kind = LUME_ML_INPUT_POINTER_REL;
        else if (strcmp(kind_str, "mouse_btn") == 0)   msg.input_event.kind = LUME_ML_INPUT_MOUSE_BTN;
        else if (strcmp(kind_str, "wheel") == 0)       msg.input_event.kind = LUME_ML_INPUT_WHEEL;
        else if (strcmp(kind_str, "key") == 0)         msg.input_event.kind = LUME_ML_INPUT_KEY;
        else if (strcmp(kind_str, "text") == 0) {
            if (!has_text || msg.input_event.text[0] == '\0') return -EBADMSG;
            msg.input_event.kind = LUME_ML_INPUT_TEXT;
        } else {
            return -EBADMSG;
        }
        msg.type = LUME_ML_BUS_INPUT_EVENT;
    } else if (strcmp(type_str, "input.release_all") == 0) {
        if ((seen & ~k_allow_input_release_all) != 0u) return -EBADMSG;
        if (!has_tid) return -EBADMSG;
        msg.type = LUME_ML_BUS_INPUT_RELEASE_ALL;
    } else if (strcmp(type_str, "source.evict") == 0) {
        if ((seen & ~k_allow_source_evict) != 0u) return -EBADMSG;
        if (!has_tid || msg.tile_id == 0u || !has_rep) return -EBADMSG;
        if (msg.replaced_by_tile_id != 0u && msg.replaced_by_tile_id == msg.tile_id) return -EBADMSG;
        if (strcmp(reason_str, "fifo_capacity") == 0)       msg.evict_reason = LUME_ML_EVICT_FIFO_CAPACITY;
        else if (strcmp(reason_str, "operator_close") == 0) msg.evict_reason = LUME_ML_EVICT_OPERATOR_CLOSE;
        else if (strcmp(reason_str, "revoked") == 0)        msg.evict_reason = LUME_ML_EVICT_REVOKED;
        else return -EBADMSG;
        msg.type = LUME_ML_BUS_SOURCE_EVICT;
    } else if (strcmp(type_str, "source.decision") == 0) {
        if ((seen & ~k_allow_source_decision) != 0u) return -EBADMSG;
        if (!valid_req_id(msg.req_id)) return -EBADMSG;
        if (strcmp(action_str, "allow") == 0)               msg.consent_action = LUME_ML_CONSENT_ALLOW;
        else if (strcmp(action_str, "allow_remember") == 0) msg.consent_action = LUME_ML_CONSENT_ALLOW_REMEMBER;
        else if (strcmp(action_str, "deny") == 0)           msg.consent_action = LUME_ML_CONSENT_DENY;
        else return -EBADMSG;
        msg.type = LUME_ML_BUS_SOURCE_DECISION;
    } else if (strcmp(type_str, "tile.qos") == 0) {
        if ((seen & ~k_allow_tile_qos) != 0u) return -EBADMSG;
        if (!has_tid || msg.tile_id == 0u || !has_fps || !has_w || !has_br) return -EBADMSG;
        if (strcmp(msg.visibility, "focus") != 0 &&
            strcmp(msg.visibility, "peripheral") != 0 &&
            strcmp(msg.visibility, "hidden") != 0) {
            return -EBADMSG;
        }
        msg.type = LUME_ML_BUS_TILE_QOS;
    } else if (strcmp(type_str, "source.ping") == 0) {
        if ((seen & ~3u) != 0u) return -EBADMSG;
        msg.type = LUME_ML_BUS_SOURCE_PING;
    } else if (strcmp(type_str, "source.reset") == 0) {
        if ((seen & ~3u) != 0u) return -EBADMSG;
        msg.type = LUME_ML_BUS_SOURCE_RESET;
    } else if (strcmp(type_str, "ack") == 0) {
        if ((seen & ~k_allow_ack) != 0u) return -EBADMSG;
        if (!has_ok) return -EBADMSG;
        if ((seen & (1u << 14)) != 0u && msg.state_rev == 0u) return -EBADMSG;
        msg.type = LUME_ML_BUS_ACK;
    } else {
        return -EPROTONOSUPPORT;
    }

    *out = msg;
    return 0;
}
