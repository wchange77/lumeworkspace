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

#include "lume_stream_video_egress.h"
#include "lume_rtc_wire.h"
#include "stream_internal.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct LumeVideoEgress {
    LumeVideoEgressMode mode;
    uint32_t tile_id;
    uint32_t stream_id;
    uint32_t codec;
    LumeLocalMediaSender *local_tx;
    int tcp_fd;
    uint8_t key_rx_buf[LUME_STREAM_LAU1_KEY_REQ_BYTES];
    size_t key_rx_used;
    LumeVideoEgressStats stats;
};

int lume_stream_lau1_encode_header(uint8_t out[LUME_STREAM_LAU1_HEADER_BYTES],
                                   uint32_t tile_id,
                                   uint32_t stream_id,
                                   uint64_t seq,
                                   uint64_t capture_ts_us,
                                   uint8_t codec,
                                   uint8_t flags,
                                   uint32_t au_len) {
    if (!out || tile_id == 0u || au_len == 0u || au_len > LUME_LOCAL_MEDIA_LIMIT_MAX_AU) {
        return -EINVAL;
    }
    if ((flags & ~LUME_STREAM_LAU1_FLAG_KEY) != 0u) {
        return -EINVAL;
    }
    if (codec != LUME_CODEC_H264 && codec != LUME_CODEC_H265) {
        return -EINVAL;
    }
    lume_put_be32(out + 0, LUME_STREAM_LAU1_MAGIC);
    out[4] = (uint8_t)LUME_STREAM_LAU1_VERSION;
    out[5] = (uint8_t)LUME_STREAM_LAU1_TYPE_AU;
    out[6] = codec;
    out[7] = flags;
    lume_put_be32(out + 8, tile_id);
    lume_put_be32(out + 12, stream_id);
    lume_put_be64(out + 16, seq);
    lume_put_be64(out + 24, capture_ts_us);
    lume_put_be32(out + 32, au_len);
    lume_put_be16(out + 36, 0u);
    lume_put_be16(out + 38, 1u); /* TCP single-AU framing */
    lume_put_be16(out + 40, 0u);
    lume_put_be16(out + 42, 0u);
    return 0;
}

int lume_stream_lau1_parse_key_request(const uint8_t buf[LUME_STREAM_LAU1_KEY_REQ_BYTES],
                                       LumeVideoKeyRequest *out) {
    if (!buf || !out) return -EINVAL;
    if (lume_get_be32(buf + 0) != LUME_STREAM_LAU1_MAGIC ||
        buf[4] != LUME_STREAM_LAU1_VERSION ||
        buf[5] != LUME_STREAM_LAU1_TYPE_KEY_REQUEST ||
        buf[6] != 0u || buf[7] != 0u) {
        return -EBADMSG;
    }
    if (lume_get_be32(buf + 32) != 8u ||
        lume_get_be16(buf + 36) != 0u ||
        lume_get_be16(buf + 38) != 1u ||
        lume_get_be16(buf + 40) != 0u ||
        lume_get_be16(buf + 42) != 0u) {
        return -EBADMSG;
    }
    out->tile_id = lume_get_be32(buf + 8);
    out->reason = lume_get_be32(buf + 44);
    out->attempt = lume_get_be32(buf + 48);
    return 0;
}

int lume_stream_video_egress_open(const LumeVideoEgressConfig *cfg, LumeVideoEgress **out) {
    if (!cfg || !out || cfg->tile_id == 0u) return -EINVAL;
    if (cfg->codec != LUME_CODEC_H264 && cfg->codec != LUME_CODEC_H265) return -EINVAL;

    LumeVideoEgress *eg = (LumeVideoEgress *)calloc(1u, sizeof(*eg));
    if (!eg) return -ENOMEM;
    eg->mode = cfg->mode;
    eg->tile_id = cfg->tile_id;
    eg->stream_id = cfg->stream_id != 0u ? cfg->stream_id : 1u;
    eg->codec = cfg->codec;
    eg->tcp_fd = -1;

    if (cfg->mode == LUME_VIDEO_EGRESS_LOCAL_SHM) {
        if (!cfg->unix_socket_path || cfg->unix_socket_path[0] == '\0') {
            free(eg);
            return -EINVAL;
        }
        LumeLocalMediaSenderConfig scfg;
        memset(&scfg, 0, sizeof(scfg));
        scfg.socket_path = cfg->unix_socket_path;
        scfg.tile_id = cfg->tile_id;
        scfg.codec = cfg->codec;
        scfg.ring_slots = cfg->ring_slots;
        scfg.slot_bytes = cfg->slot_bytes;
        int rc = lume_local_media_sender_connect(&scfg, &eg->local_tx);
        if (rc != 0) {
            free(eg);
            return rc;
        }
    } else if (cfg->mode == LUME_VIDEO_EGRESS_LAU1_TCP) {
        if (cfg->tcp_port == 0u) {
            free(eg);
            return -EINVAL;
        }
        const char *host = (cfg->tcp_host && cfg->tcp_host[0] != '\0') ? cfg->tcp_host : "127.0.0.1";
        int fd = lume_stream_tcp_connect(host, cfg->tcp_port, 2000u);
        if (fd < 0) {
            free(eg);
            return fd;
        }
        eg->tcp_fd = fd;
    } else {
        free(eg);
        return -EINVAL;
    }

    *out = eg;
    return 0;
}

int lume_stream_video_egress_send_au(LumeVideoEgress *eg,
                                     uint64_t seq,
                                     uint64_t capture_ts_us,
                                     uint64_t media_pts_us,
                                     const uint8_t *au,
                                     size_t au_len,
                                     bool is_key) {
    if (!eg || !au || au_len == 0u || au_len > LUME_LOCAL_MEDIA_LIMIT_MAX_AU) {
        return -EINVAL;
    }
    int rc = 0;
    if (eg->mode == LUME_VIDEO_EGRESS_LOCAL_SHM) {
        uint32_t flags = is_key ? LUME_LOCAL_MEDIA_FLAG_KEY : 0u;
        rc = lume_local_media_sender_send_au(eg->local_tx, seq, capture_ts_us, media_pts_us,
                                             au, au_len, flags);
    } else {
        uint8_t hdr[LUME_STREAM_LAU1_HEADER_BYTES];
        uint8_t flags = is_key ? LUME_STREAM_LAU1_FLAG_KEY : 0u;
        rc = lume_stream_lau1_encode_header(hdr, eg->tile_id, eg->stream_id, seq, capture_ts_us,
                                            (uint8_t)eg->codec, flags, (uint32_t)au_len);
        if (rc == 0) {
            rc = lume_stream_write_all(eg->tcp_fd, hdr, sizeof(hdr));
        }
        if (rc == 0) {
            rc = lume_stream_write_all(eg->tcp_fd, au, au_len);
        }
    }

    if (rc != 0) {
        eg->stats.send_errors++;
        return rc;
    }
    eg->stats.aus_sent++;
    if (is_key) eg->stats.keyframes_sent++;
    eg->stats.bytes_sent += (uint64_t)au_len;
    return 0;
}

int lume_stream_video_egress_poll_key_request(LumeVideoEgress *eg,
                                              LumeVideoKeyRequest *out,
                                              int timeout_ms) {
    if (!eg || !out) return -EINVAL;
    if (eg->mode == LUME_VIDEO_EGRESS_LOCAL_SHM) {
        LumeLocalMediaKeyRequest kr;
        int rc = lume_local_media_sender_poll_key_request(eg->local_tx, &kr, timeout_ms);
        if (rc == 1) {
            out->tile_id = kr.tile_id;
            out->reason = kr.reason;
            out->attempt = kr.attempt;
            eg->stats.key_requests_received++;
        }
        return rc;
    }

    struct pollfd pfd;
    pfd.fd = eg->tcp_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr;
    do {
        pr = poll(&pfd, 1, timeout_ms);
    } while (pr < 0 && errno == EINTR);
    if (pr < 0) return -errno;
    if (pr == 0) return 0;
    if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) return -EIO;
    if ((pfd.revents & POLLIN) == 0) {
        return ((pfd.revents & POLLHUP) != 0) ? -ECONNRESET : 0;
    }

    while (eg->key_rx_used < LUME_STREAM_LAU1_KEY_REQ_BYTES) {
        ssize_t n;
        do {
            n = recv(eg->tcp_fd,
                     eg->key_rx_buf + eg->key_rx_used,
                     LUME_STREAM_LAU1_KEY_REQ_BYTES - eg->key_rx_used,
                     MSG_DONTWAIT);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            eg->key_rx_used = 0u;
            return -errno;
        }
        if (n == 0) {
            eg->key_rx_used = 0u;
            return -ECONNRESET;
        }
        eg->key_rx_used += (size_t)n;
    }

    eg->key_rx_used = 0u;
    int rc = lume_stream_lau1_parse_key_request(eg->key_rx_buf, out);
    if (rc != 0) return rc;
    eg->stats.key_requests_received++;
    return 1;
}

void lume_stream_video_egress_get_stats(const LumeVideoEgress *eg, LumeVideoEgressStats *out) {
    if (!eg || !out) return;
    *out = eg->stats;
}

void lume_stream_video_egress_close(LumeVideoEgress *eg) {
    if (!eg) return;
    if (eg->local_tx) {
        lume_local_media_sender_close(eg->local_tx);
        eg->local_tx = NULL;
    }
    if (eg->tcp_fd >= 0) {
        close(eg->tcp_fd);
        eg->tcp_fd = -1;
    }
    free(eg);
}
