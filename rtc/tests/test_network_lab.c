/* SPDX-License-Identifier: GPL-3.0-only */
/* A seeded packet impairment link over real UDP loopback. */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1 /* MSG_DONTWAIT, INADDR_LOOPBACK on macOS hosts */
#endif
#include "fake_ndk.h"
#include "lume_rtc_android.h"
#include "lume_rtc_wire.h"

#include <arpa/inet.h>
#include <errno.h>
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

enum { TILE = 1, FRAG = 900, AU_SIZE = 2250, FRAGS = 3 };
#define FRAME_US 16667u
#define BURST_US 200000u
#include "wait_for.h"

typedef enum Loss {
    PASS,
    RANDOM,
    ONE_FRAGMENT,
    BLACKOUT,
} Loss;

typedef struct Lab {
    LumeRtcTile* tile;
    int fd;
    unsigned rate, seed;
    uint64_t seq, last_shown, shown, completed_us, decoded_us;
    uint64_t tested, dropped, blackout_packets, feedback, retries;
} Lab;

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void sleep_us(uint64_t us) {
    struct timespec ts = {(time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static LumeRtcTileStats stats(Lab* lab) {
    LumeRtcTileStats s;
    lume_rtc_tile_get_stats(lab->tile, &s);
    return s;
}

static LumeAuPacingStats pacing(Lab* lab) {
    LumeAuPacingStats p;
    lume_rtc_tile_get_pacing_stats(lab->tile, &p);
    return p;
}

static uint32_t packet_draw(const Lab* lab, uint64_t seq, unsigned frag, unsigned copy) {
    uint32_t x = lab->seed ^ ((uint32_t)seq * 0x9e3779b9u) ^ (frag * 0x85ebca6bu) ^ (copy * 0xc2b2ae35u);
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    return (x ^ (x >> 16)) % 100u;
}

static void emit(Lab* lab, uint64_t seq, uint64_t capture_us, bool key, Loss loss) {
    static const uint8_t sync[] = {0, 0, 0, 1, 0x67, 0x64, 0x28, 0xAC, 0, 0, 1, 0x68, 0xEE,
                                   0, 0, 1, 0x65, 0x88};
    static const uint8_t delta[] = {0, 0, 0, 1, 0x41, 0x9A};
    uint8_t au[AU_SIZE], pkt[LUME_AU_HEADER_BYTES + FRAG];
    memset(au, 0xBC, sizeof au);
    memcpy(au, key ? sync : delta, key ? sizeof sync : sizeof delta);
    LumeAuHeader h = {
        .type = LUME_AU_PKT_AU, .codec = LUME_CODEC_H264, .flags = key ? LUME_AU_FLAG_KEY : 0,
        .tile_id = TILE, .stream_id = 1, .seq = seq, .capture_ts_us = capture_us,
        .au_len = AU_SIZE, .frag_count = FRAGS, .frag_size = FRAG,
    };
    /* Reverse arrival order, with deterministic duplicates before completion. */
    for (unsigned i = FRAGS; i > 0; --i) {
        unsigned frag = i - 1u;
        unsigned copies = i == FRAGS && seq % 3u == 0 ? 2u : 1u;
        h.frag_index = (uint16_t)frag;
        lume_au_header_encode(&h, pkt);
        size_t len = lume_au_fragment_len(&h);
        memcpy(pkt + LUME_AU_HEADER_BYTES, au + frag * FRAG, len);
        for (unsigned j = 0; j < copies; ++j) {
            if (loss == BLACKOUT) {
                lab->blackout_packets++;
                continue;
            }
            if (loss == ONE_FRAGMENT && frag == 0) {
                continue;
            }
            if (loss == RANDOM) {
                lab->tested++;
                if (packet_draw(lab, seq, frag, j) < lab->rate) {
                    lab->dropped++;
                    continue;
                }
            }
            size_t packet_size = LUME_AU_HEADER_BYTES + len;
            CHECK(send(lab->fd, pkt, packet_size, 0) == (ssize_t)packet_size);
        }
    }
}

static void show(Lab* lab) {
    LumeFrameDescriptor d;
    LumeFrameToken token;
    if (lume_rtc_tile_consume_latest_ahb(lab->tile, &d, &token) == 1) {
        FakeAhbInfo info;
        CHECK(d.tile_id == TILE && d.frame_seq > lab->last_shown);
        CHECK(fake_ndk_ahb_info((void*)(uintptr_t)d.native_handle, &info));
        CHECK(info.refs > 0 && !info.corrupt && info.seq == d.frame_seq);
        lab->last_shown = d.frame_seq;
        lab->completed_us = d.capture_ts_us;
        lab->decoded_us = d.decode_done_ts_us;
        lab->shown++;
        CHECK(lume_rtc_tile_release_frame(lab->tile, token) == 0);
    }
}

static bool read_feedback(Lab* lab) {
    bool gap = false;
    for (unsigned i = 0; i < 16; ++i) {
        uint8_t bytes[128];
        ssize_t n = recv(lab->fd, bytes, sizeof bytes, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        LumeAuKeyRequest req;
        CHECK(n > 0 && lume_au_parse_key_request(bytes, (size_t)n, &req) == 0 && req.tile_id == TILE);
        if (req.reason == LUME_QOS_IDR_GAP) {
            CHECK(req.stream_id == 1 && req.last_seq <= lab->seq && req.attempt >= 1);
            gap = true;
            lab->feedback++;
            lab->retries += req.attempt > 1;
        }
    }
    return gap;
}

static void open_lab(Lab* lab, unsigned rate) {
    memset(lab, 0, sizeof *lab);
    lab->rate = rate;
    lab->seed = 0xd1ce721u + rate;
    LumeRtcTileConfig cfg = {
        .tile_id = TILE, .codec = LUME_CODEC_H264, .width = 1920, .height = 1080,
        .initial = LUME_TILE_FOCUS, .rx_transport = LUME_AU_TRANSPORT_UDP,
    };
    CHECK(lume_rtc_tile_create(&cfg, &lab->tile) == 0);
    CHECK(lume_rtc_tile_start(lab->tile) == 0);
    lab->fd = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(lab->fd >= 0);
    struct sockaddr_in addr = {
        .sin_family = AF_INET, .sin_port = htons((uint16_t)stats(lab).rx_port),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    CHECK(connect(lab->fd, (const struct sockaddr*)&addr, sizeof addr) == 0);
    WAIT_FOR(stats(lab).rx.key_requests == 1);
    lab->seq = 1;
    emit(lab, lab->seq, now_us(), true, PASS);
    for (uint64_t end = now_us() + WAIT_US; lab->shown == 0 && now_us() < end;) {
        show(lab);
        sleep_us(500);
    }
    CHECK(lab->shown == 1 && !read_feedback(lab));
}

static void close_lab(Lab* lab) {
    CHECK(lume_rtc_tile_destroy(lab->tile) == 0);
    CHECK(close(lab->fd) == 0);
    FakeNdkStats f;
    fake_ndk_get_stats(&f);
    CHECK(f.corrupt_rendered == 0 && f.bad_calls == 0 && f.readers_live == 0 && f.codecs_live == 0);
    CHECK(f.ahb_live == 0 && f.images_live == 0 && f.ahb_acquire_calls == f.ahb_release_calls);
}

static void test_reorder(void) {
    Lab lab;
    open_lab(&lab, 0);
    uint64_t planned = now_us();
    emit(&lab, ++lab.seq, planned + FRAME_US, false, PASS);
    WAIT_FOR(stats(&lab).rx.aus_delivered == 2);
    CHECK(pacing(&lab).target_wait_us > 4000 && pacing(&lab).target_wait_us <= 20000);
    lab.seq += 2;
    emit(&lab, lab.seq, planned + 3u * FRAME_US, false, PASS);
    uint64_t missing_until = now_us() + 2000u;
    while (now_us() < missing_until) {
        sleep_us(250);
    }
    emit(&lab, lab.seq - 1u, planned + 2u * FRAME_US, false, PASS);
    WAIT_FOR(stats(&lab).ingress.frames_submitted == 4);
    LumeAuPacingStats p = pacing(&lab);
    printf("reordered AU: held %llu us, adaptive budget %llu us, gaps %llu\n",
           (unsigned long long)p.wait_max_us, (unsigned long long)p.target_wait_us,
           (unsigned long long)p.expired_gaps);
    CHECK(p.reordered_aus == 1 && p.expired_gaps == 0 && p.interval_us > 0 && p.jitter_us > 0);
    CHECK(stats(&lab).rx.duplicate_packets != 0 && stats(&lab).ingress.qos.aus_gated == 0);
    show(&lab);
    CHECK(lab.last_shown == 4 && !read_feedback(&lab));

    /* A future complete AU must expire even when the socket receives nothing else. */
    uint64_t budget = p.target_wait_us;
    lab.seq += 2;
    emit(&lab, lab.seq, now_us(), false, PASS);
    WAIT_FOR(pacing(&lab).expired_gaps == 1 && stats(&lab).ingress.qos.aus_gated == 1);
    CHECK(pacing(&lab).wait_max_us >= budget);
    CHECK(stats(&lab).ingress.frames_submitted == 4);
    close_lab(&lab);
}

static uint64_t recover(Lab* lab, uint64_t start, uint64_t next_au, bool lose_first_key) {
    uint64_t prior = lab->shown, key_at = 0, key_sent = 0;
    uint64_t end = start + LUME_QOS_RESUME_BUDGET_US;
    while (now_us() <= end) {
        uint64_t now = now_us();
        if (read_feedback(lab) && key_at == 0) {
            key_at = now + 2000u; /* modeled encoder turnaround */
        }
        bool key = key_at != 0 && key_at <= now;
        if (key || now >= next_au) {
            emit(lab, ++lab->seq, now, key, key && lose_first_key ? BLACKOUT : RANDOM);
            if (key) {
                key_sent = now;
                key_at = 0;
                lose_first_key = false;
            }
            next_au = now + FRAME_US;
        }
        show(lab);
        if (lab->shown != prior) {
            CHECK(key_sent != 0 && lab->completed_us >= key_sent && lab->decoded_us >= start);
            return lab->decoded_us - start;
        }
        sleep_us(500);
    }
    fprintf(stderr, "recovery deadline expired at %u%% loss, seq %llu (feedback %llu, retries %llu)\n",
            lab->rate, (unsigned long long)lab->seq, (unsigned long long)lab->feedback,
            (unsigned long long)lab->retries);
    exit(1);
}

static int compare_us(const void* a, const void* b) {
    uint64_t left = *(const uint64_t*)a, right = *(const uint64_t*)b;
    return (left > right) - (left < right);
}

static uint64_t percentile(const uint64_t* sorted, size_t n, unsigned p) {
    return sorted[(n * p + 99u) / 100u - 1u];
}

static void test_loss(unsigned rate) {
    Lab lab;
    open_lab(&lab, rate);
    uint64_t recovery[8];
    uint64_t burst_max = 0;
    for (unsigned round = 0; round < 8; ++round) {
        sleep_us(45000); /* predefined spacing between faults */
        uint64_t start = now_us();
        uint64_t end = start;
        uint64_t next = start + FRAME_US;
        bool burst = round % 4u == 0;
        if (burst) {
            end += BURST_US;
            uint64_t shown = lab.shown;
            for (uint64_t tick = start; tick < end; tick += FRAME_US) {
                uint64_t now = now_us();
                if (now < tick) {
                    sleep_us(tick - now);
                }
                emit(&lab, ++lab.seq, tick, false, BLACKOUT);
                show(&lab);
                CHECK(lab.shown == shown && !read_feedback(&lab));
            }
            uint64_t now = now_us();
            if (now < end) {
                sleep_us(end - now);
            }
            next = end;
        } else {
            emit(&lab, ++lab.seq, start, false, ONE_FRAGMENT);
        }
        recovery[round] = recover(&lab, end, next, rate == 0 && round == 0);
        if (burst && recovery[round] > burst_max) {
            burst_max = recovery[round];
        }
    }
    qsort(recovery, 8, sizeof recovery[0], compare_us);
    CHECK(recovery[7] <= LUME_QOS_RESUME_BUDGET_US && lab.blackout_packets != 0);
    CHECK(lab.feedback >= 8 && (rate != 0 || lab.retries >= 1));
    CHECK(rate == 0 ? lab.dropped == 0 : lab.dropped > 0);
    CHECK(pacing(&lab).expired_gaps >= 8 && stats(&lab).rx.duplicate_packets > 0);
    printf("loss %u%%: %llu/%llu random drops, %llu feedback retries, recovery p50/p95/p99/max "
           "%llu/%llu/%llu/%llu us, blackout recovery max %llu us\n",
           rate, (unsigned long long)lab.dropped, (unsigned long long)lab.tested, (unsigned long long)lab.retries,
           (unsigned long long)percentile(recovery, 8, 50), (unsigned long long)percentile(recovery, 8, 95),
           (unsigned long long)percentile(recovery, 8, 99), (unsigned long long)recovery[7],
           (unsigned long long)burst_max);
    close_lab(&lab);
}

int main(void) {
    fake_ndk_reset();
    fake_ndk_set_decode_us(2000);
    test_reorder();
    test_loss(0);
    test_loss(5);
    test_loss(10);
    fake_ndk_reset();
    return 0;
}
