/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_scrcpy_gop_queue.h"
#include "lume_scrcpy_protocol.h"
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
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            abort();                                                                        \
        }                                                                                   \
    } while (0)

static void test_gop_overflow_and_latest_irap_jump(void) {
    LumeScrcpyLau1Bridge br;
    CHECK(lume_scrcpy_lau1_bridge_init(&br, 2u, 0x53435202u, LUME_SCRCPY_CODEC_H264) == 0);

    LumeLau1GopQueue q;
    CHECK(lume_lau1_gop_queue_init(&q, 4u, 4096u) == 0);

    const uint8_t sps1[] = {0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1E};
    const uint8_t sps2[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0, 0, 0, 1, 0x68, 0xEE};
    const uint8_t idr1[] = {0, 0, 0, 1, 0x65, 0x88, 0x01, 0x11};
    const uint8_t pfrm[] = {0, 0, 0, 1, 0x41, 0x9A, 0x02, 0x22};
    const uint8_t idr2[] = {0, 0, 0, 1, 0x65, 0x88, 0x09, 0x99};

    LumeScrcpyPacketHeader h_cfg1 = { .pts_us = 0u, .packet_size = (uint32_t)sizeof(sps1), .is_config = true, .is_key_frame = false };
    LumeScrcpyPacketHeader h_idr1 = { .pts_us = 1000u, .packet_size = (uint32_t)sizeof(idr1), .is_config = false, .is_key_frame = true };
    LumeScrcpyPacketHeader h_p    = { .pts_us = 2000u, .packet_size = (uint32_t)sizeof(pfrm), .is_config = false, .is_key_frame = false };
    LumeScrcpyPacketHeader h_cfg2 = { .pts_us = 0u, .packet_size = (uint32_t)sizeof(sps2), .is_config = true, .is_key_frame = false };
    LumeScrcpyPacketHeader h_idr2 = { .pts_us = 9000u, .packet_size = (uint32_t)sizeof(idr2), .is_config = false, .is_key_frame = true };

    /* Cache CONFIG 1 and fill 4-slot queue with IDR1 + 3 P-frames */
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &h_cfg1, sps1) == 0);
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &h_idr1, idr1) == 1);
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &h_p, pfrm) == 1);
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &h_p, pfrm) == 1);
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &h_p, pfrm) == 1);
    CHECK(q.count == 4u && !q.awaiting_irap);

    /* 5th frame (P-frame) overflows queue -> drops entire stale GOP, sets awaiting_irap=true */
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &h_p, pfrm) == 0);
    CHECK(q.count == 0u && q.total_bytes == 0u);
    CHECK(q.awaiting_irap == true);
    CHECK(q.gop_resets == 1u);
    CHECK(q.dropped_frames == 5u);

    /* Subsequent orphan P-frames are rejected immediately without growing queue */
    uint64_t seq_before = br.next_seq;
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &h_p, pfrm) == 0);
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &h_p, pfrm) == 0);
    CHECK(q.count == 0u && q.awaiting_irap == true);
    CHECK(br.next_seq == seq_before); /* orphan P-frames did not waste seqs */

    /* Fresh CONFIG arrives while awaiting_irap -> cached cleanly */
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &h_cfg2, sps2) == 0);
    CHECK(br.config_len == sizeof(sps2));

    /* Fresh IDR 2 arrives -> clears awaiting_irap and prepends updated CONFIG 2 */
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &h_idr2, idr2) == 1);
    CHECK(!q.awaiting_irap && q.count == 1u);
    const LumeLau1GopSlot *slot = &q.slots[q.head];
    CHECK(slot->is_irap);
    CHECK(slot->len == LUME_SCRCPY_LAU1_HEADER_SIZE + sizeof(sps2) + sizeof(idr2));
    CHECK(memcmp(slot->data, "LAU1", 4) == 0);
    CHECK(slot->data[7] == LUME_SCRCPY_LAU1_FLAG_IRAP);
    CHECK(memcmp(slot->data + LUME_SCRCPY_LAU1_HEADER_SIZE, sps2, sizeof(sps2)) == 0);
    CHECK(memcmp(slot->data + LUME_SCRCPY_LAU1_HEADER_SIZE + sizeof(sps2), idr2, sizeof(idr2)) == 0);

    lume_lau1_gop_queue_destroy(&q);
    CHECK(q.slots == NULL && q.count == 0u && q.total_bytes == 0u);
}

static void test_pause_preserves_partial_tcp_frame(void) {
    LumeLau1GopQueue q;
    const uint8_t frame[LUME_SCRCPY_LAU1_HEADER_SIZE + 1u] = {0};
    CHECK(lume_lau1_gop_queue_init(&q, 4u, 4096u) == 0);
    CHECK(lume_lau1_gop_queue_push(&q, frame, sizeof(frame), true, 1u) == 1);
    CHECK(lume_lau1_gop_queue_push(&q, frame, sizeof(frame), false, 2u) == 1);
    q.slots[q.head].sent_offset = 5u;
    lume_lau1_gop_queue_pause(&q);
    CHECK(q.count == 1u && q.slots[q.head].sent_offset == 5u);
    CHECK(q.total_bytes == sizeof(frame) && q.awaiting_irap);
    CHECK(lume_lau1_gop_queue_push(&q, frame, sizeof(frame), false, 3u) == 0);
    lume_lau1_gop_queue_destroy(&q);
    /* Null / destroyed guards must be safe no-ops matching other public functions. */
    lume_lau1_gop_queue_pause(NULL);
    lume_lau1_gop_queue_pause(&q);
}

static void test_sustained_overflow_bounded_memory(void) {
    LumeScrcpyLau1Bridge br;
    CHECK(lume_scrcpy_lau1_bridge_init(&br, 3u, 0xCAFE0001u, LUME_SCRCPY_CODEC_H264) == 0);

    LumeLau1GopQueue q;
    const size_t max_frames = 16u;
    const size_t max_bytes = 32u * 1024u;
    CHECK(lume_lau1_gop_queue_init(&q, max_frames, max_bytes) == 0);

    uint8_t sps[16] = {0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1E};
    uint8_t payload[2048];
    memset(payload, 0xAB, sizeof(payload));
    payload[0] = 0; payload[1] = 0; payload[2] = 0; payload[3] = 1;

    LumeScrcpyPacketHeader h_cfg = { .pts_us = 0u, .packet_size = sizeof(sps), .is_config = true, .is_key_frame = false };
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &h_cfg, sps) == 0);

    for (uint32_t i = 0u; i < 10000u; i++) {
        bool is_key = (i % 30u) == 0u;
        payload[4] = is_key ? 0x65u : 0x41u;
        LumeScrcpyPacketHeader hdr = {
            .pts_us = (uint64_t)i * 16667u,
            .packet_size = sizeof(payload),
            .is_config = false,
            .is_key_frame = is_key
        };
        int rc = lume_scrcpy_lau1_bridge_enqueue(&br, &q, &hdr, payload);
        CHECK(rc >= 0);
        CHECK(q.count <= max_frames);
        CHECK(q.total_bytes <= max_bytes);
    }

    CHECK(q.gop_resets > 0u);
    CHECK(q.dropped_frames > 0u);
    /* Oversize IRAP drop must arm awaiting_irap so dependent P-frames do not enqueue behind it. */
    uint8_t huge_irap[512];
    memset(huge_irap, 0x11, sizeof(huge_irap));
    LumeLau1GopQueue small_q;
    CHECK(lume_lau1_gop_queue_init(&small_q, 4u, 256u) == 0);
    CHECK(lume_lau1_gop_queue_push(&small_q, huge_irap, sizeof(huge_irap), true, 1u) == -EMSGSIZE);
    CHECK(small_q.awaiting_irap == true);
    CHECK(lume_lau1_gop_queue_push(&small_q, huge_irap, 64u, false, 2u) == 0);
    CHECK(lume_lau1_gop_queue_is_empty(&small_q));
    lume_lau1_gop_queue_destroy(&small_q);

    lume_lau1_gop_queue_destroy(&q);
}

static void test_nonblock_split_key_request(void) {
    int sv[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(lume_scrcpy_socket_set_nonblock(sv[0], true) == 0);

    LumeScrcpyLau1Bridge br;
    CHECK(lume_scrcpy_lau1_bridge_init(&br, 7u, 0x00112233u, LUME_SCRCPY_CODEC_H264) == 0);

    uint8_t kpkt[LUME_SCRCPY_LAU1_KEY_REQUEST_SIZE];
    memset(kpkt, 0, sizeof(kpkt));
    memcpy(kpkt, "LAU1", 4u);
    kpkt[4] = 1u;
    kpkt[5] = 2u; /* LUME_AU_PKT_KEY_REQUEST */
    lume_scrcpy_put_be32(kpkt + 8, 7u);
    lume_scrcpy_put_be32(kpkt + 12, 0x00112233u);
    lume_scrcpy_put_be64(kpkt + 16, 42u);
    lume_scrcpy_put_be32(kpkt + 32, 8u);
    lume_scrcpy_put_be16(kpkt + 38, 1u);
    lume_scrcpy_put_be32(kpkt + 44, 3u);
    lume_scrcpy_put_be32(kpkt + 48, 2u);

    LumeScrcpyLau1KeyRequest out;
    /* Spurious poll with no bytes available must return 0, not -EAGAIN. */
    CHECK(lume_scrcpy_lau1_try_read_key_request(&br, sv[0], &out) == 0);

    /* Split 52-byte KEY_REQUEST into 20 + 32 bytes across two non-blocking reads. */
    CHECK(send(sv[1], kpkt, 20u, 0) == 20);
    CHECK(lume_scrcpy_lau1_try_read_key_request(&br, sv[0], &out) == 0);
    CHECK(br.key_req_rx_used == 20u);

    CHECK(send(sv[1], kpkt + 20u, sizeof(kpkt) - 20u, 0) == (ssize_t)(sizeof(kpkt) - 20u));
    CHECK(lume_scrcpy_lau1_try_read_key_request(&br, sv[0], &out) == 1);
    CHECK(br.key_req_rx_used == 0u);
    CHECK(br.key_requests_rx == 1u);
    CHECK(out.tile_id == 7u && out.stream_id == 0x00112233u && out.last_seq == 42u);
    CHECK(out.reason == 3u && out.attempt == 2u);

    close(sv[0]);
    close(sv[1]);
}

typedef struct BackpressureServer {
    int listen_fd;
    uint16_t port;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool start_draining;
    int valid_frames_rx;
    int irap_frames_rx;
    uint64_t last_pts_us;
} BackpressureServer;

static void *backpressure_rx_thread(void *arg) {
    BackpressureServer *srv = (BackpressureServer *)arg;
    int fd = accept(srv->listen_fd, NULL, NULL);
    CHECK(fd >= 0);

    int rcvbuf = 16384;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    /* Stay paused until sender confirms EAGAIN backpressure and enqueues fresh IDR. */
    pthread_mutex_lock(&srv->mu);
    while (!srv->start_draining) {
        pthread_cond_wait(&srv->cv, &srv->mu);
    }
    pthread_mutex_unlock(&srv->mu);

    uint8_t *body = (uint8_t *)malloc(LUME_SCRCPY_MAX_PACKET_SIZE);
    CHECK(body != NULL);

    for (;;) {
        uint8_t hdr[LUME_SCRCPY_LAU1_HEADER_SIZE];
        int rc = lume_scrcpy_read_exact(fd, hdr, sizeof(hdr));
        if (rc != 0) {
            break;
        }
        CHECK(memcmp(hdr, "LAU1", 4) == 0);
        CHECK(hdr[4] == LUME_SCRCPY_LAU1_VERSION);
        CHECK(hdr[5] == LUME_SCRCPY_LAU1_TYPE_AU);
        CHECK(hdr[6] == LUME_SCRCPY_LAU1_CODEC_H264);
        uint32_t au_len = lume_scrcpy_get_be32(hdr + 32);
        CHECK(au_len > 0u && au_len <= LUME_SCRCPY_MAX_PACKET_SIZE);
        CHECK(lume_scrcpy_read_exact(fd, body, au_len) == 0);
        srv->valid_frames_rx++;
        if ((hdr[7] & LUME_SCRCPY_LAU1_FLAG_IRAP) != 0u) {
            srv->irap_frames_rx++;
        }
        srv->last_pts_us = lume_scrcpy_get_be64(hdr + 24);
    }

    free(body);
    close(fd);
    return NULL;
}

static void test_tcp_loopback_backpressure_nonblocking(void) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    int one = 1;
    CHECK(setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    CHECK(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    addr.sin_port = 0;
    CHECK(bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    CHECK(listen(lfd, 4) == 0);

    socklen_t alen = (socklen_t)sizeof(addr);
    CHECK(getsockname(lfd, (struct sockaddr *)&addr, &alen) == 0);

    BackpressureServer srv;
    memset(&srv, 0, sizeof(srv));
    srv.listen_fd = lfd;
    srv.port = ntohs(addr.sin_port);
    CHECK(pthread_mutex_init(&srv.mu, NULL) == 0);
    CHECK(pthread_cond_init(&srv.cv, NULL) == 0);

    pthread_t th;
    CHECK(pthread_create(&th, NULL, backpressure_rx_thread, &srv) == 0);

    int fd = -1;
    CHECK(lume_scrcpy_tcp_connect("127.0.0.1", srv.port, 3000u, &fd) == 0);
    int sndbuf = 16384;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    lume_scrcpy_socket_clear_timeouts(fd);
    CHECK(lume_scrcpy_socket_set_nonblock(fd, true) == 0);

    LumeScrcpyLau1Bridge br;
    CHECK(lume_scrcpy_lau1_bridge_init(&br, 4u, 0x10203040u, LUME_SCRCPY_CODEC_H264) == 0);

    LumeLau1GopQueue q;
    CHECK(lume_lau1_gop_queue_init(&q, 16u, 512u * 1024u) == 0);

    const uint8_t sps[] = {0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1E};
    LumeScrcpyPacketHeader h_cfg = { .pts_us = 0u, .packet_size = sizeof(sps), .is_config = true, .is_key_frame = false };
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &h_cfg, sps) == 0);

    /* Pump 64 KiB frames until TCP kernel buffers fill and non-blocking flush triggers EAGAIN */
    uint8_t *chunk = (uint8_t *)malloc(64u * 1024u);
    CHECK(chunk != NULL);
    memset(chunk, 0x55, 64u * 1024u);
    chunk[0] = 0; chunk[1] = 0; chunk[2] = 0; chunk[3] = 1;

    for (uint32_t i = 0u; i < 400u && q.eagain_events == 0u; i++) {
        bool is_key = (i == 0u);
        chunk[4] = is_key ? 0x65u : 0x41u;
        LumeScrcpyPacketHeader hdr = {
            .pts_us = (uint64_t)(i + 1u) * 1000u,
            .packet_size = 64u * 1024u,
            .is_config = false,
            .is_key_frame = is_key
        };
        CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &hdr, chunk) >= 0);
        CHECK(lume_lau1_gop_queue_flush_nb(&q, fd, LUME_LAU1_SOCK_TCP) == 0);
    }
    CHECK(q.eagain_events > 0u);

    /* Pump stale P-frames under congestion, then a final fresh IDR (PTS=999999) */
    for (uint32_t i = 0u; i < 20u; i++) {
        chunk[4] = 0x41u;
        LumeScrcpyPacketHeader hp = { .pts_us = 500000u + i, .packet_size = 64u * 1024u, .is_config = false, .is_key_frame = false };
        CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &hp, chunk) >= 0);
    }
    CHECK(q.dropped_frames > 0u);

    /* Unpause peer receiver and flush remaining in-flight head + fresh final IDR */
    pthread_mutex_lock(&srv.mu);
    srv.start_draining = true;
    pthread_cond_signal(&srv.cv);
    pthread_mutex_unlock(&srv.mu);

    /* Flush any partial head first so fresh IDR definitely fits and sends cleanly */
    uint64_t deadline = lume_scrcpy_monotonic_ms() + 3000u;
    while (!lume_lau1_gop_queue_is_empty(&q) && lume_scrcpy_monotonic_ms() < deadline) {
        CHECK(lume_lau1_gop_queue_flush_nb(&q, fd, LUME_LAU1_SOCK_TCP) == 0);
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 2000000L };
        nanosleep(&ts, NULL);
    }

    const uint8_t final_idr[] = {0, 0, 0, 1, 0x65, 0x88, 0x77, 0x66};
    LumeScrcpyPacketHeader h_final = {
        .pts_us = 999999u,
        .packet_size = sizeof(final_idr),
        .is_config = false,
        .is_key_frame = true
    };
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &h_final, final_idr) == 1);
    while (!lume_lau1_gop_queue_is_empty(&q) && lume_scrcpy_monotonic_ms() < deadline) {
        CHECK(lume_lau1_gop_queue_flush_nb(&q, fd, LUME_LAU1_SOCK_TCP) == 0);
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 2000000L };
        nanosleep(&ts, NULL);
    }
    CHECK(lume_lau1_gop_queue_is_empty(&q));

    close(fd);
    pthread_join(th, NULL);
    close(lfd);
    pthread_cond_destroy(&srv.cv);
    pthread_mutex_destroy(&srv.mu);
    free(chunk);
    lume_lau1_gop_queue_destroy(&q);

    /* Receiver verified every single LAU1 frame header stayed synchronized & got final IDR */
    CHECK(srv.valid_frames_rx >= 2);
    CHECK(srv.irap_frames_rx >= 2);
    CHECK(srv.last_pts_us == 999999u);
}

static void test_unix_seqpacket_support(void) {
#if defined(__linux__) && defined(SOCK_SEQPACKET)
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    const char *tmp = getenv("TMPDIR");
    char sock_dir[sizeof(addr.sun_path) - 2u];
    int pn = snprintf(sock_dir, sizeof(sock_dir), "%s/lume-seqpkt-XXXXXX", tmp && *tmp ? tmp : ".");
    CHECK(pn > 0 && (size_t)pn < sizeof(sock_dir));
    CHECK(mkdtemp(sock_dir) != NULL);
    (void)snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/s", sock_dir);

    int lfd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    CHECK(lfd >= 0);
    CHECK(bind(lfd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) == 0);
    CHECK(listen(lfd, 2) == 0);

    int cfd = -1;
    CHECK(lume_scrcpy_unix_seqpacket_connect(addr.sun_path, &cfd) == 0);
    int sfd = accept(lfd, NULL, NULL);
    CHECK(sfd >= 0);

    LumeScrcpyLau1Bridge br;
    CHECK(lume_scrcpy_lau1_bridge_init(&br, 8u, 0x00AABBCCu, LUME_SCRCPY_CODEC_H264) == 0);
    LumeLau1GopQueue q;
    CHECK(lume_lau1_gop_queue_init(&q, 8u, 64u * 1024u) == 0);

    const uint8_t idr[] = {0, 0, 0, 1, 0x65, 0x88, 0x01};
    LumeScrcpyPacketHeader hdr = { .pts_us = 4242u, .packet_size = sizeof(idr), .is_config = false, .is_key_frame = true };
    CHECK(lume_scrcpy_lau1_bridge_enqueue(&br, &q, &hdr, idr) == 1);
    CHECK(lume_lau1_gop_queue_flush_nb(&q, cfd, LUME_LAU1_SOCK_UNIX_SEQPACKET) == 0);
    CHECK(lume_lau1_gop_queue_is_empty(&q) && q.flushed_frames == 1u);

    uint8_t rx_pkt[128];
    ssize_t got = recv(sfd, rx_pkt, sizeof(rx_pkt), 0);
    CHECK(got == (ssize_t)(LUME_SCRCPY_LAU1_HEADER_SIZE + sizeof(idr)));
    CHECK(memcmp(rx_pkt, "LAU1", 4) == 0);
    CHECK(lume_scrcpy_get_be32(rx_pkt + 8) == 8u);

    lume_lau1_gop_queue_destroy(&q);
    close(sfd);
    close(cfd);
    close(lfd);
    CHECK(unlink(addr.sun_path) == 0);
    CHECK(rmdir(sock_dir) == 0);
#else
    /* Non-Linux host (e.g. macOS): SOCK_SEQPACKET cleanly reports unsupported without crashing */
    int cfd = -1;
    int rc = lume_scrcpy_unix_seqpacket_connect("lume-scrcpy-nonexistent.sock", &cfd);
    CHECK(rc < 0 && cfd == -1);
#endif
}

int main(void) {
    test_gop_overflow_and_latest_irap_jump();
    test_pause_preserves_partial_tcp_frame();
    test_nonblock_split_key_request();
    test_sustained_overflow_bounded_memory();
    test_tcp_loopback_backpressure_nonblocking();
    test_unix_seqpacket_support();
    puts("[PASS] test_gop_queue");
    return 0;
}
