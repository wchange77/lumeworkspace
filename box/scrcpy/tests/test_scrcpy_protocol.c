/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_scrcpy_protocol.h"
#include "scrcpy_internal.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            abort();                                                                        \
        }                                                                                   \
    } while (0)

static void test_device_and_codec_meta(void) {
    /* Device metadata: NUL-padded UTF-8 + control char stripping + full 64-byte boundary */
    uint8_t dev_raw[LUME_SCRCPY_DEVICE_NAME_SIZE];
    memset(dev_raw, 0, sizeof(dev_raw));
    const char *raw_name = "Pixel\x07 8 Pro \xE4\xB8\xAD";
    memcpy(dev_raw, raw_name, strlen(raw_name));

    char parsed[LUME_SCRCPY_DEVICE_NAME_SIZE + 1u];
    CHECK(lume_scrcpy_parse_device_meta(dev_raw, parsed) == 0);
    CHECK(strcmp(parsed, "Pixel 8 Pro \xE4\xB8\xAD") == 0);

    /* Non-NUL-terminated 64-byte buffer with trailing incomplete UTF-8 lead byte */
    memset(dev_raw, 'A', sizeof(dev_raw));
    dev_raw[63] = 0xE4u;
    CHECK(lume_scrcpy_parse_device_meta(dev_raw, parsed) == 0);
    CHECK(strlen(parsed) == 63u);

    /* Video metadata: H264, H265, AV1 */
    uint8_t vraw[LUME_SCRCPY_VIDEO_META_SIZE];
    LumeScrcpyVideoMeta vmeta;

    lume_scrcpy_put_be32(vraw + 0, LUME_SCRCPY_CODEC_H264);
    lume_scrcpy_put_be32(vraw + 4, 1920u);
    lume_scrcpy_put_be32(vraw + 8, 1080u);
    CHECK(lume_scrcpy_parse_video_meta(vraw, &vmeta) == 0);
    CHECK(vmeta.codec_id == LUME_SCRCPY_CODEC_H264);
    CHECK(vmeta.width == 1920u && vmeta.height == 1080u);
    CHECK(lume_scrcpy_codec_to_lau1(vmeta.codec_id) == LUME_SCRCPY_LAU1_CODEC_H264);

    lume_scrcpy_put_be32(vraw + 0, LUME_SCRCPY_CODEC_H265);
    lume_scrcpy_put_be32(vraw + 4, 2560u);
    lume_scrcpy_put_be32(vraw + 8, 1440u);
    CHECK(lume_scrcpy_parse_video_meta(vraw, &vmeta) == 0);
    CHECK(lume_scrcpy_codec_to_lau1(vmeta.codec_id) == LUME_SCRCPY_LAU1_CODEC_H265);

    lume_scrcpy_put_be32(vraw + 0, LUME_SCRCPY_CODEC_AV1);
    CHECK(lume_scrcpy_parse_video_meta(vraw, &vmeta) == 0);
    CHECK(lume_scrcpy_codec_to_lau1(vmeta.codec_id) == 0u);

    /* Invalid video metadata */
    lume_scrcpy_put_be32(vraw + 0, 0xDEADBEEFu);
    CHECK(lume_scrcpy_parse_video_meta(vraw, &vmeta) == -EBADMSG);
    lume_scrcpy_put_be32(vraw + 0, LUME_SCRCPY_CODEC_H264);
    lume_scrcpy_put_be32(vraw + 4, 0u);
    CHECK(lume_scrcpy_parse_video_meta(vraw, &vmeta) == -EBADMSG);
    lume_scrcpy_put_be32(vraw + 4, LUME_SCRCPY_MAX_VIDEO_DIM + 1u);
    CHECK(lume_scrcpy_parse_video_meta(vraw, &vmeta) == -EBADMSG);

    /* Audio metadata */
    uint8_t araw[LUME_SCRCPY_AUDIO_META_SIZE];
    LumeScrcpyAudioMeta ameta;
    lume_scrcpy_put_be32(araw, LUME_SCRCPY_AUDIO_OPUS);
    CHECK(lume_scrcpy_parse_audio_meta(araw, &ameta) == 0);
    CHECK(ameta.codec_id == LUME_SCRCPY_AUDIO_OPUS);

    lume_scrcpy_put_be32(araw, LUME_SCRCPY_AUDIO_RAW);
    CHECK(lume_scrcpy_parse_audio_meta(araw, &ameta) == 0);
    CHECK(ameta.codec_id == LUME_SCRCPY_AUDIO_RAW);

    lume_scrcpy_put_be32(araw, 0x11223344u);
    CHECK(lume_scrcpy_parse_audio_meta(araw, &ameta) == -EBADMSG);
}

static void test_packet_header_bounds(void) {
    uint8_t raw[LUME_SCRCPY_PACKET_HEADER_SIZE];
    LumeScrcpyPacketHeader hdr;
    LumeScrcpyPacketHeader dec;

    memset(&hdr, 0, sizeof(hdr));
    hdr.is_config = true;
    hdr.is_key_frame = false;
    hdr.pts_us = 0u;
    hdr.packet_size = 32u;
    CHECK(lume_scrcpy_encode_packet_header(&hdr, raw) == 0);
    CHECK((raw[0] & 0x80u) != 0u && (raw[0] & 0x40u) == 0u);
    CHECK(lume_scrcpy_parse_packet_header(raw, &dec) == 0);
    CHECK(dec.is_config && !dec.is_key_frame && dec.pts_us == 0u && dec.packet_size == 32u);

    hdr.is_config = false;
    hdr.is_key_frame = true;
    hdr.pts_us = UINT64_C(0x3FFFFFFFFFFFFFFF);
    hdr.packet_size = LUME_SCRCPY_MAX_PACKET_SIZE;
    CHECK(lume_scrcpy_encode_packet_header(&hdr, raw) == 0);
    CHECK(lume_scrcpy_parse_packet_header(raw, &dec) == 0);
    CHECK(!dec.is_config && dec.is_key_frame);
    CHECK(dec.pts_us == UINT64_C(0x3FFFFFFFFFFFFFFF));
    CHECK(dec.packet_size == LUME_SCRCPY_MAX_PACKET_SIZE);

    /* Zero size -> -EBADMSG */
    lume_scrcpy_put_be64(raw, 1000u);
    lume_scrcpy_put_be32(raw + 8, 0u);
    CHECK(lume_scrcpy_parse_packet_header(raw, &dec) == -EBADMSG);

    /* Oversize (> 1 MiB) -> -EMSGSIZE */
    lume_scrcpy_put_be32(raw + 8, LUME_SCRCPY_MAX_PACKET_SIZE + 1u);
    CHECK(lume_scrcpy_parse_packet_header(raw, &dec) == -EMSGSIZE);

    /* UINT32_MAX -> -EMSGSIZE */
    lume_scrcpy_put_be32(raw + 8, UINT32_MAX);
    CHECK(lume_scrcpy_parse_packet_header(raw, &dec) == -EMSGSIZE);

    /* PTS overflow into flag bits rejected by encoder */
    hdr.pts_us = LUME_SCRCPY_PACKET_FLAG_KEY_FRAME;
    hdr.packet_size = 16u;
    CHECK(lume_scrcpy_encode_packet_header(&hdr, raw) == -EINVAL);
}

static void test_lau1_bridge_h264_h265_and_overflow(void) {
    LumeScrcpyLau1Bridge br;
    /* AV1 unsupported for LAU1 */
    CHECK(lume_scrcpy_lau1_bridge_init(&br, 1u, 1u, LUME_SCRCPY_CODEC_AV1) == -EPROTONOSUPPORT);
    CHECK(lume_scrcpy_lau1_bridge_init(&br, 0u, 1u, LUME_SCRCPY_CODEC_H264) == -EINVAL);

    /* H.264 CONFIG + KEY_FRAME + P-frame */
    CHECK(lume_scrcpy_lau1_bridge_init(&br, 3u, 0x53435201u, LUME_SCRCPY_CODEC_H264) == 0);

    const uint8_t sps_pps[] = {0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1E, 0, 0, 0, 1, 0x68, 0xCE, 0x3C};
    const uint8_t idr[]     = {0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21};
    const uint8_t pframe[]  = {0, 0, 0, 1, 0x41, 0x9A, 0x24, 0x6C};

    uint8_t out[256];
    size_t out_len = 0u;

    LumeScrcpyPacketHeader cfg_hdr = { .pts_us = 0u, .packet_size = (uint32_t)sizeof(sps_pps), .is_config = true, .is_key_frame = false };
    CHECK(lume_scrcpy_lau1_bridge_frame(&br, &cfg_hdr, sps_pps, out, sizeof(out), &out_len) == 0);
    CHECK(out_len == 0u && br.config_len == sizeof(sps_pps) && br.config_packets == 1u);

    LumeScrcpyPacketHeader key_hdr = { .pts_us = 123456u, .packet_size = (uint32_t)sizeof(idr), .is_config = false, .is_key_frame = true };
    CHECK(lume_scrcpy_lau1_bridge_frame(&br, &key_hdr, idr, out, sizeof(out), &out_len) == 1);
    CHECK(out_len == LUME_SCRCPY_LAU1_HEADER_SIZE + sizeof(sps_pps) + sizeof(idr));

    /* Verify exact 44-byte big-endian LAU1 header fields */
    CHECK(memcmp(out, "LAU1", 4) == 0);
    CHECK(out[4] == LUME_SCRCPY_LAU1_VERSION);
    CHECK(out[5] == LUME_SCRCPY_LAU1_TYPE_AU);
    CHECK(out[6] == LUME_SCRCPY_LAU1_CODEC_H264);
    CHECK(out[7] == LUME_SCRCPY_LAU1_FLAG_IRAP);
    CHECK(lume_scrcpy_get_be32(out + 8) == 3u);
    CHECK(lume_scrcpy_get_be32(out + 12) == 0x53435201u);
    CHECK(lume_scrcpy_get_be64(out + 16) == 1u);
    CHECK(lume_scrcpy_get_be64(out + 24) == 123456u);
    CHECK(lume_scrcpy_get_be32(out + 32) == (uint32_t)(sizeof(sps_pps) + sizeof(idr)));
    CHECK(lume_scrcpy_get_be16(out + 36) == 0u);
    CHECK(lume_scrcpy_get_be16(out + 38) == 1u);
    CHECK(lume_scrcpy_get_be16(out + 40) == 0u);
    CHECK(lume_scrcpy_get_be16(out + 42) == 0u);
    CHECK(memcmp(out + LUME_SCRCPY_LAU1_HEADER_SIZE, sps_pps, sizeof(sps_pps)) == 0);
    CHECK(memcmp(out + LUME_SCRCPY_LAU1_HEADER_SIZE + sizeof(sps_pps), idr, sizeof(idr)) == 0);

    /* Non-key P-frame must NOT prepend CONFIG and must clear IRAP flag */
    LumeScrcpyPacketHeader p_hdr = { .pts_us = 140123u, .packet_size = (uint32_t)sizeof(pframe), .is_config = false, .is_key_frame = false };
    CHECK(lume_scrcpy_lau1_bridge_frame(&br, &p_hdr, pframe, out, sizeof(out), &out_len) == 1);
    CHECK(out_len == LUME_SCRCPY_LAU1_HEADER_SIZE + sizeof(pframe));
    CHECK(out[7] == 0u);
    CHECK(lume_scrcpy_get_be64(out + 16) == 2u);
    CHECK(lume_scrcpy_get_be32(out + 32) == (uint32_t)sizeof(pframe));
    CHECK(memcmp(out + LUME_SCRCPY_LAU1_HEADER_SIZE, pframe, sizeof(pframe)) == 0);

    /* Too-small output buffer must return -ENOBUFS without advancing seq */
    CHECK(lume_scrcpy_lau1_bridge_frame(&br, &p_hdr, pframe, out, 40u, &out_len) == -ENOBUFS);
    CHECK(br.next_seq == 3u);

    /* H.265 VPS/SPS/PPS + Annex-B IRAP detection even when key flag is cleared */
    CHECK(lume_scrcpy_lau1_bridge_init(&br, 5u, 0xABCD0001u, LUME_SCRCPY_CODEC_H265) == 0);
    const uint8_t hevc_cfg[] = {0, 0, 0, 1, (32u << 1), 0x01, 0, 0, 0, 1, (33u << 1), 0x01, 0, 0, 0, 1, (34u << 1), 0x01};
    const uint8_t hevc_idr[] = {0, 0, 0, 1, (19u << 1), 0x01, 0xAF};
    LumeScrcpyPacketHeader hcfg = { .pts_us = 0u, .packet_size = (uint32_t)sizeof(hevc_cfg), .is_config = true, .is_key_frame = false };
    LumeScrcpyPacketHeader hidr = { .pts_us = 500000u, .packet_size = (uint32_t)sizeof(hevc_idr), .is_config = false, .is_key_frame = false };
    CHECK(lume_scrcpy_lau1_bridge_frame(&br, &hcfg, hevc_cfg, out, sizeof(out), &out_len) == 0);
    CHECK(lume_scrcpy_lau1_bridge_frame(&br, &hidr, hevc_idr, out, sizeof(out), &out_len) == 1);
    CHECK(out[6] == LUME_SCRCPY_LAU1_CODEC_H265);
    CHECK(out[7] == LUME_SCRCPY_LAU1_FLAG_IRAP);
    CHECK(out_len == LUME_SCRCPY_LAU1_HEADER_SIZE + sizeof(hevc_cfg) + sizeof(hevc_idr));

    /* Oversize CONFIG (> 64 KiB) rejected safely */
    uint8_t *big_cfg_buf = (uint8_t *)malloc(LUME_SCRCPY_MAX_CONFIG_SIZE + 1u);
    uint8_t *big_idr_buf = (uint8_t *)malloc(LUME_SCRCPY_MAX_PACKET_SIZE);
    CHECK(big_cfg_buf != NULL && big_idr_buf != NULL);
    memset(big_cfg_buf, 0x67, LUME_SCRCPY_MAX_CONFIG_SIZE + 1u);
    memset(big_idr_buf, 0x65, LUME_SCRCPY_MAX_PACKET_SIZE);

    LumeScrcpyPacketHeader big_cfg = { .pts_us = 0u, .packet_size = LUME_SCRCPY_MAX_CONFIG_SIZE + 1u, .is_config = true, .is_key_frame = false };
    CHECK(lume_scrcpy_lau1_bridge_frame(&br, &big_cfg, big_cfg_buf, out, sizeof(out), &out_len) == -EMSGSIZE);
    CHECK(br.dropped_oversize == 1u);

    /* Checked arithmetic: CONFIG (32 KiB) + KEY_FRAME (1 MiB - 16 KiB) > 1 MiB rejected safely */
    LumeScrcpyPacketHeader cfg32k = { .pts_us = 0u, .packet_size = 32u * 1024u, .is_config = true, .is_key_frame = false };
    CHECK(lume_scrcpy_lau1_bridge_frame(&br, &cfg32k, big_cfg_buf, out, sizeof(out), &out_len) == 0);
    LumeScrcpyPacketHeader huge_idr = {
        .pts_us = 999u,
        .packet_size = LUME_SCRCPY_MAX_PACKET_SIZE - (16u * 1024u),
        .is_config = false,
        .is_key_frame = true
    };
    CHECK(lume_scrcpy_lau1_bridge_frame(&br, &huge_idr, big_idr_buf, out, sizeof(out), &out_len) == -EMSGSIZE);
    CHECK(br.dropped_oversize == 2u);
    free(big_cfg_buf);
    free(big_idr_buf);
}

static void test_lau1_key_request_parse(void) {
    uint8_t req_raw[LUME_SCRCPY_LAU1_KEY_REQUEST_SIZE];
    memset(req_raw, 0, sizeof(req_raw));
    lume_scrcpy_put_be32(req_raw + 0, LUME_SCRCPY_LAU1_MAGIC);
    req_raw[4] = LUME_SCRCPY_LAU1_VERSION;
    req_raw[5] = LUME_SCRCPY_LAU1_TYPE_KEY_REQUEST;
    req_raw[6] = 0u;
    req_raw[7] = 0u;
    lume_scrcpy_put_be32(req_raw + 8, 7u);
    lume_scrcpy_put_be32(req_raw + 12, 0x01020304u);
    lume_scrcpy_put_be64(req_raw + 16, 42u);
    lume_scrcpy_put_be64(req_raw + 24, 0u);
    lume_scrcpy_put_be32(req_raw + 32, 8u);
    lume_scrcpy_put_be16(req_raw + 36, 0u);
    lume_scrcpy_put_be16(req_raw + 38, 1u);
    lume_scrcpy_put_be16(req_raw + 40, 0u);
    lume_scrcpy_put_be16(req_raw + 42, 0u);
    lume_scrcpy_put_be32(req_raw + 44, 3u); /* reason */
    lume_scrcpy_put_be32(req_raw + 48, 2u); /* attempt */

    LumeScrcpyLau1KeyRequest parsed;
    CHECK(lume_scrcpy_lau1_parse_key_request(req_raw, sizeof(req_raw), &parsed) == 0);
    CHECK(parsed.tile_id == 7u);
    CHECK(parsed.stream_id == 0x01020304u);
    CHECK(parsed.last_seq == 42u);
    CHECK(parsed.reason == 3u);
    CHECK(parsed.attempt == 2u);

    /* Reject malformed key requests */
    CHECK(lume_scrcpy_lau1_parse_key_request(req_raw, sizeof(req_raw) - 1u, &parsed) == -EBADMSG);
    req_raw[6] = 1u; /* non-zero codec invalid for key request */
    CHECK(lume_scrcpy_lau1_parse_key_request(req_raw, sizeof(req_raw), &parsed) == -EBADMSG);
    req_raw[6] = 0u;
    req_raw[43] = 1u; /* non-zero reserved invalid */
    CHECK(lume_scrcpy_lau1_parse_key_request(req_raw, sizeof(req_raw), &parsed) == -EBADMSG);
}

typedef struct TrickleArgs {
    int fd;
    const uint8_t *data;
    size_t len;
    size_t chunk;
    unsigned int delay_ms;
} TrickleArgs;

static void *trickle_writer_thread(void *arg) {
    const TrickleArgs *a = (const TrickleArgs *)arg;
    size_t off = 0u;
    while (off < a->len) {
        size_t n = a->len - off;
        if (n > a->chunk) {
            n = a->chunk;
        }
        if (lume_scrcpy_write_exact(a->fd, a->data + off, n) != 0) {
            break;
        }
        off += n;
        if (off < a->len) {
            struct timespec ts;
            ts.tv_sec = (time_t)(a->delay_ms / 1000u);
            ts.tv_nsec = (long)((a->delay_ms % 1000u) * 1000000u);
            (void)nanosleep(&ts, NULL);
        }
    }
    return NULL;
}

static void test_read_packet_deadline(void) {
    int sv[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    /* 1. Complete packet arrives before deadline -> succeeds. */
    uint8_t wire[LUME_SCRCPY_PACKET_HEADER_SIZE + 256u];
    LumeScrcpyPacketHeader hdr = {
        .pts_us = 4242u,
        .packet_size = 256u,
        .is_config = false,
        .is_key_frame = true
    };
    CHECK(lume_scrcpy_encode_packet_header(&hdr, wire) == 0);
    for (size_t i = 0u; i < 256u; i++) {
        wire[LUME_SCRCPY_PACKET_HEADER_SIZE + i] = (uint8_t)(i & 0xffu);
    }
    CHECK(lume_scrcpy_write_exact(sv[1], wire, sizeof(wire)) == 0);

    LumeScrcpyPacketHeader got_hdr;
    uint8_t got_payload[256u];
    CHECK(lume_scrcpy_read_packet_deadline(
              sv[0], &got_hdr, got_payload, sizeof(got_payload), lume_scrcpy_monotonic_ms() + 500u) == 0);
    CHECK(got_hdr.pts_us == 4242u && got_hdr.packet_size == 256u && got_hdr.is_key_frame);
    CHECK(memcmp(got_payload, wire + LUME_SCRCPY_PACKET_HEADER_SIZE, 256u) == 0);

    /* 2. Already-expired deadline -> immediate -ETIMEDOUT. */
    CHECK(lume_scrcpy_read_packet_deadline(
              sv[0], &got_hdr, got_payload, sizeof(got_payload), lume_scrcpy_monotonic_ms()) == -ETIMEDOUT);

    /* 3. Trickling chunks every 40 ms across a 256-byte packet (~640 ms total) must
     *    still abort with -ETIMEDOUT at the single 150 ms absolute deadline. */
    TrickleArgs ta = {
        .fd = sv[1],
        .data = wire,
        .len = sizeof(wire),
        .chunk = 16u,
        .delay_ms = 40u
    };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, trickle_writer_thread, &ta) == 0);
    uint64_t t0 = lume_scrcpy_monotonic_ms();
    int rc = lume_scrcpy_read_packet_deadline(sv[0], &got_hdr, got_payload, sizeof(got_payload), t0 + 150u);
    uint64_t elapsed = lume_scrcpy_monotonic_ms() - t0;
    close(sv[0]);
    CHECK(pthread_join(th, NULL) == 0);
    close(sv[1]);
    CHECK(rc == -ETIMEDOUT);
    CHECK(elapsed >= 100u && elapsed < 450u);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    test_device_and_codec_meta();
    test_packet_header_bounds();
    test_lau1_bridge_h264_h265_and_overflow();
    test_lau1_key_request_parse();
    test_read_packet_deadline();
    printf("[PASS] test_scrcpy_protocol (5 test suites)\n");
    return 0;
}
