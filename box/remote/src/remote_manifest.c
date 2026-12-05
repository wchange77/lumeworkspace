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

static bool is_ident_char(unsigned char c) {
    return isalnum(c) || c == '_';
}

static bool ascii_ieq(const char *a, size_t a_len, const char *b) {
    size_t b_len = strlen(b);
    if (a_len != b_len) return false;
    for (size_t i = 0u; i < a_len; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    }
    return true;
}

static bool is_link_command(const char *cmd, size_t cmd_len) {
    static const char *const k_cmds[] = {
        "target_link_libraries",
        "link_libraries",
        "find_library",
        "find_package",
        "pkg_check_modules",
        "add_subdirectory"
    };
    for (size_t i = 0u; i < sizeof(k_cmds) / sizeof(k_cmds[0]); i++) {
        if (ascii_ieq(cmd, cmd_len, k_cmds[i])) return true;
    }
    return false;
}

static bool contains_forbidden_lib_token(const char *buf, size_t len) {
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
    for (size_t i = 0u; i < sizeof(k_forbidden) / sizeof(k_forbidden[0]); i++) {
        if (ascii_icontains(buf, len, k_forbidden[i])) return true;
    }
    return false;
}

static bool contains_forbidden_lflag(const char *buf, size_t len) {
    static const char *const k_flags[] = {
        "-lfreerdp",
        "-lvnc",
        "-ldeskflow",
        "-lmoonlight",
        "-luxplay",
        "-ldns_sd"
    };
    for (size_t i = 0u; i < sizeof(k_flags) / sizeof(k_flags[0]); i++) {
        if (ascii_icontains(buf, len, k_flags[i])) return true;
    }
    return false;
}

int lume_remote_check_build_text_no_forbidden_links(const char *text, size_t len) {
    if (!text) return -EINVAL;

    /* Strip '#' comments (outside quoted strings) into a clean scan buffer so multi-line
     * CMake commands like target_link_libraries(app PRIVATE\n  deskflow\n) are inspected whole. */
    char *clean = (char *)malloc(len + 1u);
    if (!clean) return -ENOMEM;

    size_t clen = 0u;
    bool in_quote = false;
    bool in_comment = false;
    for (size_t i = 0u; i < len; i++) {
        char ch = text[i];
        if (in_comment) {
            if (ch == '\n') {
                in_comment = false;
                clean[clen++] = '\n';
            }
            continue;
        }
        if (in_quote) {
            clean[clen++] = ch;
            if (ch == '\\' && i + 1u < len) {
                clean[clen++] = text[++i];
            } else if (ch == '"') {
                in_quote = false;
            }
            continue;
        }
        if (ch == '#') {
            in_comment = true;
            continue;
        }
        if (ch == '"') {
            in_quote = true;
        }
        clean[clen++] = ch;
    }
    clean[clen] = '\0';

    /* Catch any raw -l<forbidden> linker flag anywhere in non-comment build text. */
    if (contains_forbidden_lflag(clean, clen)) {
        free(clean);
        return -EPERM;
    }

    /* Parse multi-line CMake command invocations: <ident> [ws] '(' <nested balanced body> ')'. */
    size_t i = 0u;
    while (i < clen) {
        if (!is_ident_char((unsigned char)clean[i])) {
            i++;
            continue;
        }
        size_t cmd_start = i;
        while (i < clen && is_ident_char((unsigned char)clean[i])) i++;
        size_t cmd_len = i - cmd_start;

        size_t j = i;
        while (j < clen && (clean[j] == ' ' || clean[j] == '\t' || clean[j] == '\r' || clean[j] == '\n')) {
            j++;
        }
        if (j >= clen || clean[j] != '(') {
            continue;
        }

        /* Collect full balanced argument body across arbitrarily many lines. */
        size_t body_start = j + 1u;
        size_t k = body_start;
        int depth = 1;
        bool q = false;
        while (k < clen && depth > 0) {
            char c = clean[k];
            if (q) {
                if (c == '\\' && k + 1u < clen) {
                    k += 2u;
                    continue;
                }
                if (c == '"') q = false;
            } else {
                if (c == '"') q = true;
                else if (c == '(') depth++;
                else if (c == ')') depth--;
            }
            k++;
        }
        size_t body_end = (depth == 0 && k > body_start) ? (k - 1u) : clen;
        if (is_link_command(clean + cmd_start, cmd_len) &&
            contains_forbidden_lib_token(clean + body_start, body_end - body_start)) {
            free(clean);
            return -EPERM;
        }
        i = k;
    }

    free(clean);
    return 0;
}
