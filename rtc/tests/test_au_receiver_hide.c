/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * "Hidden clears reassembly" in the LAU1 receiver (src/au_receiver.c), built
 * with its test seam: a fragment that passed the visibility check just before
 * a hide (or a hide + wake) must not be stored and completed after the wake,
 * and the first AU after a wake is not held against pre-hide seqs.
 */

#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "lume_au_receiver.h"
#include "lume_rtc_wire.h" /* LUME_CODEC_* */

static int g_failures;

#define CHECK(expr)                                                                \
    do {                                                                           \
        if (!(expr)) {                                                             \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void sleep_us(uint64_t us) {
    struct timespec ts = {(time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L};
    nanosleep(&ts, NULL);
}

#include "wait_for.h"

#define TILE 5u
#define BIG 3000u  /* three 1200-byte fragments */
#define SMALL 600u /* one fragment */
#define FRAG 1200u

/* ---- sink ------------------------------------------------------------------------ */

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_sseq[16];
static size_t g_n;

static int sink(void* ctx, uint64_t seq, uint64_t ts, const uint8_t* au, size_t len) {
    (void)ctx;
    (void)seq;
    (void)ts;
    uint64_t s = 0;
    if (len >= sizeof s) {
        memcpy(&s, au, sizeof s);
    }
    pthread_mutex_lock(&g_mu);
    if (g_n < 16) {
        g_sseq[g_n++] = s;
    }
    pthread_mutex_unlock(&g_mu);
    return 0;
}

static size_t delivered(void) {
    pthread_mutex_lock(&g_mu);
    size_t n = g_n;
    pthread_mutex_unlock(&g_mu);
    return n;
}

/* ---- sender ---------------------------------------------------------------------- */

static int client(uint16_t port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (fd < 0 || inet_pton(AF_INET, "127.0.0.1", &a.sin_addr) != 1 || connect(fd, (struct sockaddr*)&a, sizeof a) != 0) {
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }
    return fd;
}

static void fill(uint8_t* b, size_t len, uint64_t sseq) {
    memset(b, (int)(sseq & 0xff), len);
    memcpy(b, &sseq, sizeof sseq);
}

static void send_frag(int fd, uint64_t sseq, size_t len, uint16_t idx) {
    uint8_t au[BIG], pkt[LUME_AU_MAX_DATAGRAM];
    fill(au, len, sseq);
    LumeAuHeader h;
    memset(&h, 0, sizeof h);
    h.type = LUME_AU_PKT_AU;
    h.codec = LUME_CODEC_H264;
    h.tile_id = TILE;
    h.stream_id = 1;
    h.seq = sseq;
    h.capture_ts_us = now_us();
    h.au_len = (uint32_t)len;
    h.frag_count = (uint16_t)((len + FRAG - 1) / FRAG);
    h.frag_size = h.frag_count > 1 ? FRAG : 0;
    h.frag_index = idx;
    lume_au_header_encode(&h, pkt);
    uint32_t n = lume_au_fragment_len(&h);
    memcpy(pkt + LUME_AU_HEADER_BYTES, au + (size_t)idx * FRAG, n);
    CHECK(send(fd, pkt, LUME_AU_HEADER_BYTES + n, 0) == (ssize_t)(LUME_AU_HEADER_BYTES + n));
}

/* ---- receiver -------------------------------------------------------------------- */

static LumeAuReceiver* open_rx(void) {
    pthread_mutex_lock(&g_mu);
    g_n = 0;
    pthread_mutex_unlock(&g_mu);
    LumeAuReceiverConfig c;
    memset(&c, 0, sizeof c);
    c.transport = LUME_AU_TRANSPORT_UDP;
    c.tile_id = TILE;
    c.codec = LUME_CODEC_H264;
    LumeAuReceiver* rx = NULL;
    CHECK(lume_au_receiver_create(&c, &rx) == 0);
    if (rx != NULL) {
        CHECK(lume_au_receiver_start(rx, sink, NULL) == 0);
    }
    return rx;
}

static uint64_t packets(LumeAuReceiver* rx) {
    LumeAuReceiverStats s;
    lume_au_receiver_get_stats(rx, &s);
    return s.packets;
}

static LumeAuPacingStats pacing(LumeAuReceiver* rx) {
    LumeAuPacingStats p;
    lume_au_receiver_get_pacing_stats(rx, &p);
    return p;
}

/* ---- the seam -------------------------------------------------------------------- */

extern void (*lume_au_receiver_test_hook)(LumeAuReceiver* rx, uint64_t seq);

static atomic_uint_fast64_t g_hook_seq; /* 0: disarmed */
static atomic_bool g_hook_wake, g_hook_fired;

/* In the receive thread, after the visibility check let seq through. */
static void hook(LumeAuReceiver* rx, uint64_t seq) {
    uint_fast64_t want = seq;
    if (seq == 0 || !atomic_compare_exchange_strong(&g_hook_seq, &want, 0)) {
        return;
    }
    lume_au_receiver_set_visibility(rx, LUME_TILE_HIDDEN);
    if (atomic_load(&g_hook_wake)) {
        lume_au_receiver_set_visibility(rx, LUME_TILE_FOCUS);
    }
    atomic_store(&g_hook_fired, true);
}

/* ---- tests ----------------------------------------------------------------------- */

/* A partial AU from before a hide is not finished after the wake, and the first
 * AU after the wake is delivered at once (no gap wait on the pre-hide seqs). */
static void test_wake_starts_fresh(void) {
    LumeAuReceiver* rx = open_rx();
    int fd = client(lume_au_receiver_port(rx));
    CHECK(fd >= 0);
    send_frag(fd, 1, SMALL, 0);
    WAIT_FOR(delivered() == 1);
    send_frag(fd, 3, BIG, 0); /* AU 3 begun while visible */
    WAIT_FOR(packets(rx) == 2);

    lume_au_receiver_set_visibility(rx, LUME_TILE_HIDDEN);
    lume_au_receiver_set_visibility(rx, LUME_TILE_FOCUS);
    uint64_t gaps = pacing(rx).expired_gaps;
    send_frag(fd, 9, SMALL, 0); /* the wake IRAP */
    WAIT_FOR(delivered() == 2);
    CHECK(pacing(rx).expired_gaps == gaps);
    send_frag(fd, 3, BIG, 1); /* the rest of the pre-hide AU: late now */
    send_frag(fd, 3, BIG, 2);
    WAIT_FOR(packets(rx) == 5);
    sleep_us(60000);
    CHECK(delivered() == 2 && g_sseq[0] == 1 && g_sseq[1] == 9);
    close(fd);
    lume_au_receiver_destroy(rx);
}

/* All three slots are busy, so the fragment that triggers the hide goes
 * through drain_udp(pressure) before it would be stored. */
static void test_hide_inside_window(bool wake_in_window) {
    LumeAuReceiver* rx = open_rx();
    int fd = client(lume_au_receiver_port(rx));
    CHECK(fd >= 0);
    send_frag(fd, 1, SMALL, 0);
    WAIT_FOR(delivered() == 1);
    for (uint64_t s = 3; s <= 5; ++s) {
        send_frag(fd, s, BIG, 0);
    }
    WAIT_FOR(packets(rx) == 4);

    uint64_t hidden = pacing(rx).packets_hidden;
    atomic_store(&g_hook_wake, wake_in_window);
    atomic_store(&g_hook_fired, false);
    atomic_store(&g_hook_seq, 6);
    send_frag(fd, 6, BIG, 0); /* passes the check, then the hide lands */
    WAIT_FOR(atomic_load(&g_hook_fired));
    WAIT_FOR(packets(rx) == 5);
    if (!wake_in_window) {
        lume_au_receiver_set_visibility(rx, LUME_TILE_FOCUS);
    }
    CHECK(pacing(rx).packets_hidden == hidden + 1); /* dropped as pre-hide */

    send_frag(fd, 6, BIG, 1); /* AU 6 can no longer complete */
    send_frag(fd, 6, BIG, 2);
    send_frag(fd, 10, SMALL, 0);
    WAIT_FOR(delivered() == 2);
    sleep_us(60000);
    CHECK(delivered() == 2 && g_sseq[0] == 1 && g_sseq[1] == 10);
    close(fd);
    lume_au_receiver_destroy(rx);
}

int main(void) {
    lume_au_receiver_test_hook = hook;
    test_wake_starts_fresh();
    test_hide_inside_window(false);
    test_hide_inside_window(true);
    if (g_failures != 0) {
        fprintf(stderr, "test_au_receiver_hide: %d check(s) failed\n", g_failures);
        return 1;
    }
    printf("test_au_receiver_hide: all checks passed\n");
    return 0;
}
