/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_remote_plugin.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *p;
    const char *end;
} RJsonCur;

static void rskip(RJsonCur *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n')) {
        c->p++;
    }
}

static bool rconsume(RJsonCur *c, char ch) {
    rskip(c);
    if (c->p < c->end && *c->p == ch) {
        c->p++;
        return true;
    }
    return false;
}

static int rparse_str(RJsonCur *c, char *out, size_t cap) {
    rskip(c);
    if (c->p >= c->end || *c->p != '"') return -EBADMSG;
    c->p++;
    size_t w = 0u;
    while (c->p < c->end && *c->p != '"') {
        unsigned char ch = (unsigned char)*c->p++;
        if (ch < 0x20u) return -EBADMSG;
        if (ch == '\\') {
            if (c->p >= c->end) return -EBADMSG;
            char esc = *c->p++;
            switch (esc) {
                case '"':  ch = '"';  break;
                case '\\': ch = '\\'; break;
                case '/':  ch = '/';  break;
                case 'n':  ch = '\n'; break;
                case 'r':  ch = '\r'; break;
                case 't':  ch = '\t'; break;
                default:   return -EBADMSG;
            }
        }
        if (w + 1u >= cap) return -EMSGSIZE;
        out[w++] = (char)ch;
    }
    if (c->p >= c->end || *c->p != '"') return -EBADMSG;
    c->p++;
    out[w] = '\0';
    return 0;
}

static int rparse_u32(RJsonCur *c, uint32_t *out) {
    rskip(c);
    if (c->p >= c->end || *c->p < '0' || *c->p > '9') return -EBADMSG;
    if (*c->p == '0' && c->p + 1 < c->end && c->p[1] >= '0' && c->p[1] <= '9') return -EBADMSG;
    uint64_t v = 0u;
    while (c->p < c->end && *c->p >= '0' && *c->p <= '9') {
        uint64_t d = (uint64_t)(*c->p++ - '0');
        if (v > (UINT32_MAX - d) / 10u) return -ERANGE;
        v = v * 10u + d;
    }
    *out = (uint32_t)v;
    return 0;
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

int lume_remote_manifest_validate(const LumeRemoteManifest *m) {
    if (!m) return -EINVAL;
    if (!valid_adapter_name(m->adapter)) return -EINVAL;
    if (strcmp(m->activation, "on_demand") != 0 && strcmp(m->activation, "always_on") != 0) {
        return -EINVAL;
    }
    if (strcmp(m->isolation, "separate_process") != 0) return -EINVAL;
    if (m->idle_timeout_ms < 1000u || m->idle_timeout_ms > 300000u) return -EINVAL;
    if (m->heartbeat_interval_ms < 500u || m->heartbeat_interval_ms > 10000u) return -EINVAL;
    if (m->max_rss_mb < 16u || m->max_rss_mb > 2048u) return -EINVAL;
    if (m->max_fds < 16u || m->max_fds > 4096u) return -EINVAL;
    if (strcmp(m->auth_strength, "cryptographic") != 0 &&
        strcmp(m->auth_strength, "token") != 0 &&
        strcmp(m->auth_strength, "none") != 0) {
        return -EINVAL;
    }
    return 0;
}

int lume_remote_manifest_parse_json(const char *json, size_t len, LumeRemoteManifest *out) {
    if (!json || len == 0u || !out || memchr(json, '\0', len) != NULL) return -EINVAL;
    LumeRemoteManifest tmp;
    memset(&tmp, 0, sizeof(tmp));

    RJsonCur c = { json, json + len };
    if (!rconsume(&c, '{')) return -EBADMSG;

    uint32_t seen = 0u;
    if (!rconsume(&c, '}')) {
        for (;;) {
            char key[48];
            if (rparse_str(&c, key, sizeof(key)) != 0) return -EBADMSG;
            if (!rconsume(&c, ':')) return -EBADMSG;

            uint32_t bit = 0u;
            if (strcmp(key, "adapter") == 0) {
                bit = 1u << 0;
                if (rparse_str(&c, tmp.adapter, sizeof(tmp.adapter)) != 0) return -EBADMSG;
            } else if (strcmp(key, "activation") == 0) {
                bit = 1u << 1;
                if (rparse_str(&c, tmp.activation, sizeof(tmp.activation)) != 0) return -EBADMSG;
            } else if (strcmp(key, "isolation") == 0) {
                bit = 1u << 2;
                if (rparse_str(&c, tmp.isolation, sizeof(tmp.isolation)) != 0) return -EBADMSG;
            } else if (strcmp(key, "idle_timeout_ms") == 0) {
                bit = 1u << 3;
                if (rparse_u32(&c, &tmp.idle_timeout_ms) != 0) return -EBADMSG;
            } else if (strcmp(key, "heartbeat_interval_ms") == 0) {
                bit = 1u << 4;
                if (rparse_u32(&c, &tmp.heartbeat_interval_ms) != 0) return -EBADMSG;
            } else if (strcmp(key, "max_rss_mb") == 0) {
                bit = 1u << 5;
                if (rparse_u32(&c, &tmp.max_rss_mb) != 0) return -EBADMSG;
            } else if (strcmp(key, "max_fds") == 0) {
                bit = 1u << 6;
                if (rparse_u32(&c, &tmp.max_fds) != 0) return -EBADMSG;
            } else if (strcmp(key, "auth_strength") == 0) {
                bit = 1u << 7;
                if (rparse_str(&c, tmp.auth_strength, sizeof(tmp.auth_strength)) != 0) return -EBADMSG;
            } else {
                return -EBADMSG; /* Contract 6 additionalProperties: false */
            }

            if ((seen & bit) != 0u) return -EBADMSG;
            seen |= bit;

            if (rconsume(&c, '}')) break;
            if (!rconsume(&c, ',')) return -EBADMSG;
        }
    }

    rskip(&c);
    if (c.p != c.end || seen != 0xFFu) return -EBADMSG;
    int rc = lume_remote_manifest_validate(&tmp);
    if (rc != 0) return rc;
    *out = tmp;
    return 0;
}

int lume_remote_manifest_load_file(const char *path, LumeRemoteManifest *out) {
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
    return lume_remote_manifest_parse_json(buf, n, out);
}

static bool ascii_icontains(const char *hay, size_t hay_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0u || nlen > hay_len) return false;
    for (size_t i = 0u; i + nlen <= hay_len; i++) {
        size_t j = 0u;
        while (j < nlen && tolower((unsigned char)hay[i + j]) == tolower((unsigned char)needle[j])) {
            j++;
        }
        if (j == nlen) return true;
    }
    return false;
}

static bool line_is_link_directive(const char *line, size_t len) {
    static const char *const k_dirs[] = {
        "target_link_libraries",
        "link_libraries",
        "find_library",
        "find_package",
        "pkg_check_modules",
        "add_subdirectory",
        "-lfreerdp",
        "-lvnc",
        "-ldeskflow",
        "-lmoonlight",
        "-luxplay",
        "-ldns_sd"
    };
    for (size_t i = 0u; i < sizeof(k_dirs) / sizeof(k_dirs[0]); i++) {
        if (ascii_icontains(line, len, k_dirs[i])) return true;
    }
    return false;
}

int lume_remote_check_build_text_no_forbidden_links(const char *text, size_t len) {
    if (!text) return -EINVAL;
    static const char *const k_forbidden[] = {
        "freerdp",
        "libvncserver",
        "vncserver",
        "vncclient",
        "deskflow",
        "moonlight-common-c",
        "uxplay",
        "mediamtx",
        "miraclecast",
        "mdnsresponder",
        "dns_sd"
    };

    const char *p = text;
    const char *end = text + len;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        const char *line_end = nl ? nl : end;
        const char *hash = (const char *)memchr(p, '#', (size_t)(line_end - p));
        size_t code_len = (size_t)((hash ? hash : line_end) - p);

        if (code_len > 0u && line_is_link_directive(p, code_len)) {
            for (size_t i = 0u; i < sizeof(k_forbidden) / sizeof(k_forbidden[0]); i++) {
                if (ascii_icontains(p, code_len, k_forbidden[i])) {
                    return -EPERM;
                }
            }
        }
        p = nl ? (nl + 1) : end;
    }
    return 0;
}
