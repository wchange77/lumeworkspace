/* SPDX-License-Identifier: GPL-3.0-only */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "airplay_video_url.h"
#include "lau1_frame.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static uint64_t video_url_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void close_handoff_fd(lume_airplay_video_url_t *st) {
    if (st->sock_fd >= 0) {
        close(st->sock_fd);
        st->sock_fd = -1;
    }
}

static double sanitize_pos(double pos) {
    if (!isfinite(pos) || pos < 0.0) {
        return 0.0;
    }
    if (pos > 86400.0 * 365.0) {
        return 86400.0 * 365.0;
    }
    return pos;
}

static double sanitize_rate(double rate) {
    if (!isfinite(rate) || rate < 0.0) {
        return 0.0;
    }
    if (rate > 16.0) {
        return 16.0;
    }
    return rate;
}

static void format_json_number(char *buf, size_t cap, double val) {
    double rounded = floor(val + 0.5);
    if (fabs(val - rounded) < 1e-6 && val >= -1e9 && val <= 1e9) {
        snprintf(buf, cap, "%.1f", rounded);
    } else {
        snprintf(buf, cap, "%.3f", val);
    }
}

const char *lume_airplay_video_action_name(lume_airplay_video_action_t action) {
    switch (action) {
        case LUME_AIRPLAY_VIDEO_ACTION_PLAY:  return "play";
        case LUME_AIRPLAY_VIDEO_ACTION_SCRUB: return "scrub";
        case LUME_AIRPLAY_VIDEO_ACTION_RATE:  return "rate";
        case LUME_AIRPLAY_VIDEO_ACTION_STOP:  return "stop";
        default:                              return NULL;
    }
}

static bool is_valid_port_range(const char *start, const char *end) {
    if (!start || !end || start >= end) return false;
    size_t len = (size_t)(end - start);
    if (len > 5u) return false;
    unsigned int port = 0u;
    for (const char *p = start; p < end; p++) {
        if (*p < '0' || *p > '9') return false;
        port = port * 10u + (unsigned int)(*p - '0');
    }
    return port >= 1u && port <= 65535u;
}

static bool is_blocked_ipv4_octets(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    (void)c;
    (void)d;
    /* Block unspecified (0.0.0.0/8), loopback (127.0.0.0/8), and link-local/metadata (169.254.0.0/16). */
    return a == 0u || a == 127u || (a == 169u && b == 254u);
}

static bool is_blocked_ipv6_bytes(const uint8_t b[16]) {
    /* :: (unspecified) and ::1 (loopback). */
    bool first15_zero = true;
    for (size_t i = 0u; i < 15u; i++) {
        if (b[i] != 0u) {
            first15_zero = false;
            break;
        }
    }
    if (first15_zero && (b[15] == 0u || b[15] == 1u)) {
        return true;
    }
    /* Link-local fe80::/10. */
    if (b[0] == 0xfeu && (b[1] & 0xc0u) == 0x80u) {
        return true;
    }
    /* Cloud IMDS IPv6 fd00:ec2::254. */
    static const uint8_t kEc2Imds[16] = {
        0xfd, 0x00, 0x0e, 0xc2, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x54
    };
    if (memcmp(b, kEc2Imds, 16u) == 0) {
        return true;
    }
    /* IPv4-mapped ::ffff:a.b.c.d */
    bool v4_mapped = true;
    for (size_t i = 0u; i < 10u; i++) {
        if (b[i] != 0u) {
            v4_mapped = false;
            break;
        }
    }
    if (v4_mapped && b[10] == 0xffu && b[11] == 0xffu) {
        return is_blocked_ipv4_octets(b[12], b[13], b[14], b[15]);
    }
    /* Deprecated IPv4-compatible ::a.b.c.d (first 12 bytes zero). */
    bool v4_compat = v4_mapped && b[10] == 0u && b[11] == 0u;
    if (v4_compat) {
        return is_blocked_ipv4_octets(b[12], b[13], b[14], b[15]);
    }
    /* NAT64 well-known prefix 64:ff9b::/96. */
    static const uint8_t kNat64[12] = {0x00, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0};
    if (memcmp(b, kNat64, 12u) == 0) {
        return is_blocked_ipv4_octets(b[12], b[13], b[14], b[15]);
    }
    return false;
}

static char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool ascii_ieq(const char *a, size_t alen, const char *lit) {
    size_t llen = strlen(lit);
    if (alen != llen) return false;
    for (size_t i = 0u; i < alen; i++) {
        if (ascii_lower(a[i]) != lit[i]) return false;
    }
    return true;
}

static bool ascii_ends_with_ci(const char *s, size_t len, const char *suffix) {
    size_t slen = strlen(suffix);
    if (len < slen) return false;
    const char *p = s + (len - slen);
    for (size_t i = 0u; i < slen; i++) {
        if (ascii_lower(p[i]) != suffix[i]) return false;
    }
    return true;
}

static bool is_numeric_label_token(const char *s, size_t len, bool *is_hex, bool *has_leading_zero) {
    if (len == 0u) return false;
    if (len >= 3u && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        for (size_t i = 2u; i < len; i++) {
            char c = s[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
                return false;
            }
        }
        if (is_hex) *is_hex = true;
        return true;
    }
    for (size_t i = 0u; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    if (len > 1u && s[0] == '0' && has_leading_zero) {
        *has_leading_zero = true;
    }
    return true;
}

static bool validate_hostname_or_ipv4(const char *host, size_t host_len) {
    if (!host || host_len == 0u || host_len > 255u) return false;
    /* Reject leading dot or invalid host characters. */
    if (host[0] == '.') return false;
    for (size_t i = 0u; i < host_len; i++) {
        unsigned char c = (unsigned char)host[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!ok) return false;
    }

    /* Strip at most one trailing dot (FQDN form), rejecting double dots. */
    size_t norm_len = host_len;
    if (norm_len > 0u && host[norm_len - 1u] == '.') {
        norm_len--;
    }
    if (norm_len == 0u) return false;
    if (host[norm_len - 1u] == '.') return false;

    /* Reject localhost and *.localhost. */
    if (ascii_ieq(host, norm_len, "localhost") ||
        ascii_ends_with_ci(host, norm_len, ".localhost")) {
        return false;
    }

    /* Inspect dot-separated labels for empty segments and IPv4/obfuscated numeric forms. */
    size_t label_count = 0u;
    bool all_numeric = true;
    bool any_hex = false;
    bool any_leading_zero = false;
    uint8_t octets[4] = {0, 0, 0, 0};

    size_t pos = 0u;
    while (pos < norm_len) {
        size_t start = pos;
        while (pos < norm_len && host[pos] != '.') pos++;
        size_t llen = pos - start;
        if (llen == 0u || llen > 63u) return false;
        if (host[start] == '-' || host[start + llen - 1u] == '-') return false;

        bool lbl_hex = false;
        bool lbl_lz = false;
        if (is_numeric_label_token(host + start, llen, &lbl_hex, &lbl_lz)) {
            if (lbl_hex) any_hex = true;
            if (lbl_lz) any_leading_zero = true;
            if (label_count < 4u && !lbl_hex && !lbl_lz && llen <= 3u) {
                unsigned int val = 0u;
                for (size_t k = 0u; k < llen; k++) {
                    val = val * 10u + (unsigned int)(host[start + k] - '0');
                }
                if (val <= 255u) {
                    octets[label_count] = (uint8_t)val;
                } else {
                    any_hex = true; /* Force rejection as invalid numeric IPv4 below. */
                }
            } else if (label_count < 4u) {
                any_hex = true;
            }
        } else {
            all_numeric = false;
        }

        label_count++;
        if (pos < norm_len && host[pos] == '.') pos++;
    }

    if (all_numeric) {
        /* Reject shortened (127.1, 2130706433), hex (0x7f000001), octal (0177.0.0.1), or >255 numeric IPs. */
        if (label_count != 4u || any_hex || any_leading_zero) {
            return false;
        }
        if (is_blocked_ipv4_octets(octets[0], octets[1], octets[2], octets[3])) {
            return false;
        }
    }
    return true;
}

bool lume_airplay_validate_video_url(const char *url) {
    if (!url || url[0] == '\0') {
        return false;
    }
    size_t len = 0;
    while (len <= LUME_AIRPLAY_MAX_VIDEO_URL_LEN && url[len] != '\0') {
        len++;
    }
    if (len == 0 || len > LUME_AIRPLAY_MAX_VIDEO_URL_LEN) {
        return false;
    }

    size_t scheme_len = 0;
    if (strncmp(url, "http://", 7) == 0) {
        scheme_len = 7;
    } else if (strncmp(url, "https://", 8) == 0) {
        scheme_len = 8;
    } else {
        return false;
    }

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)url[i];
        /* Reject control characters, whitespace (including space, tab, CR, LF), and DEL. */
        if (c <= 0x20u || c == 0x7fu) {
            return false;
        }
        /* Reject UTF-8 C1 control bytes (U+0080..U+009F -> 0xC2 0x80..0x9F). */
        if (c == 0xC2u && i + 1u < len) {
            unsigned char next = (unsigned char)url[i + 1u];
            if (next >= 0x80u && next <= 0x9Fu) {
                return false;
            }
        }
    }

    /* Require a non-empty authority/host immediately after "://". */
    const char *auth = url + scheme_len;
    if (*auth == '\0' || *auth == '/' || *auth == '?' || *auth == '#') {
        return false;
    }

    const char *auth_end = auth;
    while (*auth_end && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') {
        if (*auth_end == '\\' || *auth_end == '"' || *auth_end == '<' || *auth_end == '>') {
            return false;
        }
        auth_end++;
    }
    /* Strip optional userinfo@ prefix if present. */
    const char *host_start = auth;
    for (const char *p = auth; p < auth_end; p++) {
        if (*p == '@') {
            host_start = p + 1;
        }
    }
    if (host_start >= auth_end) {
        return false;
    }

    if (*host_start == '[') {
        /* IPv6 literal: require matching ']', valid inet_pton(AF_INET6), non-blocked addr, valid optional :port. */
        const char *close_b = memchr(host_start, ']', (size_t)(auth_end - host_start));
        if (!close_b || close_b <= host_start + 1) {
            return false;
        }
        size_t v6_len = (size_t)(close_b - (host_start + 1));
        if (v6_len >= 64u) {
            return false;
        }
        char v6_buf[64];
        for (size_t i = 0u; i < v6_len; i++) {
            char c = host_start[1u + i];
            /* Disallow zone IDs ('%') and unexpected chars. */
            if (c == '%' || c == '[' || c == ']') return false;
            v6_buf[i] = c;
        }
        v6_buf[v6_len] = '\0';

        struct in6_addr addr6;
        if (inet_pton(AF_INET6, v6_buf, &addr6) != 1) {
            return false;
        }
        if (is_blocked_ipv6_bytes(addr6.s6_addr)) {
            return false;
        }

        const char *after = close_b + 1;
        if (after < auth_end) {
            if (*after != ':' || !is_valid_port_range(after + 1, auth_end)) {
                return false;
            }
        }
        return true;
    }

    /* Hostname / IPv4: non-empty host before optional :port (strictly 1..65535). */
    const char *colon = memchr(host_start, ':', (size_t)(auth_end - host_start));
    const char *host_end = colon ? colon : auth_end;
    if (host_end <= host_start) {
        return false;
    }
    if (colon) {
        if (!is_valid_port_range(colon + 1, auth_end)) {
            return false;
        }
    }
    return validate_hostname_or_ipv4(host_start, (size_t)(host_end - host_start));
}

bool lume_airplay_format_video_url_event(
    char *out,
    size_t out_cap,
    lume_airplay_video_action_t action,
    const char *url,
    double pos,
    double rate,
    uint64_t epoch
) {
    const char *act_str = lume_airplay_video_action_name(action);
    if (!out || out_cap == 0 || !act_str) {
        return false;
    }
    const char *safe_url = url ? url : "";
    if (action == LUME_AIRPLAY_VIDEO_ACTION_PLAY) {
        if (!lume_airplay_validate_video_url(safe_url)) {
            return false;
        }
    } else if (safe_url[0] != '\0' && !lume_airplay_validate_video_url(safe_url)) {
        return false;
    }

    char esc_url[LUME_AIRPLAY_MAX_VIDEO_URL_LEN * 2u + 8u];
    lume_airplay_json_escape(esc_url, sizeof(esc_url), safe_url, strlen(safe_url));

    char pos_str[32];
    char rate_str[32];
    format_json_number(pos_str, sizeof(pos_str), sanitize_pos(pos));
    format_json_number(rate_str, sizeof(rate_str), sanitize_rate(rate));

    int n = snprintf(
        out, out_cap,
        "{\"event\":\"video_url\",\"action\":\"%s\",\"url\":\"%s\",\"pos\":%s,\"rate\":%s,\"epoch\":%llu}",
        act_str, esc_url, pos_str, rate_str, (unsigned long long)epoch
    );
    return n > 0 && (size_t)n < out_cap;
}

bool lume_airplay_format_stream_handoff(
    char *out,
    size_t out_cap,
    lume_airplay_video_action_t action,
    const char *url,
    double pos,
    double rate,
    uint32_t tile_id,
    uint64_t epoch
) {
    const char *act_str = lume_airplay_video_action_name(action);
    if (!out || out_cap == 0 || !act_str || tile_id == 0u) {
        return false;
    }
    const char *safe_url = url ? url : "";
    if (action == LUME_AIRPLAY_VIDEO_ACTION_PLAY) {
        if (!lume_airplay_validate_video_url(safe_url)) {
            return false;
        }
    } else if (safe_url[0] != '\0' && !lume_airplay_validate_video_url(safe_url)) {
        return false;
    }

    char esc_url[LUME_AIRPLAY_MAX_VIDEO_URL_LEN * 2u + 8u];
    lume_airplay_json_escape(esc_url, sizeof(esc_url), safe_url, strlen(safe_url));

    char pos_str[32];
    char rate_str[32];
    format_json_number(pos_str, sizeof(pos_str), sanitize_pos(pos));
    format_json_number(rate_str, sizeof(rate_str), sanitize_rate(rate));

    int n = snprintf(
        out, out_cap,
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"%s\","
        "\"url\":\"%s\",\"pos\":%s,\"rate\":%s,\"tile_id\":%u,\"epoch\":%llu}\n",
        act_str, esc_url, pos_str, rate_str, (unsigned int)tile_id, (unsigned long long)epoch
    );
    return n > 0 && (size_t)n < out_cap;
}

bool lume_airplay_video_url_parse_sock_cmd(const char *line, char *out_path, size_t out_cap) {
    if (!line || !out_path || out_cap == 0) {
        return false;
    }
    static const char kPrefix[] = "STREAM_HANDOFF_SOCK";
    const size_t kLen = sizeof(kPrefix) - 1u;
    if (strncmp(line, kPrefix, kLen) != 0) {
        return false;
    }
    const char *p = line + kLen;
    if (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        return false;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    size_t len = strlen(p);
    while (len > 0 && (p[len - 1u] == '\r' || p[len - 1u] == '\n' ||
                       p[len - 1u] == ' ' || p[len - 1u] == '\t')) {
        len--;
    }
    if (len == 0 || (len == 1u && p[0] == '-')) {
        out_path[0] = '\0';
        return true;
    }
    if (len >= out_cap) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c < 0x20u || c == 0x7fu) {
            return false;
        }
    }
    memcpy(out_path, p, len);
    out_path[len] = '\0';
    return true;
}

void lume_airplay_video_url_init(
    lume_airplay_video_url_t *st,
    uint32_t tile_id,
    lume_airplay_json_emit_fn emit_stdout,
    void *emit_ctx
) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->sock_fd = -1;
    st->tile_id = tile_id ? tile_id : 9001u;
    st->emit_stdout = emit_stdout;
    st->emit_ctx = emit_ctx;
    st->rate = 0.0f;
}

void lume_airplay_video_url_destroy(lume_airplay_video_url_t *st) {
    if (!st) return;
    close_handoff_fd(st);
    lume_airplay_video_url_reset(st);
}

bool lume_airplay_video_url_set_socket(lume_airplay_video_url_t *st, const char *path) {
    if (!st) return false;
    if (!path || path[0] == '\0') {
        close_handoff_fd(st);
        st->socket_path[0] = '\0';
        return true;
    }
    struct sockaddr_un un;
    size_t len = strlen(path);
    if (len >= sizeof(un.sun_path) || len >= sizeof(st->socket_path)) {
        return false;
    }
    if (strcmp(st->socket_path, path) != 0) {
        close_handoff_fd(st);
        memcpy(st->socket_path, path, len + 1u);
    }
    return true;
}

void lume_airplay_video_url_reset(lume_airplay_video_url_t *st) {
    if (!st) return;
    st->active = false;
    st->current_url[0] = '\0';
    st->position = 0.0;
    st->duration = 0.0;
    st->rate = 0.0f;
    st->epoch = 0;

    st->has_pending = false;
    st->pending_url[0] = '\0';
    st->pending_pos = 0.0;
    st->pending_rate = 0.0f;
    st->pending_epoch = 0;
}

static bool probe_fd_alive(int fd) {
    uint8_t sink[64];
    for (;;) {
        ssize_t n = recv(fd, sink, sizeof(sink), MSG_DONTWAIT);
        if (n > 0) continue;
        if (n == 0) return false;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
        return false;
    }
}

static bool connect_handoff_nonblocking(lume_airplay_video_url_t *st, uint64_t deadline_ms) {
    if (st->socket_path[0] == '\0') {
        return false;
    }
    if (st->sock_fd >= 0) {
        if (probe_fd_alive(st->sock_fd)) {
            return true;
        }
        close_handoff_fd(st);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
        close(fd);
        return false;
    }
    int fdfl = fcntl(fd, F_GETFD, 0);
    if (fdfl >= 0) {
        (void)fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
    }
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (strlen(st->socket_path) >= sizeof(un.sun_path)) {
        close(fd);
        return false;
    }
    strncpy(un.sun_path, st->socket_path, sizeof(un.sun_path) - 1u);

    if (connect(fd, (struct sockaddr *)&un, (socklen_t)sizeof(un)) != 0) {
        if (errno != EINPROGRESS) {
            close(fd);
            return false;
        }
        uint64_t now = video_url_mono_ms();
        int rem = now < deadline_ms ? (int)(deadline_ms - now) : 0;
        if (rem <= 0) {
            close(fd);
            return false;
        }
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int pr;
        do {
            pr = poll(&pfd, 1, rem);
        } while (pr < 0 && errno == EINTR);
        if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            close(fd);
            return false;
        }
        int so_err = 0;
        socklen_t so_len = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
            close(fd);
            return false;
        }
    }

    st->sock_fd = fd;
    return true;
}

bool lume_airplay_video_url_send_raw(lume_airplay_video_url_t *st, const char *payload, size_t len) {
    if (!st || !payload || len == 0 || st->socket_path[0] == '\0') {
        return false;
    }
    uint64_t deadline = video_url_mono_ms() + (uint64_t)LUME_AIRPLAY_VIDEO_URL_SEND_TIMEOUT_MS;
    if (!connect_handoff_nonblocking(st, deadline)) {
        st->handoff_dropped_count++;
        return false;
    }

    size_t off = 0;
    while (off < len) {
        ssize_t n = send(st->sock_fd, payload + off, len - off, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t now = video_url_mono_ms();
            int rem = now < deadline ? (int)(deadline - now) : 0;
            if (rem <= 0) {
                /* Peer stalled: close so partial line never corrupts future messages. */
                close_handoff_fd(st);
                st->handoff_dropped_count++;
                return false;
            }
            struct pollfd pfd;
            pfd.fd = st->sock_fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr;
            do {
                pr = poll(&pfd, 1, rem);
            } while (pr < 0 && errno == EINTR);
            if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                close_handoff_fd(st);
                st->handoff_dropped_count++;
                return false;
            }
            continue;
        }
        close_handoff_fd(st);
        st->handoff_dropped_count++;
        return false;
    }

    st->handoff_sent_count++;
    return true;
}

static bool emit_and_forward(
    lume_airplay_video_url_t *st,
    lume_airplay_video_action_t action,
    const char *url,
    double pos,
    double rate,
    uint64_t epoch
) {
    char stdout_buf[LUME_AIRPLAY_MAX_VIDEO_URL_LEN * 2u + 256u];
    char handoff_buf[LUME_AIRPLAY_MAX_VIDEO_URL_LEN * 2u + 320u];

    if (!lume_airplay_format_video_url_event(stdout_buf, sizeof(stdout_buf),
                                             action, url, pos, rate, epoch)) {
        return false;
    }
    if (!lume_airplay_format_stream_handoff(handoff_buf, sizeof(handoff_buf),
                                            action, url, pos, rate, st->tile_id, epoch)) {
        return false;
    }

    if (st->emit_stdout) {
        st->emit_stdout(st->emit_ctx, stdout_buf);
    }
    if (st->socket_path[0] != '\0') {
        (void)lume_airplay_video_url_send_raw(st, handoff_buf, strlen(handoff_buf));
    }
    return true;
}

bool lume_airplay_video_url_on_play(
    lume_airplay_video_url_t *st,
    const char *url,
    float pos,
    uint64_t epoch,
    bool media_admitted
) {
    if (!st || !lume_airplay_validate_video_url(url)) {
        return false;
    }
    double clean_pos = sanitize_pos((double)pos);

    if (!media_admitted) {
        /* Fail-closed consent gate: cache validated request for this epoch, zero forwarding. */
        size_t len = strlen(url);
        memcpy(st->pending_url, url, len + 1u);
        st->pending_pos = clean_pos;
        st->pending_rate = 1.0f;
        st->pending_epoch = epoch;
        st->has_pending = true;
        return false;
    }

    st->has_pending = false;
    size_t len = strlen(url);
    memcpy(st->current_url, url, len + 1u);
    st->active = true;
    st->position = clean_pos;
    st->duration = 3600.0;
    st->rate = 1.0f;
    st->epoch = epoch;

    return emit_and_forward(st, LUME_AIRPLAY_VIDEO_ACTION_PLAY,
                            st->current_url, st->position, (double)st->rate, epoch);
}

bool lume_airplay_video_url_on_scrub(
    lume_airplay_video_url_t *st,
    float pos,
    uint64_t epoch,
    bool media_admitted
) {
    if (!st) return false;
    double clean_pos = sanitize_pos((double)pos);

    if (!media_admitted) {
        if (st->has_pending && st->pending_epoch == epoch) {
            st->pending_pos = clean_pos;
        }
        return false;
    }
    if (!st->active) {
        return false;
    }
    st->position = clean_pos;
    st->epoch = epoch;
    return emit_and_forward(st, LUME_AIRPLAY_VIDEO_ACTION_SCRUB,
                            st->current_url, st->position, (double)st->rate, epoch);
}

bool lume_airplay_video_url_on_rate(
    lume_airplay_video_url_t *st,
    float rate,
    uint64_t epoch,
    bool media_admitted
) {
    if (!st) return false;
    float clean_rate = (float)sanitize_rate((double)rate);

    if (!media_admitted) {
        if (st->has_pending && st->pending_epoch == epoch) {
            st->pending_rate = clean_rate;
        }
        return false;
    }
    if (!st->active) {
        return false;
    }
    st->rate = clean_rate;
    st->epoch = epoch;
    return emit_and_forward(st, LUME_AIRPLAY_VIDEO_ACTION_RATE,
                            st->current_url, st->position, (double)st->rate, epoch);
}

bool lume_airplay_video_url_on_stop(
    lume_airplay_video_url_t *st,
    uint64_t epoch,
    bool media_admitted
) {
    if (!st) return false;
    if (!media_admitted) {
        lume_airplay_video_url_reset(st);
        return false;
    }
    bool was_active = st->active;
    char prev_url[LUME_AIRPLAY_MAX_VIDEO_URL_LEN + 1u];
    memcpy(prev_url, st->current_url, sizeof(prev_url));
    double prev_pos = st->position;
    lume_airplay_video_url_reset(st);

    if (!was_active) {
        return false;
    }
    return emit_and_forward(st, LUME_AIRPLAY_VIDEO_ACTION_STOP,
                            prev_url, prev_pos, 0.0, epoch);
}

bool lume_airplay_video_url_on_admitted(lume_airplay_video_url_t *st, uint64_t epoch) {
    if (!st || !st->has_pending || st->pending_epoch != epoch) {
        return false;
    }
    char url[LUME_AIRPLAY_MAX_VIDEO_URL_LEN + 1u];
    memcpy(url, st->pending_url, sizeof(url));
    double pos = st->pending_pos;
    float rate = st->pending_rate;
    st->has_pending = false;
    st->pending_url[0] = '\0';

    if (!lume_airplay_validate_video_url(url)) {
        return false;
    }
    memcpy(st->current_url, url, sizeof(url));
    st->active = true;
    st->position = pos;
    st->duration = 3600.0;
    st->rate = rate > 0.0f ? rate : 1.0f;
    st->epoch = epoch;

    return emit_and_forward(st, LUME_AIRPLAY_VIDEO_ACTION_PLAY,
                            st->current_url, st->position, (double)st->rate, epoch);
}

void lume_airplay_video_url_get_playback_info(
    const lume_airplay_video_url_t *st,
    double *duration_out,
    double *position_out,
    float *rate_out,
    bool *ready_out
) {
    if (!st || !st->active) {
        if (duration_out) *duration_out = 0.0;
        if (position_out) *position_out = -1.0;
        if (rate_out) *rate_out = 0.0f;
        if (ready_out) *ready_out = false;
        return;
    }
    if (duration_out) *duration_out = st->duration > 0.0 ? st->duration : 3600.0;
    if (position_out) *position_out = st->position;
    if (rate_out) *rate_out = st->rate;
    if (ready_out) *ready_out = true;
}
