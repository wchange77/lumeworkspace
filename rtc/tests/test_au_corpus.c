/* SPDX-License-Identifier: GPL-3.0-only */
/* Fixed-seed mutation corpus for LAU1 headers and receiver reassembly. */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1 /* INADDR_LOOPBACK on macOS hosts */
#endif
#include "lume_au_receiver.h"
#include "lume_rtc_wire.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
        exit(1); \
    } \
} while (0)
#include "wait_for.h"

static uint32_t random_u32(void) {
    static uint32_t seed = 0x45bab29du;
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void sleep_us(uint64_t us) {
    struct timespec ts = {(time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L};
    nanosleep(&ts, NULL);
}

static void test_headers(void) {
    unsigned accepted = 0, rejected = 0;
    for (unsigned i = 0; i < 65536u; ++i) {
        uint16_t count = (uint16_t)(random_u32() % UINT16_MAX + 1u);
        uint16_t size = (uint16_t)(random_u32() % UINT16_MAX + 1u);
        uint32_t tile = random_u32(), stream = random_u32();
        uint64_t capture = (uint64_t)random_u32() << 32;
        capture |= random_u32();
        uint32_t len_au = (count - 1u) * size + (random_u32() % size + 1u);
        uint16_t index = (uint16_t)(random_u32() % count);
        LumeAuHeader seed = {
            .type = LUME_AU_PKT_AU, .codec = i % 2u != 0 ? LUME_CODEC_H264 : LUME_CODEC_H265,
            .tile_id = tile, .stream_id = stream, .seq = UINT64_MAX - i, .capture_ts_us = capture,
            .au_len = len_au, .frag_count = count, .frag_index = index,
            .frag_size = count == 1 ? 0 : size,
        };
        if (i % 8u == 0) {
            seed = (LumeAuHeader){.type = LUME_AU_PKT_KEY_REQUEST, .au_len = 8, .frag_count = 1};
        }
        uint8_t bytes[LUME_AU_HEADER_BYTES];
        lume_au_header_encode(&seed, bytes);
        size_t len = sizeof bytes;
        if (i % 4u != 0) {
            size_t offset = random_u32() % sizeof bytes;
            bytes[offset] ^= (uint8_t)random_u32();
        }
        if (i % 4u == 3) {
            len = random_u32() % sizeof bytes;
        }
        uint8_t* prefix = malloc(len != 0 ? len : 1);
        CHECK(prefix != NULL);
        memcpy(prefix, bytes, len);
        LumeAuHeader decoded;
        int rc = lume_au_header_decode(prefix, len, &decoded);
        free(prefix);
        CHECK(rc == 0 || rc == -EBADMSG);
        if (rc == 0) {
            uint8_t encoded[LUME_AU_HEADER_BYTES];
            CHECK(len == sizeof bytes);
            lume_au_header_encode(&decoded, encoded);
            CHECK(memcmp(bytes, encoded, sizeof bytes) == 0);
            uint64_t off = (uint64_t)decoded.frag_size * decoded.frag_index;
            uint64_t end = off + lume_au_fragment_len(&decoded);
            CHECK(off < end && end <= decoded.au_len);
            CHECK((end == decoded.au_len) == (decoded.frag_index + 1u == decoded.frag_count));
            accepted++;
        } else {
            CHECK(i % 4u != 0);
            rejected++;
        }
    }
    CHECK(accepted >= 16384 && rejected >= 16384);
    printf("header corpus: %u accepted, %u rejected\n", accepted, rejected);
}

enum { AU_LEN = 2250, FRAG_SIZE = 900, TILE = 3, ROUNDS = 256 };

static int receive(void* ctx, uint64_t seq, uint64_t ts, const uint8_t* au, size_t len) {
    atomic_uint* received = ctx;
    CHECK(seq == atomic_load(received) + 1u);
    CHECK(ts != 0 && ts <= now_us() && len == AU_LEN);
    for (size_t i = 0; i < len; ++i) {
        CHECK(au[i] == (uint8_t)(seq + i));
    }
    atomic_fetch_add(received, 1);
    return 0;
}

static void send_packet(int fd, const uint8_t* p, size_t len) {
    CHECK(send(fd, p, len, 0) == (ssize_t)len);
}

static void send_fragment(int fd, const LumeAuHeader* h) {
    uint8_t p[LUME_AU_MAX_DATAGRAM];
    lume_au_header_encode(h, p);
    size_t len = lume_au_fragment_len(h);
    unsigned off = h->frag_index * h->frag_size;
    for (size_t i = 0; i < len; ++i) {
        p[LUME_AU_HEADER_BYTES + i] = (uint8_t)(h->seq + off + i);
    }
    send_packet(fd, p, LUME_AU_HEADER_BYTES + len);
}

static LumeAuReceiverStats stats(LumeAuReceiver* rx) {
    LumeAuReceiverStats s;
    lume_au_receiver_get_stats(rx, &s);
    return s;
}

static void test_receiver(void) {
    LumeAuReceiverConfig cfg = {
        .transport = LUME_AU_TRANSPORT_UDP, .tile_id = TILE, .codec = LUME_CODEC_H264, .max_au = 4096,
    };
    LumeAuReceiver* rx = NULL;
    atomic_uint received = 0;
    CHECK(lume_au_receiver_create(&cfg, &rx) == 0);
    CHECK(lume_au_receiver_start(rx, receive, &received) == 0);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_in addr = {
        .sin_family = AF_INET, .sin_port = htons(lume_au_receiver_port(rx)),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    CHECK(connect(fd, (const struct sockaddr*)&addr, sizeof addr) == 0);

    for (unsigned seq = 1; seq <= ROUNDS; ++seq) {
        uint8_t noise[LUME_AU_MAX_DATAGRAM + 1u];
        for (size_t i = 0; i < sizeof noise; ++i) {
            noise[i] = (uint8_t)random_u32();
        }
        noise[0] = 0; /* always malformed when short/truncated rather than oversize */
        send_packet(fd, noise, random_u32() % (LUME_AU_MAX_DATAGRAM + 1u));
        send_packet(fd, noise, sizeof noise);

        LumeAuHeader h = {
            .type = LUME_AU_PKT_AU, .codec = LUME_CODEC_H264, .tile_id = TILE, .stream_id = 1,
            .seq = seq, .capture_ts_us = now_us(), .au_len = AU_LEN, .frag_count = 3,
            .frag_size = FRAG_SIZE, .frag_index = 2,
        };
        send_fragment(fd, &h);
        send_fragment(fd, &h);
        LumeAuHeader mismatch = h;
        mismatch.frag_size = FRAG_SIZE - 100u; /* legal by itself, conflicts with the AU in progress */
        send_fragment(fd, &mismatch);
        lume_au_header_encode(&h, noise);
        send_packet(fd, noise, LUME_AU_HEADER_BYTES + 1u); /* short payload */
        h.frag_index = 0;
        send_fragment(fd, &h);
        h.frag_index = 1;
        send_fragment(fd, &h);
        WAIT_FOR(stats(rx).aus_delivered == seq);
    }
    LumeAuReceiverStats s = stats(rx);
    CHECK(atomic_load(&received) == ROUNDS && s.aus_sink_refused == 0 && s.aus_incomplete == 0);
    CHECK(s.packets == 8u * ROUNDS && s.duplicate_packets == ROUNDS);
    CHECK(s.rejected_malformed == 3u * ROUNDS && s.rejected_oversize == ROUNDS && s.rejected_mismatch == 0);
    CHECK(close(fd) == 0);
    lume_au_receiver_destroy(rx);
    printf("receiver corpus: %u valid AUs, %llu malformed or oversize packets rejected\n",
           ROUNDS, (unsigned long long)(s.rejected_malformed + s.rejected_oversize));
}

int main(void) {
    test_headers();
    test_receiver();
    return 0;
}
