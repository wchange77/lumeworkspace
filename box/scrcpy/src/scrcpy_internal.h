/* SPDX-License-Identifier: GPL-3.0-only */
/* Internal helpers shared across box/scrcpy translation units. */

#ifndef LUME_SCRCPY_INTERNAL_H
#define LUME_SCRCPY_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#ifdef MSG_NOSIGNAL
#define LUME_SCRCPY_SEND_FLAGS MSG_NOSIGNAL
#else
#define LUME_SCRCPY_SEND_FLAGS 0
#endif

static inline void lume_scrcpy_put_be16(uint8_t *dst, uint16_t v) {
    dst[0] = (uint8_t)((v >> 8) & 0xffu);
    dst[1] = (uint8_t)(v & 0xffu);
}

static inline void lume_scrcpy_put_be32(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)((v >> 24) & 0xffu);
    dst[1] = (uint8_t)((v >> 16) & 0xffu);
    dst[2] = (uint8_t)((v >> 8) & 0xffu);
    dst[3] = (uint8_t)(v & 0xffu);
}

static inline void lume_scrcpy_put_be64(uint8_t *dst, uint64_t v) {
    lume_scrcpy_put_be32(dst, (uint32_t)(v >> 32));
    lume_scrcpy_put_be32(dst + 4, (uint32_t)(v & 0xffffffffu));
}

static inline uint16_t lume_scrcpy_get_be16(const uint8_t *src) {
    return (uint16_t)(((uint16_t)src[0] << 8) | (uint16_t)src[1]);
}

static inline uint32_t lume_scrcpy_get_be32(const uint8_t *src) {
    return ((uint32_t)lume_scrcpy_get_be16(src) << 16) |
           (uint32_t)lume_scrcpy_get_be16(src + 2);
}

static inline uint64_t lume_scrcpy_get_be64(const uint8_t *src) {
    return ((uint64_t)lume_scrcpy_get_be32(src) << 32) |
           (uint64_t)lume_scrcpy_get_be32(src + 4);
}

/* Validates one UTF-8 sequence starting at s[0..remain-1], rejecting overlong
 * encodings, UTF-16 surrogates, out-of-range codepoints, and bad continuations. */
static inline bool lume_scrcpy_is_valid_utf8_seq(const unsigned char *s,
                                                 size_t remain,
                                                 size_t *seq_len) {
    if (!s || remain == 0u || !seq_len) {
        return false;
    }
    unsigned char c0 = s[0];
    if (c0 < 0x80u) {
        *seq_len = 1u;
        return true;
    }
    if ((c0 & 0xE0u) == 0xC0u) {
        if (remain < 2u) return false;
        unsigned char c1 = s[1];
        if ((c1 & 0xC0u) != 0x80u) return false;
        uint32_t cp = ((uint32_t)(c0 & 0x1Fu) << 6) | (uint32_t)(c1 & 0x3Fu);
        if (cp < 0x80u) return false;
        *seq_len = 2u;
        return true;
    }
    if ((c0 & 0xF0u) == 0xE0u) {
        if (remain < 3u) return false;
        unsigned char c1 = s[1];
        unsigned char c2 = s[2];
        if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u) return false;
        uint32_t cp = ((uint32_t)(c0 & 0x0Fu) << 12) |
                      ((uint32_t)(c1 & 0x3Fu) << 6) |
                      (uint32_t)(c2 & 0x3Fu);
        if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
        *seq_len = 3u;
        return true;
    }
    if ((c0 & 0xF8u) == 0xF0u) {
        if (remain < 4u) return false;
        unsigned char c1 = s[1];
        unsigned char c2 = s[2];
        unsigned char c3 = s[3];
        if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u || (c3 & 0xC0u) != 0x80u) return false;
        uint32_t cp = ((uint32_t)(c0 & 0x07u) << 18) |
                      ((uint32_t)(c1 & 0x3Fu) << 12) |
                      ((uint32_t)(c2 & 0x3Fu) << 6) |
                      (uint32_t)(c3 & 0x3Fu);
        if (cp < 0x10000u || cp > 0x10FFFFu) return false;
        *seq_len = 4u;
        return true;
    }
    return false;
}

static inline bool lume_scrcpy_is_valid_utf8(const char *src, size_t len) {
    if (!src && len > 0u) {
        return false;
    }
    const unsigned char *s = (const unsigned char *)src;
    size_t i = 0u;
    while (i < len) {
        size_t seq = 0u;
        if (!lume_scrcpy_is_valid_utf8_seq(s + i, len - i, &seq)) {
            return false;
        }
        i += seq;
    }
    return true;
}

/* Sanitizes untrusted bytes into valid UTF-8 with control chars stripped.
 * Never splits a multibyte UTF-8 sequence; always NUL-terminates dst if dst_cap > 0. */
size_t lume_scrcpy_utf8_sanitize(const char *src, size_t src_len, char *dst, size_t dst_cap);

/* Connects a TCP socket to host:port with bounded connect & I/O timeouts.
 * Returns 0 on success (with *out_fd >= 0) or -errno on failure. */
int lume_scrcpy_tcp_connect(const char *host, uint16_t port, uint32_t timeout_ms, int *out_fd);

/* Applies SO_NOSIGPIPE (when available), TCP_NODELAY, and rcv/snd timeouts. */
void lume_scrcpy_socket_configure(int fd, uint32_t timeout_ms);

/* Clears SO_RCVTIMEO/SO_SNDTIMEO on fd (for post-handshake poll-driven loops). */
void lume_scrcpy_socket_clear_timeouts(int fd);

/* Sets or clears O_NONBLOCK on fd. Returns 0 or -errno. */
int lume_scrcpy_socket_set_nonblock(int fd, bool nonblock);

/* Returns monotonic wall-clock milliseconds via CLOCK_MONOTONIC. */
uint64_t lume_scrcpy_monotonic_ms(void);

struct LumeScrcpyPacketHeader;

/* Reads exactly len bytes from fd before monotonic deadline_ms (CLOCK_MONOTONIC ms).
 * Returns 0 on success, -ETIMEDOUT if deadline_ms is reached, or -errno. */
int lume_scrcpy_read_exact_deadline(int fd, uint8_t *buf, size_t len, uint64_t deadline_ms);

/* Reads one scrcpy packet (header + payload) before a single monotonic deadline_ms. */
int lume_scrcpy_read_packet_deadline(int fd,
                                     struct LumeScrcpyPacketHeader *hdr_out,
                                     uint8_t *payload_buf,
                                     size_t payload_cap,
                                     uint64_t deadline_ms);

/* Annex-B H.264/H.265 IRAP NAL detector shared between lau1_bridge and lau1_gop_queue. */
bool lume_scrcpy_detect_annexb_irap(uint8_t lau1_codec, const uint8_t *data, size_t len);

#endif /* LUME_SCRCPY_INTERNAL_H */
