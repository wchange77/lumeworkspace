/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * LAU1 AU receiver over real loopback sockets: header codec, UDP reassembly
 * (reordered fragments, duplicates, loss, late AUs), rejections (oversize,
 * malformed, other tile/codec), TCP framing, stream restarts and key-frame
 * requests back to the sender. Then the whole bring-up path: UDP -> receiver
 * -> LumeRtcTile -> decode ingress -> backend_mediacodec on the fake NDK ->
 * AHardwareBuffer frames, with key-frame requests reaching the sender.
 */

#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "fake_ndk.h"
#include "lume_au_receiver.h"
#include "lume_rtc_android.h"
#include "lume_rtc_wire.h"
#include "wait_for.h"

static int g_failures;

#define CHECK(expr)                                                                \
    do {                                                                           \
        if (!(expr)) {                                                             \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

#define TILE 7u

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void sleep_us(uint64_t us) {
    struct timespec ts = {(time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L};
    nanosleep(&ts, NULL);
}

/* ---- synthetic AUs: valid NAL headers, then the sender seq and a pattern ---- */

#define MAX_TEST_AU 8192u
#define SEQ_BYTES 10 /* 7 bits each: the whole 64-bit sender seq */

static const uint8_t k_key_prefix[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0xAC, 0, 0, 0, 1, 0x68, 0xEE, 0x3C,
                                       0x80, 0, 0, 0, 1, 0x65, 0x88};
static const uint8_t k_p_prefix[] = {0, 0, 0, 1, 0x41, 0x9A};

/* No zero bytes after the prefix, so no stray start codes. */
static size_t fill_au(uint8_t* b, size_t len, uint64_t sseq, bool key) {
    size_t n = key ? sizeof k_key_prefix : sizeof k_p_prefix;
    memcpy(b, key ? k_key_prefix : k_p_prefix, n);
    for (int i = 0; i < SEQ_BYTES; ++i) {
        b[n + (size_t)i] = (uint8_t)(0x80u | ((sseq >> (7 * i)) & 0x7Fu));
    }
    for (size_t i = n + SEQ_BYTES; i < len; ++i) {
        b[i] = (uint8_t)(0x80u | ((sseq * 7u + i) & 0x7Fu));
    }
    return len;
}

/* Recovers the sender seq; false if the bytes are not what fill_au wrote. */
static bool parse_au(const uint8_t* b, size_t len, uint64_t* sseq) {
    if (len < sizeof k_key_prefix + SEQ_BYTES) {
        return false;
    }
    bool key = b[4] == 0x67;
    size_t n = key ? sizeof k_key_prefix : sizeof k_p_prefix;
    if (memcmp(b, key ? k_key_prefix : k_p_prefix, n) != 0) {
        return false;
    }
    uint64_t s = 0;
    for (int i = 0; i < SEQ_BYTES; ++i) {
        s |= (uint64_t)(b[n + (size_t)i] & 0x7Fu) << (7 * i);
    }
    for (size_t i = n + SEQ_BYTES; i < len; ++i) {
        if (b[i] != (uint8_t)(0x80u | ((s * 7u + i) & 0x7Fu))) {
            return false;
        }
    }
    *sseq = s;
    return true;
}

/* ---- recording sink ---------------------------------------------------------- */

typedef struct Rec {
    pthread_mutex_t mu;
    uint64_t seq[64];  /* delivered seq */
    uint64_t sseq[64]; /* sender seq found in the payload */
    size_t len[64];
    size_t n;
    uint64_t bad;
} Rec;

static int rec_sink(void* ctx, uint64_t seq, uint64_t ts, const uint8_t* au, size_t len) {
    Rec* r = ctx;
    uint64_t s = 0;
    bool ok = parse_au(au, len, &s) && ts != 0 && ts <= now_us();
    pthread_mutex_lock(&r->mu);
    if (!ok || r->n == 64) {
        r->bad++;
    } else {
        r->seq[r->n] = seq;
        r->sseq[r->n] = s;
        r->len[r->n] = len;
        r->n++;
    }
    pthread_mutex_unlock(&r->mu);
    return 0;
}

static size_t rec_count(Rec* r) {
    pthread_mutex_lock(&r->mu);
    size_t n = r->n;
    pthread_mutex_unlock(&r->mu);
    return n;
}

static LumeAuReceiverStats rx_stats(LumeAuReceiver* rx) {
    LumeAuReceiverStats s;
    lume_au_receiver_get_stats(rx, &s);
    return s;
}

/* ---- sender side --------------------------------------------------------------- */

static int client(int type, uint16_t port) {
    int fd = socket(AF_INET, type, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (fd < 0 || inet_pton(AF_INET, "127.0.0.1", &a.sin_addr) != 1 ||
        connect(fd, (struct sockaddr*)&a, sizeof a) != 0) {
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }
    return fd;
}

static LumeAuHeader hdr(uint32_t tile, uint32_t codec, uint32_t stream, uint64_t sseq) {
    LumeAuHeader h;
    memset(&h, 0, sizeof h);
    h.type = LUME_AU_PKT_AU;
    h.codec = (uint8_t)codec;
    h.tile_id = tile;
    h.stream_id = stream;
    h.seq = sseq;
    h.capture_ts_us = now_us();
    return h;
}

static int send_au(int fd, LumeAuTransport t, uint32_t stream, uint64_t sseq, size_t len, bool key) {
    static uint8_t au[MAX_TEST_AU];
    fill_au(au, len, sseq, key);
    LumeAuHeader h = hdr(TILE, LUME_CODEC_H264, stream, sseq);
    h.flags = key ? LUME_AU_FLAG_KEY : 0;
    return lume_au_send(fd, t, &h, au, len, 1200);
}

/* One UDP fragment of an AU (fill_au content), sent on its own. */
static void send_frag(int fd, uint32_t stream, uint64_t sseq, size_t len, uint16_t frag_size, uint16_t idx) {
    static uint8_t au[MAX_TEST_AU];
    uint8_t pkt[LUME_AU_MAX_DATAGRAM];
    fill_au(au, len, sseq, false);
    LumeAuHeader h = hdr(TILE, LUME_CODEC_H264, stream, sseq);
    h.au_len = (uint32_t)len;
    h.frag_count = (uint16_t)((len + frag_size - 1) / frag_size);
    h.frag_size = h.frag_count > 1 ? frag_size : 0;
    h.frag_index = idx;
    lume_au_header_encode(&h, pkt);
    uint32_t n = lume_au_fragment_len(&h);
    memcpy(pkt + LUME_AU_HEADER_BYTES, au + (size_t)idx * frag_size, n);
    CHECK(send(fd, pkt, LUME_AU_HEADER_BYTES + n, 0) == (ssize_t)(LUME_AU_HEADER_BYTES + n));
}

static bool read_exact(int fd, uint8_t* p, size_t len, uint64_t end) {
    while (len > 0 && now_us() < end) {
        struct pollfd pf = {fd, POLLIN, 0};
        if (poll(&pf, 1, 10) <= 0) {
            continue;
        }
        ssize_t n = recv(fd, p, len, 0);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return len == 0;
}

/* Waits for a key-frame request with this reason (0 = any), skipping others. */
static bool recv_key_request(int fd, bool tcp, uint32_t reason, LumeAuKeyRequest* out) {
    uint64_t end = now_us() + WAIT_US;
    while (now_us() < end) {
        uint8_t buf[128];
        size_t n = LUME_AU_HEADER_BYTES + 8;
        if (tcp) {
            if (!read_exact(fd, buf, n, end)) {
                return false;
            }
        } else {
            struct pollfd pf = {fd, POLLIN, 0};
            if (poll(&pf, 1, 10) <= 0) {
                continue;
            }
            ssize_t r = recv(fd, buf, sizeof buf, 0);
            if (r <= 0) {
                continue;
            }
            n = (size_t)r;
        }
        if (lume_au_parse_key_request(buf, n, out) == 0 && (reason == 0 || out->reason == reason)) {
            return true;
        }
    }
    return false;
}

/* ---- tests ------------------------------------------------------------------------- */

static void test_header(void) {
    LumeAuHeader h = hdr(TILE, LUME_CODEC_H265, 0xA5A5A5A5u, 0x0102030405060708ull), d;
    h.flags = LUME_AU_FLAG_KEY;
    h.capture_ts_us = 0x1122334455667788ull;
    h.au_len = 250;
    h.frag_count = 3;
    h.frag_size = 100;
    h.frag_index = 2;
    uint8_t b[LUME_AU_HEADER_BYTES];
    lume_au_header_encode(&h, b);
    CHECK(b[0] == 'L' && b[1] == 'A' && b[2] == 'U' && b[3] == '1');
    CHECK(lume_au_header_decode(b, sizeof b, &d) == 0);
    CHECK(d.type == h.type && d.codec == h.codec && d.flags == h.flags && d.tile_id == h.tile_id &&
          d.stream_id == h.stream_id && d.seq == h.seq && d.capture_ts_us == h.capture_ts_us &&
          d.au_len == h.au_len && d.frag_index == h.frag_index && d.frag_count == h.frag_count &&
          d.frag_size == h.frag_size);
    CHECK(lume_au_fragment_len(&d) == 50);
    CHECK(lume_au_header_decode(b, sizeof b - 1, &d) == -EBADMSG); /* short */

    uint8_t bad[LUME_AU_HEADER_BYTES];
    memcpy(bad, b, sizeof b);
    bad[0] ^= 1; /* magic */
    CHECK(lume_au_header_decode(bad, sizeof bad, &d) == -EBADMSG);
    memcpy(bad, b, sizeof b);
    bad[4] = 2; /* version */
    CHECK(lume_au_header_decode(bad, sizeof bad, &d) == -EBADMSG);
    memcpy(bad, b, sizeof b);
    bad[43] = 1; /* reserved */
    CHECK(lume_au_header_decode(bad, sizeof bad, &d) == -EBADMSG);

    /* Geometry: fragments must tile [0, au_len) exactly. */
    const struct {
        uint32_t len;
        uint16_t count, size, index;
        bool ok;
    } g[] = {
        {300, 3, 100, 0, true},  {201, 3, 100, 2, true},  {200, 3, 100, 0, false}, /* last fragment empty */
        {301, 3, 100, 0, false}, {50, 1, 0, 0, true},     {50, 1, 64, 0, false},   /* single: size must be 0 */
        {300, 3, 100, 3, false}, {0, 1, 0, 0, false},     {300, 0, 100, 0, false}, {300, 3, 0, 0, false},
    };
    for (size_t i = 0; i < sizeof g / sizeof g[0]; ++i) {
        LumeAuHeader x = h;
        x.au_len = g[i].len;
        x.frag_count = g[i].count;
        x.frag_size = g[i].size;
        x.frag_index = g[i].index;
        lume_au_header_encode(&x, bad);
        bool ok = lume_au_header_decode(bad, sizeof bad, &d) == 0;
        if (ok != g[i].ok) {
            fprintf(stderr, "geometry case %zu\n", i);
        }
        CHECK(ok == g[i].ok);
    }
    LumeAuHeader x = h;
    x.codec = 3;
    lume_au_header_encode(&x, bad);
    CHECK(lume_au_header_decode(bad, sizeof bad, &d) == -EBADMSG);
    x = h;
    x.type = 9;
    lume_au_header_encode(&x, bad);
    CHECK(lume_au_header_decode(bad, sizeof bad, &d) == -EBADMSG);
    x = h;
    x.flags = LUME_AU_FLAG_KEY | 0x02; /* reserved bit */
    lume_au_header_encode(&x, bad);
    CHECK(lume_au_header_decode(bad, sizeof bad, &d) == -EBADMSG);
}

static LumeAuReceiver* open_rx(LumeAuTransport t, uint32_t max_au, Rec* rec) {
    memset(rec, 0, sizeof *rec);
    pthread_mutex_init(&rec->mu, NULL);
    LumeAuReceiverConfig c;
    memset(&c, 0, sizeof c);
    c.transport = t;
    c.tile_id = TILE;
    c.codec = LUME_CODEC_H264;
    c.max_au = max_au;
    LumeAuReceiver* rx = NULL;
    CHECK(lume_au_receiver_create(&c, &rx) == 0);
    CHECK(rx != NULL && lume_au_receiver_port(rx) != 0);
    if (rx != NULL) {
        CHECK(lume_au_receiver_start(rx, rec_sink, rec) == 0);
        CHECK(lume_au_receiver_start(rx, rec_sink, rec) == -EALREADY);
    }
    return rx;
}

static void close_rx(LumeAuReceiver* rx, Rec* rec) {
    lume_au_receiver_destroy(rx);
    pthread_mutex_destroy(&rec->mu);
}

/* Reordered and duplicated fragments, a lost fragment, a late AU. */
static void test_udp_reassembly(void) {
    Rec rec;
    LumeAuReceiver* rx = open_rx(LUME_AU_TRANSPORT_UDP, 0, &rec);
    int fd = client(SOCK_DGRAM, lume_au_receiver_port(rx));
    CHECK(fd >= 0);

    const uint16_t order[] = {4, 2, 0, 2, 3, 1}; /* AU 1: 5000 bytes = 5 fragments, one duplicated */
    for (size_t i = 0; i < sizeof order / sizeof order[0]; ++i) {
        send_frag(fd, 1, 1, 5000, 1200, order[i]);
    }
    CHECK(send_au(fd, LUME_AU_TRANSPORT_UDP, 1, 2, 600, false) == 0);
    WAIT_FOR(rec_count(&rec) == 2);

    send_frag(fd, 1, 3, 3000, 1200, 0); /* AU 3 loses fragment 1 ... */
    send_frag(fd, 1, 3, 3000, 1200, 2);
    CHECK(send_au(fd, LUME_AU_TRANSPORT_UDP, 1, 4, 600, false) == 0); /* ... and is overtaken by AU 4 */
    WAIT_FOR(rec_count(&rec) == 3);
    send_frag(fd, 1, 3, 3000, 1200, 1); /* the missing fragment, too late */

    CHECK(send_au(fd, LUME_AU_TRANSPORT_UDP, 1, 6, 600, false) == 0); /* out of order: 6 before 5 */
    WAIT_FOR(rec_count(&rec) == 4);
    CHECK(send_au(fd, LUME_AU_TRANSPORT_UDP, 1, 5, 600, false) == 0);
    CHECK(send_au(fd, LUME_AU_TRANSPORT_UDP, 1, 7, 2500, false) == 0); /* healthy afterwards */
    WAIT_FOR(rec_count(&rec) == 5);

    const uint64_t want[] = {1, 2, 4, 6, 7};
    const size_t want_len[] = {5000, 600, 600, 600, 2500};
    CHECK(rec.n == 5 && rec.bad == 0);
    for (size_t i = 0; i < rec.n && i < 5; ++i) {
        /* Dense numbering: +1 per AU, +2 across a gap (3 lost, 5 late), so
         * here it equals the sender's seq. */
        CHECK(rec.seq[i] == want[i] && rec.sseq[i] == want[i] && rec.len[i] == want_len[i]);
    }
    LumeAuReceiverStats s = rx_stats(rx);
    CHECK(s.aus_delivered == 5 && s.aus_sink_refused == 0);
    CHECK(s.duplicate_packets == 1);
    CHECK(s.aus_incomplete == 1); /* AU 3 */
    CHECK(s.late_packets == 2);   /* AU 3's last fragment, AU 5 */
    CHECK(s.rejected_malformed == 0 && s.rejected_oversize == 0 && s.rejected_mismatch == 0);
    CHECK(s.streams == 1);
    close(fd);
    close_rx(rx, &rec);
}

static void send_raw(int fd, const void* p, size_t n) {
    CHECK(send(fd, p, n, 0) == (ssize_t)n);
}

static void test_udp_rejections(void) {
    Rec rec;
    LumeAuReceiver* rx = open_rx(LUME_AU_TRANSPORT_UDP, 4096, &rec);
    int fd = client(SOCK_DGRAM, lume_au_receiver_port(rx));
    CHECK(fd >= 0);
    uint8_t pkt[2048];
    memset(pkt, 0x55, sizeof pkt);

    /* Oversize: a datagram beyond LUME_AU_MAX_DATAGRAM, and an AU beyond max_au. */
    LumeAuHeader h = hdr(TILE, LUME_CODEC_H264, 1, 1);
    h.au_len = 1000;
    h.frag_count = 1;
    lume_au_header_encode(&h, pkt);
    send_raw(fd, pkt, LUME_AU_MAX_DATAGRAM + 1);
    h.au_len = 5000;
    h.frag_count = 5;
    h.frag_size = 1200;
    lume_au_header_encode(&h, pkt);
    send_raw(fd, pkt, LUME_AU_HEADER_BYTES + 1200);

    /* Mismatch: another tile, another codec. */
    h = hdr(TILE + 1, LUME_CODEC_H264, 1, 1);
    h.au_len = 100;
    h.frag_count = 1;
    lume_au_header_encode(&h, pkt);
    send_raw(fd, pkt, LUME_AU_HEADER_BYTES + 100);
    h = hdr(TILE, LUME_CODEC_H265, 1, 1);
    h.au_len = 100;
    h.frag_count = 1;
    lume_au_header_encode(&h, pkt);
    send_raw(fd, pkt, LUME_AU_HEADER_BYTES + 100);

    /* Malformed: garbage, a short packet, payload length != fragment length,
     * a key-frame request sent the wrong way, and fragments of one AU that
     * disagree on its geometry. */
    uint8_t junk[64];
    memset(junk, 0xEE, sizeof junk);
    send_raw(fd, junk, sizeof junk);
    send_raw(fd, junk, 10);
    h = hdr(TILE, LUME_CODEC_H264, 1, 1);
    h.au_len = 100;
    h.frag_count = 1;
    lume_au_header_encode(&h, pkt);
    send_raw(fd, pkt, LUME_AU_HEADER_BYTES + 99);
    LumeAuHeader kr = hdr(TILE, 0, 1, 1);
    kr.type = LUME_AU_PKT_KEY_REQUEST;
    kr.au_len = 8;
    kr.frag_count = 1;
    lume_au_header_encode(&kr, pkt);
    send_raw(fd, pkt, LUME_AU_HEADER_BYTES + 8);
    send_frag(fd, 1, 2, 3000, 1200, 0);
    send_frag(fd, 1, 2, 3000, 1000, 1); /* same seq, other geometry */

    CHECK(send_au(fd, LUME_AU_TRANSPORT_UDP, 1, 3, 4096, false) == 0); /* exactly max_au: accepted */
    WAIT_FOR(rec_count(&rec) == 1);
    LumeAuReceiverStats s = rx_stats(rx);
    /* The first AU delivered is 1, whatever its sender seq. */
    CHECK(rec.n == 1 && rec.bad == 0 && rec.sseq[0] == 3 && rec.seq[0] == 1 && rec.len[0] == 4096);
    CHECK(s.rejected_oversize == 2);
    CHECK(s.rejected_mismatch == 2);
    CHECK(s.rejected_malformed == 5);
    CHECK(s.aus_delivered == 1);
    close(fd);
    close_rx(rx, &rec);

    /* The port is taken while a receiver holds it. */
    LumeAuReceiverConfig c;
    memset(&c, 0, sizeof c);
    c.transport = LUME_AU_TRANSPORT_UDP;
    c.codec = LUME_CODEC_H264;
    LumeAuReceiver *a = NULL, *b = NULL;
    CHECK(lume_au_receiver_create(&c, &a) == 0);
    c.port = lume_au_receiver_port(a);
    CHECK(lume_au_receiver_create(&c, &b) == -EADDRINUSE && b == NULL);
    lume_au_receiver_destroy(a);
    c.codec = 0;
    CHECK(lume_au_receiver_create(&c, &b) == -EINVAL);
    c.codec = LUME_CODEC_H264;
    c.max_au = LUME_AU_LIMIT_MAX_AU + 1;
    CHECK(lume_au_receiver_create(&c, &b) == -EINVAL);
    c.max_au = 0;
    c.bind_addr = "not-an-address";
    CHECK(lume_au_receiver_create(&c, &b) == -EINVAL);
}

static bool nothing_arrives(int fd, int ms) {
    struct pollfd pf = {fd, POLLIN, 0};
    return poll(&pf, 1, ms) == 0;
}

/* Sender seqs that jump or wrap never reach the sink; a stray packet of
 * another stream neither mutes the live one nor takes its key-frame requests;
 * a restarted sender takes over once the old stream is silent. */
static void test_udp_seq_and_streams(void) {
    Rec rec;
    LumeAuReceiver* rx = open_rx(LUME_AU_TRANSPORT_UDP, 0, &rec);
    uint16_t port = lume_au_receiver_port(rx);
    int live = client(SOCK_DGRAM, port), stray = client(SOCK_DGRAM, port);
    CHECK(live >= 0 && stray >= 0);

    for (uint64_t q = 1; q <= 3; ++q) {
        CHECK(send_au(live, LUME_AU_TRANSPORT_UDP, 1, q, 600, q == 1) == 0);
    }
    WAIT_FOR(rec_count(&rec) == 3);

    /* Stray packets of another stream from another socket, a whole AU and a
     * fragment, are the last thing received before a key-frame request. */
    CHECK(send_au(stray, LUME_AU_TRANSPORT_UDP, 99, 7, 600, true) == 0);
    send_frag(stray, 99, 8, 3000, 1200, 0);
    WAIT_FOR(rx_stats(rx).rejected_mismatch == 2);
    lume_au_receiver_request_idr(rx, TILE, LUME_QOS_IDR_GAP, 1);
    LumeAuKeyRequest kr;
    CHECK(recv_key_request(live, false, LUME_QOS_IDR_GAP, &kr)); /* to the live sender ... */
    CHECK(kr.stream_id == 1 && kr.last_seq == 3);
    CHECK(nothing_arrives(stray, 50)); /* ... not to the stray one */
    CHECK(send_au(live, LUME_AU_TRANSPORT_UDP, 1, 4, 600, false) == 0); /* the live stream goes on */
    WAIT_FOR(rec_count(&rec) == 4);

    /* Jumps to 2^55 and to the top of the range, then a wrap to 0. */
    const uint64_t jumps[] = {1ull << 55, (1ull << 55) + 1, UINT64_MAX - 1, UINT64_MAX, 0};
    for (size_t i = 0; i < sizeof jumps / sizeof jumps[0]; ++i) {
        CHECK(send_au(live, LUME_AU_TRANSPORT_UDP, 1, jumps[i], 600, i == 0) == 0);
    }
    WAIT_FOR(rec_count(&rec) == 8 && rx_stats(rx).late_packets == 1);

    /* The sender restarts (new stream_id) once the old stream has gone quiet. */
    sleep_us(600000);
    send_frag(live, 2, 4, 3000, 1200, 0);
    WAIT_FOR(rx_stats(rx).streams == 2);
    lume_au_receiver_request_idr(rx, TILE, LUME_QOS_IDR_GAP, 1);
    CHECK(recv_key_request(live, false, LUME_QOS_IDR_GAP, &kr));
    CHECK(kr.stream_id == 2 && kr.last_seq == 0); /* no complete AU from this stream yet */
    CHECK(send_au(live, LUME_AU_TRANSPORT_UDP, 2, 5, 600, true) == 0);
    CHECK(send_au(live, LUME_AU_TRANSPORT_UDP, 2, 6, 600, false) == 0);
    WAIT_FOR(rec_count(&rec) == 10);

    /* Delivered seqs: dense, +2 across each jump and the restart, never the sender's. */
    const uint64_t want_seq[] = {1, 2, 3, 4, 6, 7, 9, 10, 12, 13};
    const uint64_t want_sseq[] = {1, 2, 3, 4, 1ull << 55, (1ull << 55) + 1, UINT64_MAX - 1, UINT64_MAX, 5, 6};
    CHECK(rec.n == 10 && rec.bad == 0);
    for (size_t i = 0; i < rec.n && i < 10; ++i) {
        if (rec.seq[i] != want_seq[i] || rec.sseq[i] != want_sseq[i]) {
            fprintf(stderr, "AU %zu: seq %llu (want %llu)\n", i, (unsigned long long)rec.seq[i],
                    (unsigned long long)want_seq[i]);
        }
        CHECK(rec.seq[i] == want_seq[i] && rec.sseq[i] == want_sseq[i]);
    }
    LumeAuReceiverStats s = rx_stats(rx);
    CHECK(s.rejected_mismatch == 2); /* the stray AU and fragment */
    CHECK(s.late_packets == 1);      /* the wrap to 0 */
    CHECK(s.streams == 2);
    close(live);
    close(stray);
    close_rx(rx, &rec);
}

/* TCP: framing, the pending key-frame request, oversize closes the connection,
 * a restarted sender (new stream_id) continues after a gap. */
static void test_tcp(void) {
    Rec rec;
    LumeAuReceiver* rx = open_rx(LUME_AU_TRANSPORT_TCP, 4096, &rec);
    uint16_t port = lume_au_receiver_port(rx);
    lume_au_receiver_request_idr(rx, TILE, LUME_QOS_IDR_START, 1); /* no sender yet: kept */

    int fd = client(SOCK_STREAM, port);
    CHECK(fd >= 0);
    LumeAuKeyRequest kr;
    CHECK(recv_key_request(fd, true, LUME_QOS_IDR_START, &kr)); /* sent on connect */
    CHECK(kr.tile_id == TILE && kr.attempt == 1 && kr.stream_id == 0 && kr.last_seq == 0);
    for (uint64_t s = 1; s <= 5; ++s) {
        CHECK(send_au(fd, LUME_AU_TRANSPORT_TCP, 10, s, s == 1 ? 3000 : 700, s == 1) == 0);
    }
    WAIT_FOR(rec_count(&rec) == 5);
    lume_au_receiver_request_idr(rx, TILE, LUME_QOS_IDR_GAP, 2);
    CHECK(recv_key_request(fd, true, LUME_QOS_IDR_GAP, &kr));
    CHECK(kr.last_seq == 5 && kr.stream_id == 10 && kr.attempt == 2);

    /* Oversize: the receiver cannot skip it in a byte stream, so it hangs up. */
    LumeAuHeader h = hdr(TILE, LUME_CODEC_H264, 10, 6);
    h.au_len = 4097;
    h.frag_count = 1;
    uint8_t b[LUME_AU_HEADER_BYTES];
    lume_au_header_encode(&h, b);
    send_raw(fd, b, sizeof b);
    uint8_t c;
    struct pollfd pf = {fd, POLLIN, 0};
    CHECK(poll(&pf, 1, 2000) == 1 && recv(fd, &c, 1, 0) == 0);
    close(fd);

    /* The sender restarts: new stream_id, seq from 1 again. */
    fd = client(SOCK_STREAM, port);
    CHECK(fd >= 0);
    CHECK(send_au(fd, LUME_AU_TRANSPORT_TCP, 11, 1, 3000, true) == 0);
    CHECK(send_au(fd, LUME_AU_TRANSPORT_TCP, 11, 2, 700, false) == 0);
    WAIT_FOR(rec_count(&rec) == 7);
    CHECK(rec.n == 7 && rec.bad == 0);
    for (size_t i = 0; i < 5 && i < rec.n; ++i) {
        CHECK(rec.seq[i] == i + 1);
    }
    CHECK(rec.n == 7 && rec.seq[5] == 7 && rec.sseq[5] == 1); /* after 5: a gap, so the ingress gates */
    CHECK(rec.n == 7 && rec.seq[6] == 8 && rec.sseq[6] == 2);

    /* A malformed header also closes the connection. */
    memset(b, 0x11, sizeof b);
    send_raw(fd, b, sizeof b);
    pf = (struct pollfd){fd, POLLIN, 0};
    CHECK(poll(&pf, 1, 2000) == 1 && recv(fd, &c, 1, 0) == 0);
    close(fd);

    LumeAuReceiverStats s = rx_stats(rx);
    CHECK(s.connections == 2 && s.streams == 2 && s.aus_delivered == 7);
    CHECK(s.rejected_oversize == 1 && s.rejected_malformed == 1);
    CHECK(s.key_requests == 2 && s.key_requests_sent == 2);
    close_rx(rx, &rec);
}

/* ---- the bring-up path: UDP -> receiver -> tile -> ingress -> fake MediaCodec ---- */

typedef struct Observer {
    pthread_mutex_t mu;
    uint32_t by_reason[5];
} Observer;

static void observe_idr(void* ctx, uint32_t tile, uint32_t reason, uint32_t attempt) {
    Observer* o = ctx;
    (void)attempt;
    CHECK(tile == TILE);
    pthread_mutex_lock(&o->mu);
    if (reason < 5) {
        o->by_reason[reason]++;
    }
    pthread_mutex_unlock(&o->mu);
}

static void check_no_leaks(const char* when) {
    FakeNdkStats f;
    fake_ndk_get_stats(&f);
    if (f.ahb_live != 0 || f.images_live != 0 || f.codecs_live != 0 || f.readers_live != 0 || f.bad_calls != 0 ||
        f.ahb_acquire_calls != f.ahb_release_calls) {
        fprintf(stderr, "%s: ahb_live=%lld images_live=%lld codecs=%lld readers=%lld bad=%llu\n", when,
                (long long)f.ahb_live, (long long)f.images_live, (long long)f.codecs_live, (long long)f.readers_live,
                (unsigned long long)f.bad_calls);
        g_failures++;
    }
}

typedef struct Shown {
    uint64_t frames, bad;
    uint64_t last_seq;
} Shown;

/* Renderer: takes frames until one with seq >= want shows up; checks each. */
static bool show_until_size(LumeRtcTile* t, uint64_t want, uint32_t want_w, uint32_t want_h, Shown* sh,
                            LumeFrameToken* keep) {
    uint64_t end = now_us() + WAIT_US;
    while (now_us() < end) {
        LumeFrameDescriptor d;
        LumeFrameToken tok;
        if (lume_rtc_tile_consume_latest_ahb(t, &d, &tok) != 1) {
            sleep_us(1000);
            continue;
        }
        FakeAhbInfo info;
        bool ok = d.handle_kind == LUME_HANDLE_AHARDWAREBUFFER && d.tile_id == TILE &&
                  fake_ndk_ahb_info((const void*)(uintptr_t)d.native_handle, &info) && info.refs >= 1 &&
                  !info.corrupt && info.seq == d.frame_seq && d.width == want_w && d.height == want_h &&
                  d.decode_done_ts_us >= d.capture_ts_us;
        sh->bad += !ok;
        sh->frames++;
        sh->last_seq = d.frame_seq;
        if (d.frame_seq >= want) {
            if (keep != NULL) {
                *keep = tok;
            } else {
                CHECK(lume_rtc_tile_release_frame(t, tok) == 0);
            }
            return true;
        }
        CHECK(lume_rtc_tile_release_frame(t, tok) == 0);
    }
    return false;
}

static bool show_until(LumeRtcTile* t, uint64_t want, Shown* sh, LumeFrameToken* keep) {
    return show_until_size(t, want, 1920, 1080, sh, keep);
}

static LumeRtcTileStats tile_stats(LumeRtcTile* t) {
    LumeRtcTileStats s;
    lume_rtc_tile_get_stats(t, &s);
    return s;
}

static LumeAuPacingStats tile_pacing(LumeRtcTile* t) {
    LumeAuPacingStats s;
    lume_rtc_tile_get_pacing_stats(t, &s);
    return s;
}

static void test_udp_into_tile(void) {
    fake_ndk_reset();
    Observer obs;
    memset(&obs, 0, sizeof obs);
    pthread_mutex_init(&obs.mu, NULL);
    LumeRtcTileConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.tile_id = TILE;
    cfg.codec = LUME_CODEC_H264;
    cfg.width = 1920;
    cfg.height = 1080;
    cfg.initial = LUME_TILE_FOCUS;
    cfg.rx_transport = LUME_AU_TRANSPORT_UDP;
    cfg.request_idr = observe_idr;
    cfg.ctx = &obs;
    LumeRtcTile* t = NULL;
    CHECK(lume_rtc_tile_create(&cfg, &t) == 0);
    if (t == NULL) {
        return;
    }
    uint8_t one = 0;
    CHECK(lume_rtc_tile_push_au(t, 1, now_us(), &one, 1) == -EINVAL); /* not started */
    CHECK(lume_rtc_tile_start(t) == 0);
    CHECK(lume_rtc_tile_start(t) == -EALREADY);
    CHECK(lume_rtc_tile_push_au(t, 1, now_us(), &one, 1) == -EBUSY); /* the receiver feeds this tile */
    LumeRtcTileStats st = tile_stats(t);
    CHECK(st.started == 1 && st.rx_port != 0);
    int fd = client(SOCK_DGRAM, (uint16_t)st.rx_port);
    CHECK(fd >= 0);
    Shown sh;
    memset(&sh, 0, sizeof sh);
    LumeAuKeyRequest kr;

    /* The decoder asked for an IDR at start; it reaches the sender with its first packet. */
    uint32_t stream = 0xC0FFEEu;
    WAIT_FOR(tile_stats(t).rx.key_requests == 1);
    CHECK(send_au(fd, LUME_AU_TRANSPORT_UDP, stream, 1, 5000, true) == 0);
    CHECK(recv_key_request(fd, false, LUME_QOS_IDR_START, &kr));
    CHECK(kr.tile_id == TILE);
    for (uint64_t s = 2; s <= 10; ++s) {
        CHECK(send_au(fd, LUME_AU_TRANSPORT_UDP, stream, s, 1500, false) == 0);
        sleep_us(2000);
    }
    CHECK(show_until(t, 10, &sh, NULL));

    /* Network loss: AU 11 never arrives. The gap reaches the sender as a key-frame request. */
    CHECK(send_au(fd, LUME_AU_TRANSPORT_UDP, stream, 12, 1500, false) == 0);
    CHECK(recv_key_request(fd, false, LUME_QOS_IDR_GAP, &kr));
    CHECK(kr.last_seq == 12 && kr.stream_id == stream);
    CHECK(send_au(fd, LUME_AU_TRANSPORT_UDP, stream, 13, 5000, true) == 0);
    CHECK(show_until(t, 13, &sh, NULL));

    /* Hidden: unsolicited media is discarded before reassembly. */
    lume_rtc_tile_set_visibility(t, LUME_TILE_HIDDEN);
    FakeNdkStats f0, f1;
    fake_ndk_get_stats(&f0);
    st = tile_stats(t);
    uint64_t delivered = st.rx.aus_delivered;
    for (uint64_t s = 14; s <= 20; ++s) {
        CHECK(send_au(fd, LUME_AU_TRANSPORT_UDP, stream, s, 1500, false) == 0);
    }
    WAIT_FOR(tile_pacing(t).packets_hidden == 14);
    fake_ndk_get_stats(&f1);
    st = tile_stats(t);
    CHECK(st.rx.aus_delivered == delivered);
    CHECK(f1.inputs_decoded == f0.inputs_decoded); /* 0 decode work while hidden */
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    CHECK(lume_rtc_tile_consume_latest_ahb(t, &d, &tok) == 0); /* paused pool: nothing */

    /* Visible again: the resume request goes out at once; the next IRAP shows. */
    lume_rtc_tile_set_visibility(t, LUME_TILE_PERIPHERAL);
    CHECK(recv_key_request(fd, false, LUME_QOS_IDR_RESUME, &kr));
    CHECK(send_au(fd, LUME_AU_TRANSPORT_UDP, stream, 21, 5000, true) == 0);
    LumeFrameToken held = LUME_FRAME_TOKEN_INVALID;
    CHECK(show_until(t, 15, &sh, &held)); /* the receiver represents the hidden interval by one gap */
    CHECK(sh.bad == 0 && sh.frames >= 3);

    st = tile_stats(t);
    printf("au receiver -> tile: %llu packets, %llu AUs, %llu frames submitted, %llu shown, key requests %llu "
           "(sent %llu), ready p99 %.2f ms\n",
           (unsigned long long)st.rx.packets, (unsigned long long)st.rx.aus_delivered,
           (unsigned long long)st.ingress.frames_submitted, (unsigned long long)sh.frames,
           (unsigned long long)st.rx.key_requests, (unsigned long long)st.rx.key_requests_sent,
           st.ingress.ready_p99_us / 1e3);
    CHECK(st.ingress.qos.resumes == 1 && st.ingress.qos.decode_errors == 0);
    CHECK(st.rx.rejected_malformed == 0 && st.rx.late_packets == 0);
    pthread_mutex_lock(&obs.mu);
    CHECK(obs.by_reason[LUME_QOS_IDR_START] >= 1 && obs.by_reason[LUME_QOS_IDR_GAP] >= 1 &&
          obs.by_reason[LUME_QOS_IDR_RESUME] == 1);
    pthread_mutex_unlock(&obs.mu);

    /* Teardown: a frame the renderer still holds blocks destroy. */
    CHECK(lume_rtc_tile_destroy(t) == -EBUSY);
    CHECK(lume_rtc_tile_release_frame(t, held) == 0);
    CHECK(lume_rtc_tile_release_frame(t, held) == -EINVAL); /* double release */
    CHECK(lume_rtc_tile_destroy(t) == 0);
    close(fd);
    pthread_mutex_destroy(&obs.mu);
    FakeNdkStats f;
    fake_ndk_get_stats(&f);
    CHECK(f.corrupt_rendered == 0);
    check_no_leaks("udp into tile");
}

typedef struct TileRelease {
    LumeRtcTile* t;
    LumeFrameToken tok;
    int rc;
} TileRelease;

static void* tile_releaser(void* arg) {
    TileRelease* x = arg;
    x->rc = lume_rtc_tile_release_frame(x->t, x->tok);
    return NULL;
}

/* PR #16 P0-1: the pool counts a frame as released before its release_cb has
 * finished. destroy must keep returning -EBUSY (and free nothing) until the
 * renderer's release is really done. */
static void test_tile_destroy_waits_for_release(void) {
    fake_ndk_reset();
    LumeRtcTileConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.tile_id = TILE;
    cfg.codec = LUME_CODEC_H264;
    cfg.width = 1920;
    cfg.height = 1080;
    cfg.initial = LUME_TILE_FOCUS;
    LumeRtcTile* t = NULL;
    CHECK(lume_rtc_tile_create(&cfg, &t) == 0);
    if (t == NULL) {
        return;
    }
    CHECK(lume_rtc_tile_start(t) == 0);
    uint8_t au[2000];
    fill_au(au, sizeof au, 1, true);
    CHECK(lume_rtc_tile_push_au(t, 1, now_us(), au, sizeof au) == 0);
    Shown sh;
    memset(&sh, 0, sizeof sh);
    TileRelease x = {t, LUME_FRAME_TOKEN_INVALID, -1};
    CHECK(show_until(t, 1, &sh, &x.tok));
    lume_rtc_tile_stop(t);
    CHECK(lume_rtc_tile_start(t) == -EINVAL); /* no restart after stop */

    fake_ndk_hold(FAKE_CALL_RELEASE, true);
    pthread_t th;
    CHECK(pthread_create(&th, NULL, tile_releaser, &x) == 0);
    WAIT_FOR(fake_ndk_held(FAKE_CALL_RELEASE));
    CHECK(tile_stats(t).pool.consumed == 0); /* the pool already let go of it ... */
    int rc = lume_rtc_tile_destroy(t);
    CHECK(rc == -EBUSY); /* ... but the release is still inside the backend */
    fake_ndk_hold(FAKE_CALL_RELEASE, false);
    pthread_join(th, NULL);
    CHECK(x.rc == 0);
    if (rc == -EBUSY) {
        CHECK(lume_rtc_tile_destroy(t) == 0);
    }
    FakeNdkStats f;
    fake_ndk_get_stats(&f);
    CHECK(f.images_live == 0 && f.ahb_live == 0);
    check_no_leaks("tile destroy vs release");
}

/* The tile without a receiver: AUs through push_au (the JNI nativePushAu path). */
static void test_tile_push(void) {
    fake_ndk_reset();
    LumeRtcTileConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.tile_id = TILE;
    cfg.codec = LUME_CODEC_H264;
    cfg.width = 1920;
    cfg.height = 1080;
    cfg.initial = LUME_TILE_HIDDEN;
    LumeRtcTile* t = NULL;
    LumeRtcTileConfig bad = cfg;
    bad.codec = 3;
    CHECK(lume_rtc_tile_create(&bad, &t) == -EINVAL);
    bad = cfg;
    bad.width = 0;
    CHECK(lume_rtc_tile_create(&bad, &t) == -EINVAL);
    bad = cfg;
    bad.initial = (LumeTileVisibility)7;
    CHECK(lume_rtc_tile_create(&bad, &t) == -EINVAL);
    bad = cfg;
    bad.rx_transport = (LumeAuTransport)9;
    CHECK(lume_rtc_tile_create(&bad, &t) == -EINVAL && t == NULL);

    CHECK(lume_rtc_tile_create(&cfg, &t) == 0);
    if (t == NULL) {
        return;
    }
    lume_rtc_tile_set_visibility(t, LUME_TILE_FOCUS); /* before start: the initial visibility */
    CHECK(lume_rtc_tile_start(t) == 0);
    uint8_t au[2000];
    fill_au(au, sizeof au, 1, true);
    CHECK(lume_rtc_tile_push_au(t, 1, now_us(), au, sizeof au) == 0); /* not refused as hidden */
    Shown sh;
    memset(&sh, 0, sizeof sh);
    CHECK(show_until(t, 1, &sh, NULL) && sh.bad == 0);
    LumeRtcTileStats st = tile_stats(t);
    CHECK(st.rx_port == 0 && st.started == 1 && st.ingress.frames_submitted == 1);
    lume_rtc_tile_stop(t);
    CHECK(lume_rtc_tile_push_au(t, 2, now_us(), au, sizeof au) == -EINVAL);
    CHECK(lume_rtc_tile_destroy(t) == 0);
    CHECK(lume_rtc_tile_destroy(NULL) == 0);
    check_no_leaks("tile push");
}

static const uint8_t k_hevc_key_prefix[] = {0, 0, 0, 1, 0x40, 0x01, 0x0C, 0, 0, 0, 1, 0x42, 0x01, 0x01,
                                             0, 0, 0, 1, 0x44, 0x01, 0xC1, 0, 0, 0, 1, 0x26, 0x01, 0xAF};
static const uint8_t k_hevc_p_prefix[] = {0, 0, 0, 1, 0x02, 0x01, 0x80};

static int send_hevc_au(int fd, LumeAuTransport t, uint32_t stream, uint64_t sseq, size_t len, bool key) {
    static uint8_t au[MAX_TEST_AU];
    size_t n = key ? sizeof k_hevc_key_prefix : sizeof k_hevc_p_prefix;
    memcpy(au, key ? k_hevc_key_prefix : k_hevc_p_prefix, n);
    for (size_t i = n; i < len; ++i) {
        au[i] = (uint8_t)(0x80u | ((sseq * 7u + i) & 0x7Fu));
    }
    LumeAuHeader h = hdr(TILE, LUME_CODEC_H265, stream, sseq);
    h.flags = key ? LUME_AU_FLAG_KEY : 0;
    return lume_au_send(fd, t, &h, au, len, 1200);
}

/* Auto-codec TCP tile: accepts H.265 first, then switches to H.264 on a new
 * stream without dropping the receiver port or leaking buffers. */
static void test_tcp_auto_codec_into_tile(void) {
    fake_ndk_reset();
    LumeRtcTileConfig bad;
    memset(&bad, 0, sizeof bad);
    bad.tile_id = TILE;
    bad.codec = LUME_CODEC_ANY;
    bad.width = 1072;
    bad.height = 2400;
    bad.initial = LUME_TILE_FOCUS;
    bad.rx_transport = LUME_AU_TRANSPORT_NONE;
    LumeRtcTile* t = NULL;
    CHECK(lume_rtc_tile_create(&bad, &t) == -EINVAL && t == NULL);

    LumeRtcTileConfig cfg = bad;
    cfg.rx_transport = LUME_AU_TRANSPORT_TCP;
    CHECK(lume_rtc_tile_create(&cfg, &t) == 0);
    if (t == NULL) {
        return;
    }
    CHECK(lume_rtc_tile_start(t) == 0);
    uint16_t port = (uint16_t)tile_stats(t).rx_port;
    CHECK(port != 0);

    /* 1. H.265 stream arrives first (Android LumeCast with HEVC checked). */
    int fd1 = client(SOCK_STREAM, port);
    CHECK(fd1 >= 0);
    CHECK(send_hevc_au(fd1, LUME_AU_TRANSPORT_TCP, 10, 1, 2400, true) == 0);
    CHECK(send_hevc_au(fd1, LUME_AU_TRANSPORT_TCP, 10, 2, 1800, false) == 0);
    Shown sh;
    memset(&sh, 0, sizeof sh);
    CHECK(show_until_size(t, 2, 1072, 2400, &sh, NULL) && sh.bad == 0);
    LumeRtcTileStats st = tile_stats(t);
    CHECK(st.rx.rejected_mismatch == 0 && st.ingress.frames_submitted >= 2);
    close(fd1);

    /* 2. Switch to H.264 on a new TCP connection on the same tile. */
    int fd2 = client(SOCK_STREAM, port);
    CHECK(fd2 >= 0);
    uint64_t before_seq = sh.last_seq;
    CHECK(send_au(fd2, LUME_AU_TRANSPORT_TCP, 20, 1, 2200, true) == 0);
    CHECK(send_au(fd2, LUME_AU_TRANSPORT_TCP, 20, 2, 1600, false) == 0);
    CHECK(show_until_size(t, before_seq + 3, 1072, 2400, &sh, NULL) && sh.bad == 0);
    st = tile_stats(t);
    CHECK(st.rx.rejected_mismatch == 0 && st.ingress.frames_submitted >= 4);
    close(fd2);

    /* 3. Visibility hide/show (including HEVC warm standby) + codec switch + same-codec recovery. */
    lume_rtc_tile_set_visibility(t, LUME_TILE_HIDDEN);
    lume_rtc_tile_set_visibility(t, LUME_TILE_FOCUS);
    int fd3 = client(SOCK_STREAM, port);
    CHECK(fd3 >= 0);
    before_seq = sh.last_seq;
    CHECK(send_hevc_au(fd3, LUME_AU_TRANSPORT_TCP, 30, 1, 2000, true) == 0);
    CHECK(show_until_size(t, before_seq + 2, 1072, 2400, &sh, NULL) && sh.bad == 0);
    /* Hide parks HEVC warm; switching back to H.264 after wake must clear warm cleanly. */
    lume_rtc_tile_set_visibility(t, LUME_TILE_HIDDEN);
    lume_rtc_tile_set_visibility(t, LUME_TILE_FOCUS);
    close(fd3);
    int fd4 = client(SOCK_STREAM, port);
    CHECK(fd4 >= 0);
    before_seq = sh.last_seq;
    CHECK(send_au(fd4, LUME_AU_TRANSPORT_TCP, 40, 1, 2000, true) == 0);
    CHECK(show_until_size(t, before_seq + 2, 1072, 2400, &sh, NULL) && sh.bad == 0);
    close(fd4);

    /* 4. Exhaust codec recovery into CODEC_FAILED, then reconnect with the same codec. */
    fake_ndk_inject(FAKE_FAULT_DEQUEUE_OUTPUT, 1);
    fake_ndk_inject(FAKE_FAULT_FLUSH, 1);
    fake_ndk_inject(FAKE_FAULT_CONFIGURE, 3);
    WAIT_FOR(tile_stats(t).ingress.qos.decode_errors >= 1);
    sleep_us(80000); /* allow bounded recovery attempts (5+10+20 ms) to reach CODEC_FAILED */
    fake_ndk_clear_faults();
    int fd5 = client(SOCK_STREAM, port);
    CHECK(fd5 >= 0);
    before_seq = sh.last_seq;
    CHECK(send_au(fd5, LUME_AU_TRANSPORT_TCP, 50, 1, 2000, true) == 0);
    CHECK(show_until_size(t, before_seq + 2, 1072, 2400, &sh, NULL) && sh.bad == 0);
    close(fd5);

    lume_rtc_tile_stop(t);
    CHECK(lume_rtc_tile_destroy(t) == 0);
    check_no_leaks("tcp auto codec");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN); /* the receiver hangs up on bad TCP senders */
    test_header();
    test_udp_reassembly();
    test_udp_rejections();
    test_udp_seq_and_streams();
    test_tcp();
    test_udp_into_tile();
    test_tile_destroy_waits_for_release();
    test_tile_push();
    test_tcp_auto_codec_into_tile();
    if (g_failures != 0) {
        fprintf(stderr, "test_au_receiver: %d check(s) failed\n", g_failures);
        return 1;
    }
    printf("test_au_receiver: all checks passed\n");
    return 0;
}
