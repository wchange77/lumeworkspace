/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_scrcpy_adapter.h"
#include "lume_scrcpy_protocol.h"
#include "lume_scrcpy_uhid.h"
#include "scrcpy_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdbool.h>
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

static const uint8_t k_sps_pps[] = {
    0x00u, 0x00u, 0x00u, 0x01u, 0x67u, 0x64u, 0x00u, 0x28u,
    0x00u, 0x00u, 0x00u, 0x01u, 0x68u, 0xEEu, 0x3Cu, 0x80u
};
static const uint8_t k_idr1[] = { 0x00u, 0x00u, 0x00u, 0x01u, 0x65u, 0x88u, 0x84u, 0x01u, 0xAAu };
static const uint8_t k_p1[]   = { 0x00u, 0x00u, 0x00u, 0x01u, 0x41u, 0x9Au, 0x24u, 0x02u, 0xBBu };
static const uint8_t k_idr2[] = { 0x00u, 0x00u, 0x00u, 0x01u, 0x65u, 0x88u, 0x84u, 0x03u, 0xCCu };

typedef struct MockScrcpyServer {
    int listen_fd;
    uint16_t port;
    uint8_t ctrl_rx[4096];
    size_t ctrl_rx_len;
    int status;
} MockScrcpyServer;

typedef struct MockLau1Receiver {
    int listen_fd;
    uint16_t port;
    uint32_t expected_tile_id;
    uint32_t expected_stream_id;
    int frames_verified;
    int status;
} MockLau1Receiver;

static int open_loopback_listener(uint16_t *port_out) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    int one = 1;
    CHECK(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    CHECK(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    addr.sin_port = 0;
    CHECK(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    CHECK(listen(fd, 8) == 0);
    socklen_t len = (socklen_t)sizeof(addr);
    CHECK(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    *port_out = ntohs(addr.sin_port);
    return fd;
}

static void send_scrcpy_pkt(int fd, bool is_config, bool is_key, uint64_t pts_us,
                            const uint8_t *payload, size_t payload_len) {
    LumeScrcpyPacketHeader hdr = {
        .pts_us = pts_us,
        .packet_size = (uint32_t)payload_len,
        .is_config = is_config,
        .is_key_frame = is_key
    };
    uint8_t raw[LUME_SCRCPY_PACKET_HEADER_SIZE];
    CHECK(lume_scrcpy_encode_packet_header(&hdr, raw) == 0);
    CHECK(lume_scrcpy_write_exact(fd, raw, sizeof(raw)) == 0);
    CHECK(lume_scrcpy_write_exact(fd, payload, payload_len) == 0);
}

static void *mock_scrcpy_server_thread(void *arg) {
    MockScrcpyServer *srv = (MockScrcpyServer *)arg;
    int vfd = accept(srv->listen_fd, NULL, NULL);
    CHECK(vfd >= 0);

    /* Forward tunnel dummy byte */
    uint8_t dummy = 0x00u;
    CHECK(lume_scrcpy_write_exact(vfd, &dummy, 1u) == 0);

    /* Control socket connects second (audio=false) */
    int cfd = accept(srv->listen_fd, NULL, NULL);
    CHECK(cfd >= 0);

    /* 64-byte device metadata + 12-byte H.264 video codec header */
    uint8_t dev_meta[LUME_SCRCPY_DEVICE_NAME_SIZE];
    memset(dev_meta, 0, sizeof(dev_meta));
    memcpy(dev_meta, "Pixel 8 Pro", 11u);
    CHECK(lume_scrcpy_write_exact(vfd, dev_meta, sizeof(dev_meta)) == 0);

    uint8_t vmeta[LUME_SCRCPY_VIDEO_META_SIZE];
    lume_scrcpy_put_be32(vmeta + 0, LUME_SCRCPY_CODEC_H264);
    lume_scrcpy_put_be32(vmeta + 4, 1920u);
    lume_scrcpy_put_be32(vmeta + 8, 1080u);
    CHECK(lume_scrcpy_write_exact(vfd, vmeta, sizeof(vmeta)) == 0);

    /* Stream CONFIG + KEY_FRAME + P-frame + KEY_FRAME */
    send_scrcpy_pkt(vfd, true, false, 0u, k_sps_pps, sizeof(k_sps_pps));
    send_scrcpy_pkt(vfd, false, true, 100000u, k_idr1, sizeof(k_idr1));
    send_scrcpy_pkt(vfd, false, false, 116667u, k_p1, sizeof(k_p1));
    send_scrcpy_pkt(vfd, false, true, 200000u, k_idr2, sizeof(k_idr2));

    /* Drain all UHID control bytes sent by the adapter until client closes cfd */
    srv->ctrl_rx_len = 0u;
    while (srv->ctrl_rx_len < sizeof(srv->ctrl_rx)) {
        ssize_t got = recv(cfd, srv->ctrl_rx + srv->ctrl_rx_len,
                           sizeof(srv->ctrl_rx) - srv->ctrl_rx_len, 0);
        if (got < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (got == 0) {
            break;
        }
        srv->ctrl_rx_len += (size_t)got;
    }

    close(cfd);
    close(vfd);
    srv->status = 0;
    return NULL;
}

static void *mock_lau1_receiver_thread(void *arg) {
    MockLau1Receiver *rx = (MockLau1Receiver *)arg;
    int fd = accept(rx->listen_fd, NULL, NULL);
    CHECK(fd >= 0);

    for (uint64_t expected_seq = 1u; expected_seq <= 3u; expected_seq++) {
        uint8_t hdr[LUME_SCRCPY_LAU1_HEADER_SIZE];
        CHECK(lume_scrcpy_read_exact(fd, hdr, sizeof(hdr)) == 0);
        CHECK(memcmp(hdr, "LAU1", 4) == 0);
        CHECK(hdr[4] == LUME_SCRCPY_LAU1_VERSION);
        CHECK(hdr[5] == LUME_SCRCPY_LAU1_TYPE_AU);
        CHECK(hdr[6] == LUME_SCRCPY_LAU1_CODEC_H264);
        CHECK(lume_scrcpy_get_be32(hdr + 8) == rx->expected_tile_id);
        CHECK(lume_scrcpy_get_be32(hdr + 12) == rx->expected_stream_id);
        CHECK(lume_scrcpy_get_be64(hdr + 16) == expected_seq);
        CHECK(lume_scrcpy_get_be16(hdr + 36) == 0u);
        CHECK(lume_scrcpy_get_be16(hdr + 38) == 1u);
        CHECK(lume_scrcpy_get_be16(hdr + 40) == 0u);
        CHECK(lume_scrcpy_get_be16(hdr + 42) == 0u);

        uint32_t au_len = lume_scrcpy_get_be32(hdr + 32);
        uint8_t payload[256];
        CHECK(au_len <= sizeof(payload));
        CHECK(lume_scrcpy_read_exact(fd, payload, au_len) == 0);

        if (expected_seq == 1u) {
            CHECK(hdr[7] == LUME_SCRCPY_LAU1_FLAG_IRAP);
            CHECK(lume_scrcpy_get_be64(hdr + 24) == 100000u);
            CHECK(au_len == sizeof(k_sps_pps) + sizeof(k_idr1));
            CHECK(memcmp(payload, k_sps_pps, sizeof(k_sps_pps)) == 0);
            CHECK(memcmp(payload + sizeof(k_sps_pps), k_idr1, sizeof(k_idr1)) == 0);
        } else if (expected_seq == 2u) {
            CHECK(hdr[7] == 0u);
            CHECK(lume_scrcpy_get_be64(hdr + 24) == 116667u);
            CHECK(au_len == sizeof(k_p1));
            CHECK(memcmp(payload, k_p1, sizeof(k_p1)) == 0);

            /* Send a 52-byte LAU1 KEY_REQUEST back on the SAME TCP socket */
            uint8_t kreq[LUME_SCRCPY_LAU1_KEY_REQUEST_SIZE];
            memset(kreq, 0, sizeof(kreq));
            lume_scrcpy_put_be32(kreq + 0, LUME_SCRCPY_LAU1_MAGIC);
            kreq[4] = LUME_SCRCPY_LAU1_VERSION;
            kreq[5] = LUME_SCRCPY_LAU1_TYPE_KEY_REQUEST;
            lume_scrcpy_put_be32(kreq + 8, rx->expected_tile_id);
            lume_scrcpy_put_be32(kreq + 12, rx->expected_stream_id);
            lume_scrcpy_put_be64(kreq + 16, 2u);
            lume_scrcpy_put_be32(kreq + 32, 8u);
            lume_scrcpy_put_be16(kreq + 38, 1u);
            lume_scrcpy_put_be32(kreq + 44, 3u); /* reason */
            lume_scrcpy_put_be32(kreq + 48, 2u); /* attempt */
            CHECK(lume_scrcpy_write_exact(fd, kreq, sizeof(kreq)) == 0);
        } else if (expected_seq == 3u) {
            CHECK(hdr[7] == LUME_SCRCPY_LAU1_FLAG_IRAP);
            CHECK(lume_scrcpy_get_be64(hdr + 24) == 200000u);
            CHECK(au_len == sizeof(k_sps_pps) + sizeof(k_idr2));
            CHECK(memcmp(payload, k_sps_pps, sizeof(k_sps_pps)) == 0);
            CHECK(memcmp(payload + sizeof(k_sps_pps), k_idr2, sizeof(k_idr2)) == 0);
        }
        rx->frames_verified++;
    }

    close(fd);
    rx->status = 0;
    return NULL;
}

static int tcp_ctrl_sink(void *ctx, const uint8_t *data, size_t len) {
    int fd = *(int *)ctx;
    return lume_scrcpy_write_exact(fd, data, len);
}

/* Parses the exact captured scrcpy v3.x binary control stream byte-by-byte. */
static void verify_captured_uhid_wire_stream(const uint8_t *buf, size_t len) {
    size_t pos = 0u;
    int msg_idx = 0;

    int seen_create_kbd = 0;
    int seen_create_mouse = 0;
    int seen_screen_off = 0;
    int seen_zero_kbd_inputs = 0;
    int seen_zero_mouse_inputs = 0;
    int seen_destroy_kbd = 0;
    int seen_destroy_mouse = 0;
    int zero_inputs_before_destroy = 0;

    while (pos < len) {
        uint8_t type = buf[pos++];
        if (type == LUME_SCRCPY_CTRL_UHID_CREATE) {
            CHECK(pos + 7u <= len);
            uint16_t id = lume_scrcpy_get_be16(buf + pos); pos += 2u;
            uint16_t vid = lume_scrcpy_get_be16(buf + pos); pos += 2u;
            uint16_t pid = lume_scrcpy_get_be16(buf + pos); pos += 2u;
            uint8_t name_len = buf[pos++];
            CHECK(vid == 0x0000u && pid == 0x0000u);
            CHECK(pos + name_len + 2u <= len);
            pos += name_len;
            uint16_t desc_len = lume_scrcpy_get_be16(buf + pos); pos += 2u;
            CHECK(desc_len > 0u && pos + desc_len <= len);
            pos += desc_len;
            if (id == LUME_SCRCPY_UHID_ID_KEYBOARD) seen_create_kbd++;
            if (id == LUME_SCRCPY_UHID_ID_MOUSE) seen_create_mouse++;
        } else if (type == LUME_SCRCPY_CTRL_SET_DISPLAY_POWER) {
            CHECK(pos + 1u <= len);
            uint8_t on = buf[pos++];
            if (on == 0u) seen_screen_off++;
        } else if (type == LUME_SCRCPY_CTRL_UHID_INPUT) {
            CHECK(pos + 4u <= len);
            uint16_t id = lume_scrcpy_get_be16(buf + pos); pos += 2u;
            uint16_t rsize = lume_scrcpy_get_be16(buf + pos); pos += 2u;
            CHECK(pos + rsize <= len);
            bool all_zero = true;
            for (size_t i = 0u; i < rsize; i++) {
                if (buf[pos + i] != 0u) all_zero = false;
            }
            if (id == LUME_SCRCPY_UHID_ID_KEYBOARD) {
                CHECK(rsize == LUME_SCRCPY_UHID_KBD_REPORT_SIZE);
                if (all_zero) {
                    seen_zero_kbd_inputs++;
                    if (seen_destroy_kbd == 0) zero_inputs_before_destroy++;
                }
            } else if (id == LUME_SCRCPY_UHID_ID_MOUSE) {
                CHECK(rsize == LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE);
                if (all_zero) {
                    seen_zero_mouse_inputs++;
                    if (seen_destroy_mouse == 0) zero_inputs_before_destroy++;
                }
            } else {
                CHECK(false);
            }
            pos += rsize;
        } else if (type == LUME_SCRCPY_CTRL_UHID_DESTROY) {
            CHECK(pos + 2u <= len);
            uint16_t id = lume_scrcpy_get_be16(buf + pos); pos += 2u;
            if (id == LUME_SCRCPY_UHID_ID_KEYBOARD) seen_destroy_kbd++;
            if (id == LUME_SCRCPY_UHID_ID_MOUSE) seen_destroy_mouse++;
        } else {
            fprintf(stderr, "Unexpected control message type %u at offset %zu\n", (unsigned)type, pos - 1u);
            CHECK(false);
        }
        msg_idx++;
    }

    CHECK(pos == len);
    CHECK(msg_idx >= 12);
    CHECK(seen_create_kbd == 1 && seen_create_mouse == 1);
    CHECK(seen_screen_off == 1);
    /* Two zeroed reports each: once on input.release_all, once right before UHID_DESTROY on source.evict */
    CHECK(seen_zero_kbd_inputs == 2 && seen_zero_mouse_inputs == 2);
    CHECK(zero_inputs_before_destroy == 4);
    CHECK(seen_destroy_kbd == 1 && seen_destroy_mouse == 1);
}

int main(void) {
    MockScrcpyServer scrcpy_srv;
    memset(&scrcpy_srv, 0, sizeof(scrcpy_srv));
    scrcpy_srv.status = -1;
    scrcpy_srv.listen_fd = open_loopback_listener(&scrcpy_srv.port);

    MockLau1Receiver lau1_rx;
    memset(&lau1_rx, 0, sizeof(lau1_rx));
    lau1_rx.status = -1;
    lau1_rx.expected_tile_id = 7u;
    lau1_rx.expected_stream_id = 0x11223344u;
    lau1_rx.listen_fd = open_loopback_listener(&lau1_rx.port);

    pthread_t th_scrcpy;
    pthread_t th_lau1;
    CHECK(pthread_create(&th_scrcpy, NULL, mock_scrcpy_server_thread, &scrcpy_srv) == 0);
    CHECK(pthread_create(&th_lau1, NULL, mock_lau1_receiver_thread, &lau1_rx) == 0);

    /* 1. Connect video + control tunnels and run scrcpy-server v3.x handshake */
    int vfd = -1;
    int cfd = -1;
    int lau1_fd = -1;
    CHECK(lume_scrcpy_tcp_connect("127.0.0.1", scrcpy_srv.port, 3000u, &vfd) == 0);
    CHECK(lume_scrcpy_read_dummy_byte(vfd) == 0);
    CHECK(lume_scrcpy_tcp_connect("127.0.0.1", scrcpy_srv.port, 3000u, &cfd) == 0);

    char dev_name[LUME_SCRCPY_DEVICE_NAME_SIZE + 1u];
    LumeScrcpyVideoMeta vmeta;
    CHECK(lume_scrcpy_read_device_meta(vfd, dev_name) == 0);
    CHECK(strcmp(dev_name, "Pixel 8 Pro") == 0);
    CHECK(lume_scrcpy_read_video_meta(vfd, &vmeta) == 0);
    CHECK(vmeta.codec_id == LUME_SCRCPY_CODEC_H264 && vmeta.width == 1920u && vmeta.height == 1080u);

    /* 2. Connect to mock LAU1 receiver and initialize bridge */
    CHECK(lume_scrcpy_tcp_connect("127.0.0.1", lau1_rx.port, 3000u, &lau1_fd) == 0);
    LumeScrcpyLau1Bridge bridge;
    CHECK(lume_scrcpy_lau1_bridge_init(&bridge, 7u, 0x11223344u, vmeta.codec_id) == 0);

    /* 3. Forward CONFIG + KEY_FRAME + P-frame, receive LAU1 KEY_REQUEST, forward KEY_FRAME 2 */
    uint8_t pkt_buf[1024];
    LumeScrcpyPacketHeader phdr;

    /* Packet 1: CONFIG (cached, 0 frames emitted) */
    CHECK(lume_scrcpy_read_packet(vfd, &phdr, pkt_buf, sizeof(pkt_buf)) == 0);
    CHECK(lume_scrcpy_lau1_bridge_send_tcp(&bridge, lau1_fd, &phdr, pkt_buf) == 0);

    /* Packet 2: KEY_FRAME 1 -> LAU1 seq=1 with prepended SPS+PPS */
    CHECK(lume_scrcpy_read_packet(vfd, &phdr, pkt_buf, sizeof(pkt_buf)) == 0);
    CHECK(lume_scrcpy_lau1_bridge_send_tcp(&bridge, lau1_fd, &phdr, pkt_buf) == 1);

    /* Packet 3: P-frame -> LAU1 seq=2 */
    CHECK(lume_scrcpy_read_packet(vfd, &phdr, pkt_buf, sizeof(pkt_buf)) == 0);
    CHECK(lume_scrcpy_lau1_bridge_send_tcp(&bridge, lau1_fd, &phdr, pkt_buf) == 1);

    /* Read LAU1 LUME_AU_PKT_KEY_REQUEST back over the same TCP socket */
    LumeScrcpyLau1KeyRequest kreq;
    int got_kreq = 0;
    for (int tries = 0; tries < 200; tries++) {
        int r = lume_scrcpy_lau1_try_read_key_request(&bridge, lau1_fd, &kreq);
        if (r == 1) {
            got_kreq = 1;
            break;
        }
        CHECK(r == 0);
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 5000000L };
        nanosleep(&ts, NULL);
    }
    CHECK(got_kreq == 1);
    CHECK(kreq.tile_id == 7u && kreq.stream_id == 0x11223344u &&
          kreq.last_seq == 2u && kreq.reason == 3u && kreq.attempt == 2u);
    CHECK(bridge.key_requests_rx == 1u);

    /* Packet 4: KEY_FRAME 2 -> LAU1 seq=3 with prepended SPS+PPS */
    CHECK(lume_scrcpy_read_packet(vfd, &phdr, pkt_buf, sizeof(pkt_buf)) == 0);
    CHECK(lume_scrcpy_lau1_bridge_send_tcp(&bridge, lau1_fd, &phdr, pkt_buf) == 1);
    CHECK(bridge.frames_sent == 3u && bridge.keyframes_sent == 2u && bridge.config_packets == 1u);

    /* 4. Drive real UHID CREATE -> screen-off -> INPUT -> RELEASE_ALL -> INPUT -> FIFO EVICT over cfd */
    LumeScrcpyAdapter adapter;
    CHECK(lume_scrcpy_adapter_init(&adapter, 7u, "req-e2e", true, tcp_ctrl_sink, &cfd) == 0);
    CHECK(lume_scrcpy_adapter_handle_line(
              &adapter, "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-e2e\",\"action\":\"allow\"}") == 0);
    CHECK(lume_scrcpy_adapter_open_uhid(&adapter) == 0);
    CHECK(lume_scrcpy_adapter_set_display_power(&adapter, false) == 0);

    CHECK(lume_scrcpy_adapter_handle_line(
              &adapter, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":7,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":224,\"down\":true}") == 0);
    CHECK(lume_scrcpy_adapter_handle_line(
              &adapter, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":7,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":4,\"down\":true}") == 0);
    CHECK(lume_scrcpy_adapter_handle_line(
              &adapter, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":7,\"kind\":\"mouse_btn\",\"nx\":0,\"ny\":0,\"code\":0,\"down\":true}") == 0);
    CHECK(lume_scrcpy_adapter_handle_line(
              &adapter, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":7,\"kind\":\"pointer_rel\",\"nx\":500.0,\"ny\":-300.0,\"code\":0,\"down\":false}") == 0);
    CHECK(lume_scrcpy_adapter_handle_line(
              &adapter, "{\"v\":1,\"type\":\"input.release_all\",\"tile_id\":7}") == 0);

    /* Hold another key + button, then trigger FIFO eviction */
    CHECK(lume_scrcpy_adapter_handle_line(
              &adapter, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":7,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":6,\"down\":true}") == 0);
    CHECK(lume_scrcpy_adapter_handle_line(
              &adapter, "{\"v\":1,\"type\":\"input.event\",\"tile_id\":7,\"kind\":\"mouse_btn\",\"nx\":0,\"ny\":0,\"code\":1,\"down\":true}") == 0);
    CHECK(lume_scrcpy_adapter_handle_line(
              &adapter, "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":7,\"reason\":\"fifo_capacity\",\"replaced_by_tile_id\":9}") == 0);
    CHECK(adapter.state == LUME_SCRCPY_ADAPTER_EVICTED);

    close(cfd);
    close(vfd);
    close(lau1_fd);

    pthread_join(th_scrcpy, NULL);
    pthread_join(th_lau1, NULL);
    close(scrcpy_srv.listen_fd);
    close(lau1_rx.listen_fd);

    CHECK(lau1_rx.status == 0 && lau1_rx.frames_verified == 3);
    CHECK(scrcpy_srv.status == 0 && scrcpy_srv.ctrl_rx_len > 0u);
    verify_captured_uhid_wire_stream(scrcpy_srv.ctrl_rx, scrcpy_srv.ctrl_rx_len);

    printf("[PASS] test_e2e_loopback (video->LAU1 + KEY_REQUEST + UHID CREATE/INPUT/RELEASE_ALL/EVICT/DESTROY)\n");
    return 0;
}
