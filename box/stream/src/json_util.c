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

#include "stream_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

bool lume_stream_is_valid_utf8_seq(const unsigned char *s, size_t avail, size_t *seq_len) {
    if (!s || avail == 0u) {
        return false;
    }
    unsigned char b0 = s[0];
    if (b0 < 0x80u) {
        if (seq_len) *seq_len = 1u;
        return true;
    }
    if ((b0 & 0xE0u) == 0xC0u) {
        if (avail < 2u) return false;
        unsigned char b1 = s[1];
        if ((b1 & 0xC0u) != 0x80u) return false;
        uint32_t cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(b1 & 0x3Fu);
        if (cp < 0x80u) return false;
        if (seq_len) *seq_len = 2u;
        return true;
    }
    if ((b0 & 0xF0u) == 0xE0u) {
        if (avail < 3u) return false;
        unsigned char b1 = s[1];
        unsigned char b2 = s[2];
        if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
        uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) |
                      ((uint32_t)(b1 & 0x3Fu) << 6) |
                      (uint32_t)(b2 & 0x3Fu);
        if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
        if (seq_len) *seq_len = 3u;
        return true;
    }
    if ((b0 & 0xF8u) == 0xF0u) {
        if (avail < 4u) return false;
        unsigned char b1 = s[1];
        unsigned char b2 = s[2];
        unsigned char b3 = s[3];
        if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
        uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) |
                      ((uint32_t)(b1 & 0x3Fu) << 12) |
                      ((uint32_t)(b2 & 0x3Fu) << 6) |
                      (uint32_t)(b3 & 0x3Fu);
        if (cp < 0x10000u || cp > 0x10FFFFu) return false;
        if (seq_len) *seq_len = 4u;
        return true;
    }
    return false;
}

bool lume_stream_is_valid_utf8(const char *s, size_t len) {
    if (!s && len > 0u) return false;
    size_t i = 0u;
    while (i < len) {
        size_t sl = 0u;
        if (!lume_stream_is_valid_utf8_seq((const unsigned char *)s + i, len - i, &sl)) {
            return false;
        }
        i += sl;
    }
    return true;
}

size_t lume_stream_json_escape(char *dst, size_t dst_cap, const char *src, size_t src_len) {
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
            int w = snprintf(ubuf, sizeof(ubuf), "\\u%04x", (unsigned int)c);
            if (w != 6) break;
            memcpy(dst + out, ubuf, 6u);
            out += 6u;
            i++;
        } else if (c >= 0x80u) {
            size_t sl = 0u;
            if (!lume_stream_is_valid_utf8_seq((const unsigned char *)src + i, src_len - i, &sl)) {
                i++;
                continue;
            }
            if (out + sl >= dst_cap) break;
            memcpy(dst + out, src + i, sl);
            out += sl;
            i += sl;
        } else {
            dst[out++] = (char)c;
            i++;
        }
    }
    dst[out] = '\0';
    return out;
}

size_t lume_stream_xml_escape(char *dst, size_t dst_cap, const char *src, size_t src_len) {
    if (!dst || dst_cap == 0u) return 0u;
    if (!src || src_len == 0u) {
        dst[0] = '\0';
        return 0u;
    }
    size_t out = 0u;
    for (size_t i = 0u; i < src_len && out + 1u < dst_cap; i++) {
        unsigned char c = (unsigned char)src[i];
        const char *rep = NULL;
        size_t rlen = 0u;
        switch (c) {
            case '&':  rep = "&amp;";  rlen = 5u; break;
            case '<':  rep = "&lt;";   rlen = 4u; break;
            case '>':  rep = "&gt;";   rlen = 4u; break;
            case '"':  rep = "&quot;"; rlen = 6u; break;
            case '\'': rep = "&apos;"; rlen = 6u; break;
            default: break;
        }
        if (rep) {
            if (out + rlen >= dst_cap) break;
            memcpy(dst + out, rep, rlen);
            out += rlen;
        } else if (c >= 0x20u && c != 0x7Fu) {
            dst[out++] = (char)c;
        }
    }
    dst[out] = '\0';
    return out;
}

/* ---- Strict JSON cursor parser ---- */

void lume_json_skip_ws(LumeJsonCursor *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n')) {
        c->p++;
    }
}

bool lume_json_consume_char(LumeJsonCursor *c, char expected) {
    lume_json_skip_ws(c);
    if (c->p < c->end && *c->p == expected) {
        c->p++;
        return true;
    }
    return false;
}

static int hex_nibble(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int append_utf8(uint32_t cp, char *out, size_t cap, size_t *pos) {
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
        if (cp >= 0xD800u && cp <= 0xDFFFu) return -EINVAL;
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
        return -EINVAL;
    }
    if (out) {
        if (*pos + n >= cap) return -ENOBUFS;
        memcpy(out + *pos, tmp, n);
    }
    *pos += n;
    return 0;
}

static int parse_u16_hex(const char *p, uint32_t *out) {
    uint32_t v = 0u;
    for (int i = 0; i < 4; i++) {
        int h = hex_nibble(p[i]);
        if (h < 0) return -EINVAL;
        v = (v << 4) | (uint32_t)h;
    }
    *out = v;
    return 0;
}

int lume_json_parse_string(LumeJsonCursor *c, char *out, size_t out_cap, size_t *out_len) {
    lume_json_skip_ws(c);
    if (c->p >= c->end || *c->p != '"') {
        return -EINVAL;
    }
    c->p++;
    size_t w = 0u;
    while (c->p < c->end) {
        unsigned char ch = (unsigned char)*c->p++;
        if (ch == '"') {
            if (out) {
                if (w >= out_cap) return -ENOBUFS;
                out[w] = '\0';
            }
            if (out_len) *out_len = w;
            return 0;
        }
        if (ch < 0x20u) {
            return -EINVAL;
        }
        if (ch == '\\') {
            if (c->p >= c->end) return -EINVAL;
            char esc = *c->p++;
            uint32_t cp = 0u;
            switch (esc) {
                case '"':  cp = '"';  break;
                case '\\': cp = '\\'; break;
                case '/':  cp = '/';  break;
                case 'b':  cp = '\b'; break;
                case 'f':  cp = '\f'; break;
                case 'n':  cp = '\n'; break;
                case 'r':  cp = '\r'; break;
                case 't':  cp = '\t'; break;
                case 'u': {
                    if ((size_t)(c->end - c->p) < 4u) return -EINVAL;
                    if (parse_u16_hex(c->p, &cp) != 0) return -EINVAL;
                    c->p += 4;
                    if (cp == 0u) return -EINVAL; /* Reject embedded NUL (\u0000) */
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if ((size_t)(c->end - c->p) < 6u || c->p[0] != '\\' || c->p[1] != 'u') {
                            return -EINVAL;
                        }
                        uint32_t lo = 0u;
                        if (parse_u16_hex(c->p + 2, &lo) != 0) return -EINVAL;
                        if (lo < 0xDC00u || lo > 0xDFFFu) return -EINVAL;
                        c->p += 6;
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        return -EINVAL;
                    }
                    break;
                }
                default:
                    return -EINVAL;
            }
            int rc = append_utf8(cp, out, out_cap, &w);
            if (rc != 0) return rc;
        } else if (ch >= 0x80u) {
            const unsigned char *start = (const unsigned char *)(c->p - 1);
            size_t avail = (size_t)(c->end - (const char *)start);
            size_t sl = 0u;
            if (!lume_stream_is_valid_utf8_seq(start, avail, &sl)) {
                return -EINVAL;
            }
            if (out) {
                if (w + sl >= out_cap) return -ENOBUFS;
                memcpy(out + w, start, sl);
            }
            w += sl;
            c->p += (sl - 1u);
        } else {
            if (out) {
                if (w + 1u >= out_cap) return -ENOBUFS;
                out[w] = (char)ch;
            }
            w++;
        }
    }
    return -EINVAL;
}

int lume_json_parse_uint64(LumeJsonCursor *c, uint64_t *out) {
    lume_json_skip_ws(c);
    if (c->p >= c->end || *c->p < '0' || *c->p > '9') {
        return -EINVAL;
    }
    if (*c->p == '0' && (c->p + 1 < c->end) && (c->p[1] >= '0' && c->p[1] <= '9')) {
        return -EINVAL; /* leading zero disallowed in JSON */
    }
    uint64_t v = 0u;
    while (c->p < c->end && *c->p >= '0' && *c->p <= '9') {
        uint64_t d = (uint64_t)(*c->p - '0');
        if (v > (UINT64_MAX - d) / 10u) {
            return -ERANGE;
        }
        v = v * 10u + d;
        c->p++;
    }
    if (c->p < c->end && (*c->p == '.' || *c->p == 'e' || *c->p == 'E')) {
        return -EINVAL;
    }
    if (out) *out = v;
    return 0;
}

int lume_json_parse_double(LumeJsonCursor *c, double *out) {
    lume_json_skip_ws(c);
    if (c->p >= c->end) return -EINVAL;
    const char *start = c->p;
    if (*c->p == '-') c->p++;
    if (c->p >= c->end || *c->p < '0' || *c->p > '9') return -EINVAL;
    if (*c->p == '0') {
        c->p++;
        if (c->p < c->end && *c->p >= '0' && *c->p <= '9') return -EINVAL;
    } else {
        while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
    }
    if (c->p < c->end && *c->p == '.') {
        c->p++;
        if (c->p >= c->end || *c->p < '0' || *c->p > '9') return -EINVAL;
        while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
    }
    if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
        c->p++;
        if (c->p < c->end && (*c->p == '+' || *c->p == '-')) c->p++;
        if (c->p >= c->end || *c->p < '0' || *c->p > '9') return -EINVAL;
        while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
    }
    size_t n = (size_t)(c->p - start);
    if (n == 0u || n >= 64u) return -EINVAL;
    char tmp[64];
    memcpy(tmp, start, n);
    tmp[n] = '\0';
    char *endp = NULL;
    errno = 0;
    double val = strtod(tmp, &endp);
    if (errno != 0 || endp != tmp + n || !isfinite(val)) {
        return -EINVAL;
    }
    if (out) *out = val;
    return 0;
}

int lume_json_parse_bool(LumeJsonCursor *c, bool *out) {
    lume_json_skip_ws(c);
    if ((size_t)(c->end - c->p) >= 4u && memcmp(c->p, "true", 4u) == 0) {
        c->p += 4;
        if (out) *out = true;
        return 0;
    }
    if ((size_t)(c->end - c->p) >= 5u && memcmp(c->p, "false", 5u) == 0) {
        c->p += 5;
        if (out) *out = false;
        return 0;
    }
    return -EINVAL;
}

int lume_json_skip_value(LumeJsonCursor *c, int depth) {
    if (depth > 16) return -EINVAL;
    lume_json_skip_ws(c);
    if (c->p >= c->end) return -EINVAL;
    char ch = *c->p;
    if (ch == '"') {
        return lume_json_parse_string(c, NULL, 0u, NULL);
    }
    if (ch == '{') {
        c->p++;
        lume_json_skip_ws(c);
        if (lume_json_consume_char(c, '}')) return 0;
        for (;;) {
            if (lume_json_parse_string(c, NULL, 0u, NULL) != 0) return -EINVAL;
            if (!lume_json_consume_char(c, ':')) return -EINVAL;
            int rc = lume_json_skip_value(c, depth + 1);
            if (rc != 0) return rc;
            lume_json_skip_ws(c);
            if (lume_json_consume_char(c, '}')) return 0;
            if (!lume_json_consume_char(c, ',')) return -EINVAL;
        }
    }
    if (ch == '[') {
        c->p++;
        lume_json_skip_ws(c);
        if (lume_json_consume_char(c, ']')) return 0;
        for (;;) {
            int rc = lume_json_skip_value(c, depth + 1);
            if (rc != 0) return rc;
            lume_json_skip_ws(c);
            if (lume_json_consume_char(c, ']')) return 0;
            if (!lume_json_consume_char(c, ',')) return -EINVAL;
        }
    }
    if (ch == 't' || ch == 'f') {
        bool b = false;
        return lume_json_parse_bool(c, &b);
    }
    if (ch == 'n') {
        if ((size_t)(c->end - c->p) >= 4u && memcmp(c->p, "null", 4u) == 0) {
            c->p += 4;
            return 0;
        }
        return -EINVAL;
    }
    if (ch == '-' || (ch >= '0' && ch <= '9')) {
        double d = 0.0;
        return lume_json_parse_double(c, &d);
    }
    return -EINVAL;
}

/* ---- Clock & socket helpers ---- */

uint64_t lume_stream_mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

uint64_t lume_stream_mono_ms(void) {
    return lume_stream_mono_us() / 1000u;
}

void lume_stream_sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

void lume_stream_set_cloexec(int fd) {
    if (fd >= 0) {
        int fl = fcntl(fd, F_GETFD);
        if (fl >= 0) {
            (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
        }
    }
}

int lume_stream_write_all(int fd, const void *buf, size_t len) {
    if (fd < 0 || (!buf && len > 0u)) return -EINVAL;
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0u;
    while (sent < len) {
        ssize_t n;
        do {
            n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
            if (n < 0 && errno == ENOTSOCK) {
                n = write(fd, p + sent, len - sent);
            }
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            return -errno;
        }
        if (n == 0) {
            return -EPIPE;
        }
        sent += (size_t)n;
    }
    return 0;
}

int lume_stream_read_exact(int fd, void *buf, size_t len, int timeout_ms) {
    if (fd < 0 || (!buf && len > 0u)) return -EINVAL;
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0u;
    uint64_t deadline = timeout_ms > 0 ? lume_stream_mono_ms() + (uint64_t)timeout_ms : 0u;
    while (got < len) {
        if (timeout_ms >= 0) {
            int rem = timeout_ms;
            if (timeout_ms > 0) {
                uint64_t now = lume_stream_mono_ms();
                rem = (now < deadline) ? (int)(deadline - now) : 0;
            }
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int pr;
            do {
                pr = poll(&pfd, 1, rem);
            } while (pr < 0 && errno == EINTR);
            if (pr < 0) return -errno;
            if (pr == 0) return -ETIMEDOUT;
        }
        ssize_t n;
        do {
            n = read(fd, p + got, len - got);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -errno;
        }
        if (n == 0) {
            return -ECONNRESET;
        }
        got += (size_t)n;
    }
    return 0;
}

int lume_stream_tcp_connect(const char *host, uint16_t port, uint32_t timeout_ms) {
    if (!host || host[0] == '\0' || port == 0u) return -EINVAL;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, port_str, &hints, &res);
    if (gai != 0 || !res) {
        return -EHOSTUNREACH;
    }

    int last_err = -ECONNREFUSED;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            last_err = -errno;
            continue;
        }
        lume_stream_set_cloexec(fd);
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
        int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        int fl = fcntl(fd, F_GETFL);
        if (fl >= 0) {
            (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        }
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int wait_ms = timeout_ms > 0u ? (int)timeout_ms : 2000;
            int pr;
            do {
                pr = poll(&pfd, 1, wait_ms);
            } while (pr < 0 && errno == EINTR);
            if (pr <= 0) {
                last_err = (pr == 0) ? -ETIMEDOUT : -errno;
                close(fd);
                continue;
            }
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
                last_err = so_err ? -so_err : -ECONNREFUSED;
                close(fd);
                continue;
            }
        } else if (rc < 0) {
            last_err = -errno;
            close(fd);
            continue;
        }
        if (fl >= 0) {
            (void)fcntl(fd, F_SETFL, fl); /* restore blocking mode */
        }
        freeaddrinfo(res);
        return fd;
    }

    freeaddrinfo(res);
    return last_err;
}

int lume_stream_check_peer_uid(int client_fd) {
    if (client_fd < 0) return -EINVAL;
#if defined(__linux__)
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len != sizeof(cred)) {
        return -EACCES;
    }
    return (cred.uid == geteuid()) ? 0 : -EACCES;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    uid_t euid = (uid_t)-1;
    gid_t egid = (gid_t)-1;
    if (getpeereid(client_fd, &euid, &egid) != 0) {
        return -EACCES;
    }
    return (euid == geteuid()) ? 0 : -EACCES;
#else
    return -ENOTSUP;
#endif
}
