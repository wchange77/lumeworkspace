/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_scrcpy_protocol.h"
#include "scrcpy_internal.h"

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>

static bool is_irap_nal(uint8_t lau1_codec, uint8_t hdr_byte) {
    if (lau1_codec == LUME_SCRCPY_LAU1_CODEC_H264) {
        return (hdr_byte & 0x1fu) == 5u;
    }
    if (lau1_codec == LUME_SCRCPY_LAU1_CODEC_H265) {
        uint8_t t = (hdr_byte >> 1) & 0x3fu;
        return t >= 16u && t <= 21u; /* BLA / IDR / CRA IRAP NAL units */
    }
    return false;
}

static size_t find_annexb_start_code(const uint8_t *data, size_t len, size_t from, size_t *out_sc_len) {
    for (size_t i = from; i + 2u < len; i++) {
        if (data[i] == 0x00u && data[i + 1u] == 0x00u) {
            if (data[i + 2u] == 0x01u) {
                *out_sc_len = 3u;
                return i;
            }
            if (i + 3u < len && data[i + 2u] == 0x00u && data[i + 3u] == 0x01u) {
                *out_sc_len = 4u;
                return i;
            }
        }
    }
    *out_sc_len = 0u;
    return len;
}

bool lume_scrcpy_detect_annexb_irap(uint8_t lau1_codec, const uint8_t *data, size_t len) {
    if (!data || len < 4u) {
        return false;
    }
    size_t pos = 0u;
    while (pos < len) {
        size_t sc = 0u;
        size_t start = find_annexb_start_code(data, len, pos, &sc);
        if (sc == 0u || start + sc >= len) {
            break;
        }
        if (is_irap_nal(lau1_codec, data[start + sc])) {
            return true;
        }
        pos = start + sc + 1u;
    }
    return false;
}

int lume_scrcpy_lau1_bridge_init(LumeScrcpyLau1Bridge *bridge,
                                 uint32_t tile_id,
                                 uint32_t stream_id,
                                 uint32_t scrcpy_codec_id) {
    if (!bridge || tile_id == 0u || stream_id == 0u) {
        return -EINVAL;
    }
    uint8_t lau1_codec = lume_scrcpy_codec_to_lau1(scrcpy_codec_id);
    if (lau1_codec == 0u) {
        return -EPROTONOSUPPORT;
    }
    memset(bridge, 0, sizeof(*bridge));
    bridge->tile_id = tile_id;
    bridge->stream_id = stream_id;
    bridge->lau1_codec = lau1_codec;
    bridge->next_seq = 1u;
    return 0;
}

int lume_scrcpy_lau1_build_header(uint8_t out[LUME_SCRCPY_LAU1_HEADER_SIZE],
                                  uint32_t tile_id,
                                  uint32_t stream_id,
                                  uint64_t seq,
                                  uint64_t capture_ts_us,
                                  uint8_t lau1_codec,
                                  uint8_t flags,
                                  uint32_t au_len) {
    if (!out || tile_id == 0u || au_len == 0u || au_len > LUME_SCRCPY_MAX_PACKET_SIZE) {
        return -EINVAL;
    }
    if ((flags & ~LUME_SCRCPY_LAU1_FLAG_IRAP) != 0u) {
        return -EINVAL;
    }
    if (lau1_codec != LUME_SCRCPY_LAU1_CODEC_H264 &&
        lau1_codec != LUME_SCRCPY_LAU1_CODEC_H265) {
        return -EINVAL;
    }
    lume_scrcpy_put_be32(out + 0, LUME_SCRCPY_LAU1_MAGIC);
    out[4] = LUME_SCRCPY_LAU1_VERSION;
    out[5] = LUME_SCRCPY_LAU1_TYPE_AU;
    out[6] = lau1_codec;
    out[7] = flags;
    lume_scrcpy_put_be32(out + 8, tile_id);
    lume_scrcpy_put_be32(out + 12, stream_id);
    lume_scrcpy_put_be64(out + 16, seq);
    lume_scrcpy_put_be64(out + 24, capture_ts_us);
    lume_scrcpy_put_be32(out + 32, au_len);
    lume_scrcpy_put_be16(out + 36, 0u); /* frag_index */
    lume_scrcpy_put_be16(out + 38, 1u); /* frag_count = 1 for TCP single-AU framing */
    lume_scrcpy_put_be16(out + 40, 0u); /* frag_size = 0 when frag_count == 1 */
    lume_scrcpy_put_be16(out + 42, 0u); /* reserved */
    return 0;
}

static int prepare_au_layout(LumeScrcpyLau1Bridge *bridge,
                             const LumeScrcpyPacketHeader *pkt,
                             const uint8_t *payload,
                             bool *out_is_irap,
                             size_t *out_prepend_len,
                             uint32_t *out_au_len) {
    if (!bridge || !pkt || !payload || !out_is_irap || !out_prepend_len || !out_au_len) {
        return -EINVAL;
    }
    if (bridge->tile_id == 0u ||
        (bridge->lau1_codec != LUME_SCRCPY_LAU1_CODEC_H264 &&
         bridge->lau1_codec != LUME_SCRCPY_LAU1_CODEC_H265)) {
        return -EINVAL;
    }
    if (pkt->packet_size == 0u) {
        return -EINVAL;
    }
    if (pkt->packet_size > LUME_SCRCPY_MAX_PACKET_SIZE) {
        bridge->dropped_oversize++;
        return -EMSGSIZE;
    }

    if (pkt->is_config) {
        if ((size_t)pkt->packet_size > LUME_SCRCPY_MAX_CONFIG_SIZE) {
            bridge->dropped_oversize++;
            return -EMSGSIZE;
        }
        memcpy(bridge->config_buf, payload, (size_t)pkt->packet_size);
        bridge->config_len = (size_t)pkt->packet_size;
        bridge->config_packets++;
        *out_is_irap = false;
        *out_prepend_len = 0u;
        *out_au_len = 0u;
        return 0;
    }

    bool is_irap = pkt->is_key_frame ||
                   lume_scrcpy_detect_annexb_irap(bridge->lau1_codec, payload, (size_t)pkt->packet_size);
    size_t prepend_len = 0u;
    if (is_irap && bridge->config_len > 0u) {
        bool already_prefixed = ((size_t)pkt->packet_size >= bridge->config_len) &&
                                (memcmp(payload, bridge->config_buf, bridge->config_len) == 0);
        if (!already_prefixed) {
            prepend_len = bridge->config_len;
        }
    }

    /* Checked arithmetic: prevent integer wrap and enforce LAU1 1 MiB ceiling. */
    if (prepend_len > LUME_SCRCPY_MAX_PACKET_SIZE ||
        (size_t)pkt->packet_size > LUME_SCRCPY_MAX_PACKET_SIZE - prepend_len) {
        bridge->dropped_oversize++;
        return -EMSGSIZE;
    }

    *out_is_irap = is_irap;
    *out_prepend_len = prepend_len;
    *out_au_len = (uint32_t)(prepend_len + (size_t)pkt->packet_size);
    return 1;
}

int lume_scrcpy_lau1_bridge_frame(LumeScrcpyLau1Bridge *bridge,
                                  const LumeScrcpyPacketHeader *pkt,
                                  const uint8_t *payload,
                                  uint8_t *out_buf,
                                  size_t out_cap,
                                  size_t *out_len_ptr) {
    if (!out_len_ptr) {
        return -EINVAL;
    }
    *out_len_ptr = 0u;

    bool is_irap = false;
    size_t prepend_len = 0u;
    uint32_t au_len = 0u;
    int rc = prepare_au_layout(bridge, pkt, payload, &is_irap, &prepend_len, &au_len);
    if (rc <= 0) {
        return rc;
    }

    if (!out_buf || out_cap < LUME_SCRCPY_LAU1_HEADER_SIZE ||
        (size_t)au_len > out_cap - LUME_SCRCPY_LAU1_HEADER_SIZE) {
        return -ENOBUFS;
    }

    uint8_t flags = is_irap ? LUME_SCRCPY_LAU1_FLAG_IRAP : 0u;
    rc = lume_scrcpy_lau1_build_header(out_buf,
                                       bridge->tile_id,
                                       bridge->stream_id,
                                       bridge->next_seq,
                                       pkt->pts_us,
                                       bridge->lau1_codec,
                                       flags,
                                       au_len);
    if (rc != 0) {
        return rc;
    }

    size_t offset = LUME_SCRCPY_LAU1_HEADER_SIZE;
    if (prepend_len > 0u) {
        memcpy(out_buf + offset, bridge->config_buf, prepend_len);
        offset += prepend_len;
    }
    memcpy(out_buf + offset, payload, (size_t)pkt->packet_size);
    offset += (size_t)pkt->packet_size;

    bridge->next_seq++;
    bridge->frames_sent++;
    if (is_irap) {
        bridge->keyframes_sent++;
    }
    *out_len_ptr = offset;
    return 1;
}

int lume_scrcpy_lau1_bridge_send_tcp(LumeScrcpyLau1Bridge *bridge,
                                     int lau1_fd,
                                     const LumeScrcpyPacketHeader *pkt,
                                     const uint8_t *payload) {
    if (lau1_fd < 0) {
        return -EINVAL;
    }

    bool is_irap = false;
    size_t prepend_len = 0u;
    uint32_t au_len = 0u;
    int rc = prepare_au_layout(bridge, pkt, payload, &is_irap, &prepend_len, &au_len);
    if (rc <= 0) {
        return rc;
    }

    uint8_t hdr[LUME_SCRCPY_LAU1_HEADER_SIZE];
    uint8_t flags = is_irap ? LUME_SCRCPY_LAU1_FLAG_IRAP : 0u;
    rc = lume_scrcpy_lau1_build_header(hdr,
                                       bridge->tile_id,
                                       bridge->stream_id,
                                       bridge->next_seq,
                                       pkt->pts_us,
                                       bridge->lau1_codec,
                                       flags,
                                       au_len);
    if (rc != 0) {
        return rc;
    }

    rc = lume_scrcpy_write_exact(lau1_fd, hdr, sizeof(hdr));
    if (rc != 0) {
        return rc;
    }
    if (prepend_len > 0u) {
        rc = lume_scrcpy_write_exact(lau1_fd, bridge->config_buf, prepend_len);
        if (rc != 0) {
            return rc;
        }
    }
    rc = lume_scrcpy_write_exact(lau1_fd, payload, (size_t)pkt->packet_size);
    if (rc != 0) {
        return rc;
    }

    bridge->next_seq++;
    bridge->frames_sent++;
    if (is_irap) {
        bridge->keyframes_sent++;
    }
    return 1;
}

int lume_scrcpy_lau1_parse_key_request(const uint8_t *buf,
                                       size_t len,
                                       LumeScrcpyLau1KeyRequest *out) {
    if (!buf || !out || len != LUME_SCRCPY_LAU1_KEY_REQUEST_SIZE) {
        return -EBADMSG;
    }
    if (lume_scrcpy_get_be32(buf + 0) != LUME_SCRCPY_LAU1_MAGIC ||
        buf[4] != LUME_SCRCPY_LAU1_VERSION ||
        buf[5] != LUME_SCRCPY_LAU1_TYPE_KEY_REQUEST ||
        buf[6] != 0u ||
        buf[7] != 0u) {
        return -EBADMSG;
    }
    uint32_t au_len = lume_scrcpy_get_be32(buf + 32);
    uint16_t frag_index = lume_scrcpy_get_be16(buf + 36);
    uint16_t frag_count = lume_scrcpy_get_be16(buf + 38);
    uint16_t frag_size = lume_scrcpy_get_be16(buf + 40);
    uint16_t reserved = lume_scrcpy_get_be16(buf + 42);
    if (au_len != 8u || frag_index != 0u || frag_count != 1u || frag_size != 0u || reserved != 0u) {
        return -EBADMSG;
    }

    out->tile_id = lume_scrcpy_get_be32(buf + 8);
    out->stream_id = lume_scrcpy_get_be32(buf + 12);
    out->last_seq = lume_scrcpy_get_be64(buf + 16);
    out->reason = lume_scrcpy_get_be32(buf + LUME_SCRCPY_LAU1_HEADER_SIZE);
    out->attempt = lume_scrcpy_get_be32(buf + LUME_SCRCPY_LAU1_HEADER_SIZE + 4u);
    return 0;
}

int lume_scrcpy_lau1_try_read_key_request(LumeScrcpyLau1Bridge *bridge,
                                          int lau1_fd,
                                          LumeScrcpyLau1KeyRequest *out) {
    if (lau1_fd < 0 || !out) {
        return -EINVAL;
    }
    struct pollfd pfd;
    pfd.fd = lau1_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    int prc;
    do {
        prc = poll(&pfd, 1, 0);
    } while (prc < 0 && errno == EINTR);
    if (prc < 0) {
        return -errno;
    }
    if (prc == 0) {
        return 0;
    }
    if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) {
        return -EIO;
    }
    if ((pfd.revents & POLLIN) == 0) {
        if ((pfd.revents & POLLHUP) != 0) {
            return -ECONNRESET;
        }
        return 0;
    }

    uint8_t fallback_raw[LUME_SCRCPY_LAU1_KEY_REQUEST_SIZE];
    uint8_t *raw = bridge ? bridge->key_req_rx : fallback_raw;
    size_t used = bridge ? bridge->key_req_rx_used : 0u;

    /* Non-blocking incremental accumulator so split TCP segments or spurious POLLIN
     * on O_NONBLOCK sockets never return spurious -EAGAIN errors or lose partial bytes. */
    while (used < LUME_SCRCPY_LAU1_KEY_REQUEST_SIZE) {
        ssize_t got;
        do {
            got = recv(lau1_fd,
                       raw + used,
                       LUME_SCRCPY_LAU1_KEY_REQUEST_SIZE - used,
                       MSG_DONTWAIT);
        } while (got < 0 && errno == EINTR);

        if (got < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (bridge) {
                    bridge->key_req_rx_used = used;
                }
                return 0;
            }
            if (bridge) {
                bridge->key_req_rx_used = 0u;
            }
            return -errno;
        }
        if (got == 0) {
            if (bridge) {
                bridge->key_req_rx_used = 0u;
            }
            return -ECONNRESET;
        }
        used += (size_t)got;
    }

    if (bridge) {
        bridge->key_req_rx_used = 0u;
    }
    int rc = lume_scrcpy_lau1_parse_key_request(raw, LUME_SCRCPY_LAU1_KEY_REQUEST_SIZE, out);
    if (rc != 0) {
        return rc;
    }
    if (bridge) {
        bridge->key_requests_rx++;
    }
    return 1;
}
