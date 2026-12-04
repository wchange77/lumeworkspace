/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_stream_url.h"
#include "stream_internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

const char *lume_stream_scheme_name(LumeStreamScheme scheme) {
    switch (scheme) {
        case LUME_STREAM_SCHEME_RTSP:   return "rtsp";
        case LUME_STREAM_SCHEME_RTMP:   return "rtmp";
        case LUME_STREAM_SCHEME_SRT:    return "srt";
        case LUME_STREAM_SCHEME_HTTP:   return "http";
        case LUME_STREAM_SCHEME_HTTPS:  return "https";
        case LUME_STREAM_SCHEME_UDP:    return "udp";
        case LUME_STREAM_SCHEME_MPEGTS: return "mpegts";
        default:                        return "unknown";
    }
}

static bool ascii_ci_eq(const char *a, size_t alen, const char *b) {
    size_t blen = strlen(b);
    if (alen != blen) return false;
    for (size_t i = 0u; i < alen; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static bool ascii_ci_contains(const char *hay, size_t hlen, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0u || nlen > hlen) return false;
    for (size_t i = 0u; i + nlen <= hlen; i++) {
        size_t j = 0u;
        while (j < nlen &&
               tolower((unsigned char)hay[i + j]) == tolower((unsigned char)needle[j])) {
            j++;
        }
        if (j == nlen) return true;
    }
    return false;
}

static bool is_forbidden_shell_char(unsigned char c) {
    switch (c) {
        case '`':
        case '$':
        case ';':
        case '|':
        case '<':
        case '>':
        case '\'':
        case '"':
        case '\\':
        case '(':
        case ')':
        case '{':
        case '}':
        case '*':
        case '^':
        case '!':
            return true;
        default:
            return false;
    }
}

static bool contains_forbidden_proto_token(const char *s, size_t len) {
    static const char *const k_forbidden[] = {
        "file:",
        "pipe:",
        "concat:",
        "subfile:",
        "crypto:",
        "cache:",
        "data:",
        "fd:",
        "gopher:",
        "javascript:"
    };
    for (size_t i = 0u; i < sizeof(k_forbidden) / sizeof(k_forbidden[0]); i++) {
        if (ascii_ci_contains(s, len, k_forbidden[i])) {
            return true;
        }
    }
    return false;
}

static bool classify_host_ip(const char *host,
                             bool *is_loopback_out,
                             bool *is_metadata_out) {
    *is_loopback_out = false;
    *is_metadata_out = false;

    if (ascii_ci_eq(host, strlen(host), "localhost") ||
        ascii_ci_eq(host, strlen(host), "localhost.localdomain")) {
        *is_loopback_out = true;
        return true;
    }

    struct in_addr v4;
    if (inet_pton(AF_INET, host, &v4) == 1) {
        uint32_t addr = ntohl(v4.s_addr);
        /* 127.0.0.0/8 or 0.0.0.0/8 */
        if ((addr >> 24) == 127u || (addr >> 24) == 0u) {
            *is_loopback_out = true;
        }
        /* Cloud metadata link-local IP (0xA9FEA9FE) */
        if (addr == 0xA9FEA9FEu) {
            *is_metadata_out = true;
        }
        return true;
    }

    struct in6_addr v6;
    if (inet_pton(AF_INET6, host, &v6) == 1) {
        bool all_zero = true;
        bool is_v6_loopback = true;
        for (int i = 0; i < 15; i++) {
            if (v6.s6_addr[i] != 0u) {
                all_zero = false;
                is_v6_loopback = false;
            }
        }
        if (v6.s6_addr[15] != 0u) all_zero = false;
        if (v6.s6_addr[15] != 1u) is_v6_loopback = false;
        if (all_zero || is_v6_loopback) {
            *is_loopback_out = true;
        }
        /* IPv4-mapped IPv6 ::ffff:a.b.c.d */
        static const uint8_t k_v4map[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFFu, 0xFFu};
        if (memcmp(v6.s6_addr, k_v4map, 12u) == 0) {
            uint32_t addr = ((uint32_t)v6.s6_addr[12] << 24) |
                            ((uint32_t)v6.s6_addr[13] << 16) |
                            ((uint32_t)v6.s6_addr[14] << 8) |
                            (uint32_t)v6.s6_addr[15];
            if ((addr >> 24) == 127u || (addr >> 24) == 0u) {
                *is_loopback_out = true;
            }
            if (addr == 0xA9FEA9FEu) {
                *is_metadata_out = true;
            }
        }
        return true;
    }
    return false;
}

static bool validate_hostname(const char *host, size_t len, bool is_ipv6) {
    if (len == 0u || len >= 256u) return false;
    if (is_ipv6) {
        struct in6_addr v6;
        return inet_pton(AF_INET6, host, &v6) == 1;
    }
    if (host[0] == '-' || host[0] == '.' || host[len - 1u] == '.') {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)host[i];
        bool ok = (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') ||
                  c == '.' || c == '-' || c == '_';
        if (!ok) return false;
    }
    return true;
}

int lume_stream_validate_url(const char *raw_url,
                             uint32_t allowed_scheme_mask,
                             uint32_t flags,
                             size_t max_len,
                             LumeStreamParsedUrl *out) {
    if (!raw_url || raw_url[0] == '\0') {
        return -EINVAL;
    }
    size_t cap_len = (max_len == 0u || max_len > LUME_STREAM_URL_MAX) ? LUME_STREAM_URL_MAX : max_len;
    size_t len = strnlen(raw_url, cap_len + 1u);
    if (len == 0u || len > cap_len) {
        return -EMSGSIZE;
    }
    if (!lume_stream_is_valid_utf8(raw_url, len)) {
        return -EINVAL;
    }
    if (raw_url[0] == '-') {
        return -EINVAL;
    }

    const char *qmark = NULL;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)raw_url[i];
        if (c <= 0x20u || c == 0x7Fu) {
            return -EINVAL;
        }
        if (is_forbidden_shell_char(c)) {
            return -EINVAL;
        }
        if (c == '?' && !qmark) {
            qmark = raw_url + i;
        }
        if (c == '&') {
            /* Single '&' is only permitted inside RFC 3986 query strings after '?';
             * reject '&&' everywhere and '&' in authority/path. */
            if (!qmark || (raw_url + i) == qmark + 1 || (i + 1u >= len)) {
                return -EINVAL;
            }
            if (raw_url[i + 1u] == '&') {
                return -EINVAL;
            }
        }
    }

    if (contains_forbidden_proto_token(raw_url, len)) {
        return -EINVAL;
    }

    const char *sep = strstr(raw_url, "://");
    if (!sep || sep == raw_url) {
        return -EINVAL;
    }
    size_t scheme_len = (size_t)(sep - raw_url);
    LumeStreamScheme scheme = LUME_STREAM_SCHEME_UNKNOWN;
    uint32_t scheme_bit = 0u;
    if (ascii_ci_eq(raw_url, scheme_len, "rtsp")) {
        scheme = LUME_STREAM_SCHEME_RTSP;
        scheme_bit = LUME_URL_SCHEME_RTSP;
    } else if (ascii_ci_eq(raw_url, scheme_len, "rtmp")) {
        scheme = LUME_STREAM_SCHEME_RTMP;
        scheme_bit = LUME_URL_SCHEME_RTMP;
    } else if (ascii_ci_eq(raw_url, scheme_len, "srt")) {
        scheme = LUME_STREAM_SCHEME_SRT;
        scheme_bit = LUME_URL_SCHEME_SRT;
    } else if (ascii_ci_eq(raw_url, scheme_len, "http")) {
        scheme = LUME_STREAM_SCHEME_HTTP;
        scheme_bit = LUME_URL_SCHEME_HTTP;
    } else if (ascii_ci_eq(raw_url, scheme_len, "https")) {
        scheme = LUME_STREAM_SCHEME_HTTPS;
        scheme_bit = LUME_URL_SCHEME_HTTPS;
    } else if (ascii_ci_eq(raw_url, scheme_len, "udp")) {
        scheme = LUME_STREAM_SCHEME_UDP;
        scheme_bit = LUME_URL_SCHEME_UDP;
    } else if (ascii_ci_eq(raw_url, scheme_len, "mpegts")) {
        scheme = LUME_STREAM_SCHEME_MPEGTS;
        scheme_bit = LUME_URL_SCHEME_MPEGTS;
    } else {
        return -EINVAL;
    }

    uint32_t mask = (allowed_scheme_mask == 0u) ? LUME_URL_MASK_ALL_PULL : allowed_scheme_mask;
    if ((mask & scheme_bit) == 0u) {
        return -EINVAL;
    }

    const char *rem = sep + 3;
    if (*rem == '\0') {
        return -EINVAL;
    }

    /* Extract authority up to '/', '?', or '#'. */
    const char *auth_end = rem;
    while (*auth_end != '\0' && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') {
        auth_end++;
    }
    if (auth_end == rem) {
        return -EINVAL;
    }

    /* Reject path traversal segments in path portion. */
    if (*auth_end == '/') {
        const char *path_end = auth_end;
        while (*path_end != '\0' && *path_end != '?' && *path_end != '#') {
            path_end++;
        }
        const char *p = auth_end;
        while (p < path_end) {
            if (p + 2 <= path_end && p[0] == '/' && p[1] == '.' &&
                p + 3 <= path_end && p[2] == '.' &&
                (p + 3 == path_end || p[3] == '/')) {
                return -EINVAL;
            }
            p++;
        }
    }

    /* Strip optional userinfo@ inside authority. */
    const char *host_port = rem;
    for (const char *p = rem; p < auth_end; p++) {
        if (*p == '@') {
            host_port = p + 1;
        }
    }
    if (host_port >= auth_end) {
        return -EINVAL;
    }

    char host[256];
    bool is_ipv6 = false;
    uint16_t port = 0u;
    const char *port_str = NULL;
    size_t port_len = 0u;

    if (*host_port == '[') {
        is_ipv6 = true;
        const char *close_br = memchr(host_port + 1, ']', (size_t)(auth_end - (host_port + 1)));
        if (!close_br || close_br == host_port + 1) {
            return -EINVAL;
        }
        size_t hlen = (size_t)(close_br - (host_port + 1));
        if (hlen >= sizeof(host)) return -EINVAL;
        memcpy(host, host_port + 1, hlen);
        host[hlen] = '\0';
        if (close_br + 1 < auth_end) {
            if (close_br[1] != ':') return -EINVAL;
            port_str = close_br + 2;
            port_len = (size_t)(auth_end - port_str);
        }
    } else {
        const char *colon = memchr(host_port, ':', (size_t)(auth_end - host_port));
        size_t hlen = colon ? (size_t)(colon - host_port) : (size_t)(auth_end - host_port);
        if (hlen == 0u || hlen >= sizeof(host)) return -EINVAL;
        memcpy(host, host_port, hlen);
        host[hlen] = '\0';
        if (colon) {
            port_str = colon + 1;
            port_len = (size_t)(auth_end - port_str);
        }
    }

    if (!validate_hostname(host, strlen(host), is_ipv6)) {
        return -EINVAL;
    }

    if (port_str) {
        if (port_len == 0u || port_len > 5u) return -EINVAL;
        uint32_t pval = 0u;
        for (size_t i = 0u; i < port_len; i++) {
            if (port_str[i] < '0' || port_str[i] > '9') return -EINVAL;
            pval = pval * 10u + (uint32_t)(port_str[i] - '0');
        }
        if (pval == 0u || pval > 65535u) return -EINVAL;
        port = (uint16_t)pval;
    } else if (scheme == LUME_STREAM_SCHEME_UDP || scheme == LUME_STREAM_SCHEME_MPEGTS) {
        /* UDP / MPEG-TS pull requires an explicit numeric port. */
        return -EINVAL;
    }

    bool is_loopback = false;
    bool is_metadata = false;
    (void)classify_host_ip(host, &is_loopback, &is_metadata);

    if ((flags & LUME_URL_FLAG_DENY_LOOPBACK) != 0u && is_loopback) {
        return -EACCES;
    }
    if ((flags & LUME_URL_FLAG_DENY_METADATA) != 0u && is_metadata) {
        return -EACCES;
    }

    if (out) {
        memset(out, 0, sizeof(*out));
        out->scheme = scheme;
        int w = snprintf(out->normalized, sizeof(out->normalized), "%s://%s",
                         lume_stream_scheme_name(scheme), rem);
        if (w < 0 || (size_t)w >= sizeof(out->normalized)) {
            return -EMSGSIZE;
        }
        snprintf(out->host, sizeof(out->host), "%s", host);
        out->port = port;
        out->is_ipv6 = is_ipv6;
        out->is_loopback = is_loopback;
        out->is_link_local_metadata = is_metadata;
    }
    return 0;
}

int lume_stream_derive_title(const char *validated_url, char *out, size_t out_cap) {
    if (!validated_url || !out || out_cap == 0u) return -EINVAL;
    const char *sep = strstr(validated_url, "://");
    if (!sep) {
        snprintf(out, out_cap, "%.48s", validated_url);
        return 0;
    }
    char scheme_up[16];
    size_t slen = (size_t)(sep - validated_url);
    if (slen >= sizeof(scheme_up)) slen = sizeof(scheme_up) - 1u;
    for (size_t i = 0u; i < slen; i++) {
        scheme_up[i] = (char)toupper((unsigned char)validated_url[i]);
    }
    scheme_up[slen] = '\0';

    const char *rem = sep + 3;
    const char *auth_end = rem;
    while (*auth_end && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') {
        auth_end++;
    }
    const char *host_port = rem;
    for (const char *p = rem; p < auth_end; p++) {
        if (*p == '@') host_port = p + 1;
    }
    char hp[128];
    size_t hplen = (size_t)(auth_end - host_port);
    if (hplen >= sizeof(hp)) hplen = sizeof(hp) - 1u;
    memcpy(hp, host_port, hplen);
    hp[hplen] = '\0';

    char last_seg[64] = {0};
    if (*auth_end == '/') {
        const char *p_start = auth_end + 1;
        const char *p_end = p_start;
        while (*p_end && *p_end != '?' && *p_end != '#') p_end++;
        while (p_end > p_start && p_end[-1] == '/') p_end--;
        const char *seg_start = p_end;
        while (seg_start > p_start && seg_start[-1] != '/') seg_start--;
        size_t seglen = (size_t)(p_end - seg_start);
        if (seglen >= sizeof(last_seg)) seglen = sizeof(last_seg) - 1u;
        memcpy(last_seg, seg_start, seglen);
        last_seg[seglen] = '\0';
    }

    char raw[256];
    if (last_seg[0] != '\0') {
        snprintf(raw, sizeof(raw), "%s/%s", hp, last_seg);
    } else {
        snprintf(raw, sizeof(raw), "%s - %s", scheme_up, hp);
    }
    size_t cap = out_cap - 1u;
    if (cap > 48u) cap = 48u;
    snprintf(out, out_cap, "%.*s", (int)cap, raw);
    return 0;
}
