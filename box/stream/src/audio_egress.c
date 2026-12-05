/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_stream_audio_egress.h"
#include "stream_internal.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

void lume_stream_audio_clock_reset(LumeStreamAudioClock *clk) {
    if (!clk) return;
    memset(clk, 0, sizeof(*clk));
}

uint64_t lume_stream_audio_clock_next_pts_us(LumeStreamAudioClock *clk,
                                             uint64_t now_monotonic_us,
                                             uint32_t frames) {
    if (!clk) return now_monotonic_us;
    if (!clk->anchored) {
        clk->base_pts_us = (now_monotonic_us != 0u) ? now_monotonic_us : lume_stream_mono_us();
        clk->total_frames = 0u;
        clk->anchored = true;
    }
    uint64_t secs = clk->total_frames / LUME_AUDIO_SAMPLE_RATE;
    uint64_t rem = clk->total_frames % LUME_AUDIO_SAMPLE_RATE;
    uint64_t pts_us = clk->base_pts_us + secs * 1000000ULL +
                      (rem * 1000000ULL) / LUME_AUDIO_SAMPLE_RATE;
    clk->total_frames += (uint64_t)frames;
    return pts_us;
}

static int validate_audio_frame_layout(uint32_t tile_id,
                                       uint32_t sample_rate_hz,
                                       uint16_t channels,
                                       uint16_t reserved,
                                       LumeAudioCodec codec,
                                       uint32_t frames,
                                       size_t data_bytes) {
    if (tile_id == 0u ||
        sample_rate_hz != LUME_AUDIO_SAMPLE_RATE ||
        channels != LUME_AUDIO_CHANNELS ||
        reserved != 0u) {
        return -EINVAL;
    }
    if (data_bytes > LUME_LAF1_MAX_PAYLOAD_BYTES) {
        return -EMSGSIZE;
    }
    if (codec == LUME_AUDIO_CODEC_PCM_S16) {
        if ((uint64_t)frames * (uint64_t)channels * 2ULL != (uint64_t)data_bytes) {
            return -EINVAL;
        }
        return 0;
    }
    if (codec == LUME_AUDIO_CODEC_PCM_F32) {
        if ((uint64_t)frames * (uint64_t)channels * 4ULL != (uint64_t)data_bytes) {
            return -EINVAL;
        }
        return 0;
    }
    if (codec == LUME_AUDIO_CODEC_OPUS) {
        if (frames == 0u || data_bytes == 0u) return -EINVAL;
        return 0;
    }
    return -EINVAL;
}

int lume_stream_audio_build_frame(uint32_t tile_id,
                                  LumeAudioCodec codec,
                                  uint64_t pts_us,
                                  const void *pcm_data,
                                  size_t pcm_bytes,
                                  uint32_t frames,
                                  LumeAudioFrame *out) {
    if (!out || (pcm_bytes > 0u && !pcm_data)) return -EINVAL;
    if (codec != LUME_AUDIO_CODEC_PCM_S16 && codec != LUME_AUDIO_CODEC_PCM_F32) {
        return -EINVAL;
    }
    int rc = validate_audio_frame_layout(tile_id, LUME_AUDIO_SAMPLE_RATE, LUME_AUDIO_CHANNELS,
                                         0u, codec, frames, pcm_bytes);
    if (rc != 0) return rc;

    memset(out, 0, sizeof(*out));
    out->tile_id = tile_id;
    out->sample_rate_hz = LUME_AUDIO_SAMPLE_RATE;
    out->channels = LUME_AUDIO_CHANNELS;
    out->reserved = 0u;
    out->codec = codec;
    out->pts_us = pts_us;
    out->data = pcm_data;
    out->data_bytes = pcm_bytes;
    out->frames = frames;
    return 0;
}

int lume_laf1_encode_header(const LumeAudioFrame *frame, uint8_t out[LUME_LAF1_HEADER_BYTES]) {
    if (!frame || !out) return -EINVAL;
    int rc = validate_audio_frame_layout(frame->tile_id,
                                         frame->sample_rate_hz,
                                         frame->channels,
                                         frame->reserved,
                                         frame->codec,
                                         frame->frames,
                                         frame->data_bytes);
    if (rc != 0) return rc;

    lume_put_le32(out + 0, LUME_LAF1_MAGIC);
    lume_put_le16(out + 4, (uint16_t)LUME_LAF1_VERSION);
    out[6] = (uint8_t)frame->codec;
    out[7] = (uint8_t)frame->channels;
    lume_put_le32(out + 8, frame->sample_rate_hz);
    lume_put_le32(out + 12, frame->tile_id);
    lume_put_le32(out + 16, frame->frames);
    lume_put_le32(out + 20, (uint32_t)frame->data_bytes);
    lume_put_le64(out + 24, frame->pts_us);
    return 0;
}

int lume_laf1_decode_header(const uint8_t buf[LUME_LAF1_HEADER_BYTES], LumeLaf1Header *out) {
    if (!buf || !out) return -EINVAL;
    LumeLaf1Header h;
    h.magic = lume_get_le32(buf + 0);
    h.version = lume_get_le16(buf + 4);
    h.codec = buf[6];
    h.channels = buf[7];
    h.sample_rate_hz = lume_get_le32(buf + 8);
    h.tile_id = lume_get_le32(buf + 12);
    h.frames = lume_get_le32(buf + 16);
    h.data_bytes = lume_get_le32(buf + 20);
    h.pts_us = lume_get_le64(buf + 24);

    if (h.magic != LUME_LAF1_MAGIC || h.version != LUME_LAF1_VERSION) {
        return -EBADMSG;
    }
    int rc = validate_audio_frame_layout(h.tile_id, h.sample_rate_hz, h.channels, 0u,
                                         (LumeAudioCodec)h.codec, h.frames, h.data_bytes);
    if (rc != 0) return rc;
    *out = h;
    return 0;
}

int lume_stream_audio_send_laf1(int fd, const LumeAudioFrame *frame) {
    if (fd < 0 || !frame || (frame->data_bytes > 0u && !frame->data)) return -EINVAL;
    uint8_t hdr[LUME_LAF1_HEADER_BYTES];
    int rc = lume_laf1_encode_header(frame, hdr);
    if (rc != 0) return rc;

    int sock_type = 0;
    socklen_t st_len = sizeof(sock_type);
    bool is_packet = (getsockopt(fd, SOL_SOCKET, SO_TYPE, &sock_type, &st_len) == 0 &&
                      (sock_type == SOCK_SEQPACKET || sock_type == SOCK_DGRAM));

    if (is_packet) {
        struct iovec iov[2];
        iov[0].iov_base = hdr;
        iov[0].iov_len = sizeof(hdr);
        iov[1].iov_base = (void *)frame->data;
        iov[1].iov_len = frame->data_bytes;
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = iov;
        msg.msg_iovlen = (frame->data_bytes > 0u) ? 2 : 1;
        ssize_t n;
        do {
            n = sendmsg(fd, &msg, MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);
        if (n < 0) return -errno;
        if ((size_t)n != sizeof(hdr) + frame->data_bytes) return -EMSGSIZE;
        return 0;
    }

    rc = lume_stream_write_all(fd, hdr, sizeof(hdr));
    if (rc != 0) return rc;
    if (frame->data_bytes > 0u) {
        rc = lume_stream_write_all(fd, frame->data, frame->data_bytes);
    }
    return rc;
}

int lume_stream_audio_recv_laf1(int fd,
                                LumeLaf1Header *hdr_out,
                                uint8_t *payload_buf,
                                size_t payload_cap) {
    if (fd < 0 || !hdr_out) return -EINVAL;

    int sock_type = 0;
    socklen_t st_len = sizeof(sock_type);
    bool is_packet = (getsockopt(fd, SOL_SOCKET, SO_TYPE, &sock_type, &st_len) == 0 &&
                      (sock_type == SOCK_SEQPACKET || sock_type == SOCK_DGRAM));

    if (is_packet) {
        uint8_t hdr[LUME_LAF1_HEADER_BYTES];
        struct iovec iov[2];
        iov[0].iov_base = hdr;
        iov[0].iov_len = sizeof(hdr);
        iov[1].iov_base = payload_buf;
        iov[1].iov_len = payload_buf ? payload_cap : 0u;
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = iov;
        msg.msg_iovlen = (payload_buf && payload_cap > 0u) ? 2 : 1;
        ssize_t n;
        do {
            n = recvmsg(fd, &msg, 0);
        } while (n < 0 && errno == EINTR);
        if (n < 0) return -errno;
        if (n == 0) return -ECONNRESET;
        if ((msg.msg_flags & MSG_TRUNC) != 0 || (size_t)n < sizeof(hdr)) return -EBADMSG;
        LumeLaf1Header parsed;
        int rc = lume_laf1_decode_header(hdr, &parsed);
        if (rc != 0) return rc;
        if ((size_t)n != sizeof(hdr) + parsed.data_bytes) return -EBADMSG;
        *hdr_out = parsed;
        return 0;
    }

    uint8_t hdr[LUME_LAF1_HEADER_BYTES];
    int rc = lume_stream_read_exact(fd, hdr, sizeof(hdr), 2000);
    if (rc != 0) return rc;
    LumeLaf1Header parsed;
    rc = lume_laf1_decode_header(hdr, &parsed);
    if (rc != 0) return rc;
    if (parsed.data_bytes > payload_cap || (parsed.data_bytes > 0u && !payload_buf)) {
        return -ENOBUFS;
    }
    if (parsed.data_bytes > 0u) {
        rc = lume_stream_read_exact(fd, payload_buf, parsed.data_bytes, 2000);
        if (rc != 0) return rc;
    }
    *hdr_out = parsed;
    return 0;
}

int lume_stream_audio_push_to_bus(LumeAudioBus *bus,
                                  const LumeAudioFrame *frame,
                                  size_t *frames_written_out) {
    if (!bus || !frame) return -EINVAL;
    return lume_audio_bus_push_contract_frame(bus, frame, frames_written_out);
}
