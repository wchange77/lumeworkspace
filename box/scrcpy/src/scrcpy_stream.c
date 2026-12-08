/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_scrcpy_protocol.h"
#include "scrcpy_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

size_t lume_scrcpy_utf8_sanitize(const char *src, size_t src_len, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0u) {
        return 0u;
    }
    if (!src || src_len == 0u) {
        dst[0] = '\0';
        return 0u;
    }
    const unsigned char *s = (const unsigned char *)src;
    size_t i = 0u;
    size_t out = 0u;
    while (i < src_len && out + 1u < dst_cap) {
        unsigned char c = s[i];
        if (c < 0x20u || c == 0x7Fu) {
            i++;
            continue;
        }
        size_t seq = 0u;
        if (!lume_scrcpy_is_valid_utf8_seq(s + i, src_len - i, &seq)) {
            i++;
            continue;
        }
        if (out + seq >= dst_cap) {
            break;
        }
        memcpy(dst + out, src + i, seq);
        out += seq;
        i += seq;
    }
    dst[out] = '\0';
    return out;
}

void lume_scrcpy_socket_configure(int fd, uint32_t timeout_ms) {
    if (fd < 0) {
        return;
    }
    int one = 1;
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (timeout_ms > 0u) {
        struct timeval tv;
        tv.tv_sec = (time_t)(timeout_ms / 1000u);
        tv.tv_usec = (suseconds_t)((timeout_ms % 1000u) * 1000u);
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
}

void lume_scrcpy_socket_clear_timeouts(int fd) {
    if (fd < 0) {
        return;
    }
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

int lume_scrcpy_socket_set_nonblock(int fd, bool nonblock) {
    if (fd < 0) {
        return -EINVAL;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -errno;
    }
    int next = nonblock ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    if (fcntl(fd, F_SETFL, next) < 0) {
        return -errno;
    }
    return 0;
}

uint64_t lume_scrcpy_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

int lume_scrcpy_tcp_connect(const char *host, uint16_t port, uint32_t timeout_ms, int *out_fd) {
    if (!host || host[0] == '\0' || port == 0u || !out_fd) {
        return -EINVAL;
    }
    *out_fd = -1;

    char port_str[16];
    int n = snprintf(port_str, sizeof(port_str), "%u", (unsigned int)port);
    if (n <= 0 || (size_t)n >= sizeof(port_str)) {
        return -EINVAL;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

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
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }

        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int wait_ms = (timeout_ms > 0u && timeout_ms <= 600000u) ? (int)timeout_ms : 5000;
            int prc;
            do {
                prc = poll(&pfd, 1, wait_ms);
            } while (prc < 0 && errno == EINTR);
            if (prc == 0) {
                last_err = -ETIMEDOUT;
                close(fd);
                continue;
            }
            if (prc < 0) {
                last_err = -errno;
                close(fd);
                continue;
            }
            int so_err = 0;
            socklen_t so_len = (socklen_t)sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) < 0) {
                last_err = -errno;
                close(fd);
                continue;
            }
            if (so_err != 0) {
                last_err = -so_err;
                close(fd);
                continue;
            }
            rc = 0;
        } else if (rc < 0) {
            last_err = -errno;
            close(fd);
            continue;
        }

        if (flags >= 0) {
            (void)fcntl(fd, F_SETFL, flags);
        }
        lume_scrcpy_socket_configure(fd, timeout_ms);
        freeaddrinfo(res);
        *out_fd = fd;
        return 0;
    }

    freeaddrinfo(res);
    return last_err;
}

int lume_scrcpy_read_exact(int fd, uint8_t *buf, size_t len) {
    if (fd < 0 || (!buf && len > 0u)) {
        return -EINVAL;
    }
    size_t got = 0u;
    while (got < len) {
        ssize_t n = recv(fd, buf + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            return -ECONNRESET;
        }
        got += (size_t)n;
    }
    return 0;
}

int lume_scrcpy_read_exact_deadline(int fd, uint8_t *buf, size_t len, uint64_t deadline_ms) {
    if (fd < 0 || (!buf && len > 0u)) {
        return -EINVAL;
    }
    size_t got = 0u;
    while (got < len) {
        uint64_t now = lume_scrcpy_monotonic_ms();
        if (now >= deadline_ms) {
            return -ETIMEDOUT;
        }
        ssize_t n = recv(fd, buf + got, len - got, MSG_DONTWAIT);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n == 0) {
            return -ECONNRESET;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            return -errno;
        }
        now = lume_scrcpy_monotonic_ms();
        if (now >= deadline_ms) {
            return -ETIMEDOUT;
        }
        uint64_t remain = deadline_ms - now;
        int wait_ms = (remain > (uint64_t)INT_MAX) ? INT_MAX : (int)remain;
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int prc = poll(&pfd, 1, wait_ms);
        if (prc == 0) {
            return -ETIMEDOUT;
        }
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if ((pfd.revents & POLLNVAL) != 0) {
            return -EBADF;
        }
    }
    return 0;
}

int lume_scrcpy_write_exact(int fd, const uint8_t *buf, size_t len) {
    if (fd < 0 || (!buf && len > 0u)) {
        return -EINVAL;
    }
    size_t sent = 0u;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, LUME_SCRCPY_SEND_FLAGS);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            return -EPIPE;
        }
        sent += (size_t)n;
    }
    return 0;
}

int lume_scrcpy_parse_device_meta(const uint8_t buf[LUME_SCRCPY_DEVICE_NAME_SIZE],
                                  char out_name[LUME_SCRCPY_DEVICE_NAME_SIZE + 1u]) {
    if (!buf || !out_name) {
        return -EINVAL;
    }
    size_t raw_len = 0u;
    while (raw_len < LUME_SCRCPY_DEVICE_NAME_SIZE && buf[raw_len] != 0u) {
        raw_len++;
    }
    (void)lume_scrcpy_utf8_sanitize((const char *)buf, raw_len, out_name, LUME_SCRCPY_DEVICE_NAME_SIZE + 1u);
    return 0;
}

int lume_scrcpy_parse_video_meta(const uint8_t buf[LUME_SCRCPY_VIDEO_META_SIZE],
                                 LumeScrcpyVideoMeta *out) {
    if (!buf || !out) {
        return -EINVAL;
    }
    uint32_t codec_id = lume_scrcpy_get_be32(buf);
    uint32_t width = lume_scrcpy_get_be32(buf + 4);
    uint32_t height = lume_scrcpy_get_be32(buf + 8);

    if (codec_id != LUME_SCRCPY_CODEC_H264 &&
        codec_id != LUME_SCRCPY_CODEC_H265 &&
        codec_id != LUME_SCRCPY_CODEC_AV1) {
        return -EBADMSG;
    }
    if (width == 0u || height == 0u ||
        width > LUME_SCRCPY_MAX_VIDEO_DIM || height > LUME_SCRCPY_MAX_VIDEO_DIM) {
        return -EBADMSG;
    }

    out->codec_id = codec_id;
    out->width = width;
    out->height = height;
    return 0;
}

int lume_scrcpy_parse_audio_meta(const uint8_t buf[LUME_SCRCPY_AUDIO_META_SIZE],
                                 LumeScrcpyAudioMeta *out) {
    if (!buf || !out) {
        return -EINVAL;
    }
    uint32_t codec_id = lume_scrcpy_get_be32(buf);
    if (codec_id != LUME_SCRCPY_AUDIO_DISABLED &&
        codec_id != LUME_SCRCPY_AUDIO_ERROR &&
        codec_id != LUME_SCRCPY_AUDIO_OPUS &&
        codec_id != LUME_SCRCPY_AUDIO_AAC &&
        codec_id != LUME_SCRCPY_AUDIO_FLAC &&
        codec_id != LUME_SCRCPY_AUDIO_RAW) {
        return -EBADMSG;
    }
    out->codec_id = codec_id;
    return 0;
}

int lume_scrcpy_parse_packet_header(const uint8_t buf[LUME_SCRCPY_PACKET_HEADER_SIZE],
                                    LumeScrcpyPacketHeader *out) {
    if (!buf || !out) {
        return -EINVAL;
    }
    uint64_t pts_and_flags = lume_scrcpy_get_be64(buf);
    uint32_t packet_size = lume_scrcpy_get_be32(buf + 8);

    if (packet_size == 0u) {
        return -EBADMSG;
    }
    if (packet_size > LUME_SCRCPY_MAX_PACKET_SIZE) {
        return -EMSGSIZE;
    }

    out->is_config = (pts_and_flags & LUME_SCRCPY_PACKET_FLAG_CONFIG) != 0u;
    out->is_key_frame = (pts_and_flags & LUME_SCRCPY_PACKET_FLAG_KEY_FRAME) != 0u;
    out->pts_us = pts_and_flags & LUME_SCRCPY_PACKET_PTS_MASK;
    out->packet_size = packet_size;
    return 0;
}

int lume_scrcpy_encode_packet_header(const LumeScrcpyPacketHeader *hdr,
                                     uint8_t out[LUME_SCRCPY_PACKET_HEADER_SIZE]) {
    if (!hdr || !out) {
        return -EINVAL;
    }
    if (hdr->packet_size == 0u || hdr->packet_size > LUME_SCRCPY_MAX_PACKET_SIZE) {
        return -EINVAL;
    }
    if ((hdr->pts_us & ~LUME_SCRCPY_PACKET_PTS_MASK) != 0u) {
        return -EINVAL;
    }
    uint64_t pts_and_flags = hdr->pts_us;
    if (hdr->is_config) {
        pts_and_flags |= LUME_SCRCPY_PACKET_FLAG_CONFIG;
    }
    if (hdr->is_key_frame) {
        pts_and_flags |= LUME_SCRCPY_PACKET_FLAG_KEY_FRAME;
    }
    lume_scrcpy_put_be64(out, pts_and_flags);
    lume_scrcpy_put_be32(out + 8, hdr->packet_size);
    return 0;
}

uint8_t lume_scrcpy_codec_to_lau1(uint32_t scrcpy_codec_id) {
    if (scrcpy_codec_id == LUME_SCRCPY_CODEC_H264) {
        return LUME_SCRCPY_LAU1_CODEC_H264;
    }
    if (scrcpy_codec_id == LUME_SCRCPY_CODEC_H265) {
        return LUME_SCRCPY_LAU1_CODEC_H265;
    }
    return 0u;
}

int lume_scrcpy_read_dummy_byte(int fd) {
    uint8_t dummy = 0xffu;
    int rc = lume_scrcpy_read_exact(fd, &dummy, 1u);
    if (rc != 0) {
        return rc;
    }
    if (dummy != 0x00u) {
        return -EBADMSG;
    }
    return 0;
}

int lume_scrcpy_read_device_meta(int fd, char out_name[LUME_SCRCPY_DEVICE_NAME_SIZE + 1u]) {
    if (!out_name) {
        return -EINVAL;
    }
    uint8_t raw[LUME_SCRCPY_DEVICE_NAME_SIZE];
    int rc = lume_scrcpy_read_exact(fd, raw, sizeof(raw));
    if (rc != 0) {
        return rc;
    }
    return lume_scrcpy_parse_device_meta(raw, out_name);
}

int lume_scrcpy_read_video_meta(int fd, LumeScrcpyVideoMeta *out) {
    if (!out) {
        return -EINVAL;
    }
    uint8_t raw[LUME_SCRCPY_VIDEO_META_SIZE];
    int rc = lume_scrcpy_read_exact(fd, raw, sizeof(raw));
    if (rc != 0) {
        return rc;
    }
    return lume_scrcpy_parse_video_meta(raw, out);
}

int lume_scrcpy_read_audio_meta(int fd, LumeScrcpyAudioMeta *out) {
    if (!out) {
        return -EINVAL;
    }
    uint8_t raw[LUME_SCRCPY_AUDIO_META_SIZE];
    int rc = lume_scrcpy_read_exact(fd, raw, sizeof(raw));
    if (rc != 0) {
        return rc;
    }
    return lume_scrcpy_parse_audio_meta(raw, out);
}

int lume_scrcpy_read_packet(int fd,
                            LumeScrcpyPacketHeader *hdr_out,
                            uint8_t *payload_buf,
                            size_t payload_cap) {
    if (!hdr_out || !payload_buf) {
        return -EINVAL;
    }
    uint8_t raw_hdr[LUME_SCRCPY_PACKET_HEADER_SIZE];
    int rc = lume_scrcpy_read_exact(fd, raw_hdr, sizeof(raw_hdr));
    if (rc != 0) {
        return rc;
    }
    rc = lume_scrcpy_parse_packet_header(raw_hdr, hdr_out);
    if (rc != 0) {
        return rc;
    }
    if ((size_t)hdr_out->packet_size > payload_cap) {
        return -ENOBUFS;
    }
    return lume_scrcpy_read_exact(fd, payload_buf, (size_t)hdr_out->packet_size);
}

int lume_scrcpy_read_packet_deadline(int fd,
                                     LumeScrcpyPacketHeader *hdr_out,
                                     uint8_t *payload_buf,
                                     size_t payload_cap,
                                     uint64_t deadline_ms) {
    if (!hdr_out || !payload_buf) {
        return -EINVAL;
    }
    uint8_t raw_hdr[LUME_SCRCPY_PACKET_HEADER_SIZE];
    int rc = lume_scrcpy_read_exact_deadline(fd, raw_hdr, sizeof(raw_hdr), deadline_ms);
    if (rc != 0) {
        return rc;
    }
    rc = lume_scrcpy_parse_packet_header(raw_hdr, hdr_out);
    if (rc != 0) {
        return rc;
    }
    if ((size_t)hdr_out->packet_size > payload_cap) {
        return -ENOBUFS;
    }
    return lume_scrcpy_read_exact_deadline(fd, payload_buf, (size_t)hdr_out->packet_size, deadline_ms);
}
