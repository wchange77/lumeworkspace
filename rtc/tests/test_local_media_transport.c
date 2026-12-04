/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Unit tests for same-host secure low-latency media transport:
 *  1. Normal H.264 & H.265 AU + decoupled media_pts_us delivery over AF_UNIX + shm.
 *  2. Same-UID SO_PEERCRED / getpeereid auth acceptance & foreign-UID -EACCES rejection.
 *  3. Bounded latest-GOP ring queue: slow consumer drops stale frames & jumps to latest IDR.
 *  4. Malformed / truncated / out-of-bounds / integer-overflow / invalid-fd rejection.
 *  5. Abrupt client disconnect cleanup & clean reconnect (zero leaks under ASan/UBSan).
 *  6. LumeVideoTransport adapter wired into real LumeRtcTile ("cpu_shm") + LumeFramePool.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "lume_local_media_transport.h"
#include "lume_rtc_android.h"
#include "lume_rtc_wire.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

extern int (*lume_local_media_test_peer_uid_hook)(int client_fd, uid_t* out_uid);

static int g_failures = 0;

#define CHECK(expr)                                                               \
    do {                                                                          \
        if (!(expr)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            g_failures++;                                                         \
        }                                                                         \
    } while (0)

#if defined(__linux__)
#define TEST_SOCK_TYPE SOCK_SEQPACKET
#else
#define TEST_SOCK_TYPE SOCK_STREAM
#endif

static uint32_t g_sock_id = 1;

static void make_sock_path(char out[96], const char* tag) {
    const char* tmp = getenv("TMPDIR");
    if (tmp == NULL || tmp[0] == '\0' || strlen(tmp) > 48) {
        tmp = "/tmp";
    }
    snprintf(out, 96, "%s/lm_%s_%u_%u.sock", tmp, tag, (unsigned)(getpid() & 0xFFFFu), g_sock_id++);
    (void)unlink(out);
}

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

static void sleep_ms(unsigned ms) {
    sleep_us((uint64_t)ms * 1000u);
}

#include "wait_for.h"

/* Synthetic valid H.264 / H.265 Annex-B access units. */
static const uint8_t k_h264_idr[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0, 0, 1, 0x68, 0xEE, 0, 0, 1, 0x65, 0x88, 0xAA};
static const uint8_t k_h264_p[] = {0, 0, 0, 1, 0x41, 0x9A, 0xBB, 0xCC};
static const uint8_t k_h265_idr[] = {0, 0, 0, 1, 0x40, 0x01, 0x0C, 0, 0, 1, 0x42, 0x01, 0x01,
                                     0, 0, 1, 0x44, 0x01, 0xC1, 0, 0, 1, 0x26, 0x01, 0xAF, 0x55};
static const uint8_t k_h265_p[] = {0, 0, 0, 1, 0x02, 0x01, 0xD0, 0x66};

typedef struct RecvLog {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint64_t seqs[64];
    uint64_t cap_ts[64];
    uint64_t media_pts[64];
    size_t lens[64];
    uint8_t first_byte[64];
    uint8_t last_byte[64];
    uint32_t count;
    bool block_on_first;
    bool blocked_inside;
    bool release_block;
} RecvLog;

static int log_pts_sink(void* ctx, uint64_t seq, uint64_t cap_ts, uint64_t media_pts,
                        const uint8_t* au, size_t len) {
    RecvLog* l = ctx;
    pthread_mutex_lock(&l->mu);
    if (l->count < 64u) {
        uint32_t i = l->count;
        l->seqs[i] = seq;
        l->cap_ts[i] = cap_ts;
        l->media_pts[i] = media_pts;
        l->lens[i] = len;
        l->first_byte[i] = len > 0 ? au[0] : 0;
        l->last_byte[i] = len > 0 ? au[len - 1] : 0;
    }
    l->count++;
    pthread_cond_broadcast(&l->cv);
    if (l->block_on_first && l->count == 1u) {
        l->blocked_inside = true;
        pthread_cond_broadcast(&l->cv);
        while (!l->release_block) {
            pthread_cond_wait(&l->cv, &l->mu);
        }
    }
    pthread_mutex_unlock(&l->mu);
    return 0;
}

static bool log_has_count(RecvLog* l, uint32_t want) {
    pthread_mutex_lock(&l->mu);
    bool ok = l->count >= want;
    pthread_mutex_unlock(&l->mu);
    return ok;
}

static bool log_is_blocked(RecvLog* l) {
    pthread_mutex_lock(&l->mu);
    bool b = l->blocked_inside;
    pthread_mutex_unlock(&l->mu);
    return b;
}

static bool wait_tile_frame(LumeRtcTile* tile, LumeFrameDescriptor* d, LumeFrameToken* tok) {
    uint64_t end = now_us() + 2000000u;
    while (now_us() < end) {
        if (lume_rtc_tile_consume_latest_ahb(tile, d, tok) == 1) {
            return true;
        }
        sleep_us(1000u);
    }
    return false;
}

static void test_normal_h264_h265_and_pts(void) {
    char path[96];
    make_sock_path(path, "norm");

    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof rcfg);
    rcfg.socket_path = path;
    rcfg.tile_id = 3u;
    rcfg.codec = LUME_CODEC_ANY;
    rcfg.ring_slots = 8u;
    rcfg.max_au_bytes = 64u * 1024u;

    LumeLocalMediaReceiver* rx = NULL;
    CHECK(lume_local_media_receiver_create(&rcfg, &rx) == 0);

    RecvLog log;
    memset(&log, 0, sizeof log);
    pthread_mutex_init(&log.mu, NULL);
    pthread_cond_init(&log.cv, NULL);
    CHECK(lume_local_media_receiver_start_pts(rx, log_pts_sink, &log) == 0);

    /* 1. H.264 sender with real OS same-UID authentication. */
    LumeLocalMediaSenderConfig scfg;
    memset(&scfg, 0, sizeof scfg);
    scfg.socket_path = path;
    scfg.tile_id = 3u;
    scfg.codec = LUME_CODEC_H264;
    scfg.ring_slots = 4u;
    scfg.slot_bytes = 4096u;

    LumeLocalMediaSender* tx = NULL;
    CHECK(lume_local_media_sender_connect(&scfg, &tx) == 0);
    CHECK(lume_local_media_sender_send_au(tx, 10u, 100000u, 777000111ull, k_h264_idr, sizeof k_h264_idr,
                                          LUME_LOCAL_MEDIA_FLAG_KEY) == 0);
    CHECK(lume_local_media_sender_send_au(tx, 11u, 116667u, 777033444ull, k_h264_p, sizeof k_h264_p, 0u) == 0);

    WAIT_FOR(log_has_count(&log, 2u));
    CHECK(log.seqs[0] == 10u && log.cap_ts[0] == 100000u && log.media_pts[0] == 777000111ull);
    CHECK(log.lens[0] == sizeof k_h264_idr && log.last_byte[0] == 0xAA);
    CHECK(log.seqs[1] == 11u && log.cap_ts[1] == 116667u && log.media_pts[1] == 777033444ull);
    CHECK(log.lens[1] == sizeof k_h264_p && log.last_byte[1] == 0xCC);

    /* Key-frame request channel receiver -> sender. */
    lume_local_media_receiver_request_idr(rx, 3u, LUME_QOS_IDR_RESUME, 2u);
    LumeLocalMediaKeyRequest kr;
    memset(&kr, 0, sizeof kr);
    CHECK(lume_local_media_sender_poll_key_request(tx, &kr, 1000) == 1);
    CHECK(kr.tile_id == 3u && kr.reason == LUME_QOS_IDR_RESUME && kr.attempt == 2u);
    lume_local_media_sender_close(tx);

    /* 2. H.265 sender reconnects to the same receiver cleanly. */
    scfg.codec = LUME_CODEC_H265;
    CHECK(lume_local_media_sender_connect(&scfg, &tx) == 0);
    CHECK(lume_local_media_sender_send_au(tx, 20u, 200000u, 888000222ull, k_h265_idr, sizeof k_h265_idr,
                                          LUME_LOCAL_MEDIA_FLAG_KEY) == 0);
    CHECK(lume_local_media_sender_send_au(tx, 21u, 216667u, 888033555ull, k_h265_p, sizeof k_h265_p, 0u) == 0);
    WAIT_FOR(log_has_count(&log, 4u));
    CHECK(log.seqs[2] == 20u && log.media_pts[2] == 888000222ull && log.last_byte[2] == 0x55);
    CHECK(log.seqs[3] == 21u && log.media_pts[3] == 888033555ull && log.last_byte[3] == 0x66);
    lume_local_media_sender_close(tx);

    LumeLocalMediaReceiverStats st;
    lume_local_media_receiver_get_stats(rx, &st);
    CHECK(st.connections_accepted == 2u && st.auth_rejected == 0u);
    CHECK(st.aus_received == 4u && st.aus_delivered == 4u);
    CHECK(st.rejected_malformed == 0u && st.rejected_bounds == 0u && st.rejected_oversize == 0u);

    lume_local_media_receiver_destroy(rx);
    pthread_cond_destroy(&log.cv);
    pthread_mutex_destroy(&log.mu);
}

static int foreign_uid_hook(int client_fd, uid_t* out_uid) {
    (void)client_fd;
    *out_uid = geteuid() + 1u;
    return 0;
}

static void test_peer_uid_auth_rejection(void) {
    char path[96];
    make_sock_path(path, "auth");

    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof rcfg);
    rcfg.socket_path = path;
    rcfg.tile_id = 5u;
    rcfg.codec = LUME_CODEC_H264;

    LumeLocalMediaReceiver* rx = NULL;
    CHECK(lume_local_media_receiver_create(&rcfg, &rx) == 0);
    RecvLog log;
    memset(&log, 0, sizeof log);
    pthread_mutex_init(&log.mu, NULL);
    pthread_cond_init(&log.cv, NULL);
    CHECK(lume_local_media_receiver_start_pts(rx, log_pts_sink, &log) == 0);

    LumeLocalMediaSenderConfig scfg;
    memset(&scfg, 0, sizeof scfg);
    scfg.socket_path = path;
    scfg.tile_id = 5u;
    scfg.codec = LUME_CODEC_H264;

    /* Simulate different UID: must be rejected with -EACCES before any shm/AU exchange. */
    lume_local_media_test_peer_uid_hook = foreign_uid_hook;
    LumeLocalMediaSender* bad_tx = NULL;
    CHECK(lume_local_media_sender_connect(&scfg, &bad_tx) == -EACCES && bad_tx == NULL);

    LumeLocalMediaReceiverStats st;
    WAIT_FOR((lume_local_media_receiver_get_stats(rx, &st), st.auth_rejected == 1u));
    CHECK(st.connections_accepted == 0u && st.aus_delivered == 0u);

    /* Restore real OS peer credential check: same-UID client now succeeds. */
    lume_local_media_test_peer_uid_hook = NULL;
    LumeLocalMediaSender* good_tx = NULL;
    CHECK(lume_local_media_sender_connect(&scfg, &good_tx) == 0 && good_tx != NULL);
    CHECK(lume_local_media_sender_send_au(good_tx, 1u, 500u, 900u, k_h264_idr, sizeof k_h264_idr,
                                          LUME_LOCAL_MEDIA_FLAG_KEY) == 0);
    WAIT_FOR(log_has_count(&log, 1u));
    CHECK(log.seqs[0] == 1u && log.media_pts[0] == 900u);

    lume_local_media_sender_close(good_tx);
    lume_local_media_receiver_destroy(rx);
    pthread_cond_destroy(&log.cv);
    pthread_mutex_destroy(&log.mu);
}

static void test_slow_consumer_jumps_to_latest_idr(void) {
    char path[96];
    make_sock_path(path, "slow");

    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof rcfg);
    rcfg.socket_path = path;
    rcfg.tile_id = 7u;
    rcfg.codec = LUME_CODEC_H264;
    rcfg.ring_slots = 4u; /* Small bounded ring so slow consumer triggers overflow */
    rcfg.max_au_bytes = 4096u;

    LumeLocalMediaReceiver* rx = NULL;
    CHECK(lume_local_media_receiver_create(&rcfg, &rx) == 0);

    RecvLog log;
    memset(&log, 0, sizeof log);
    pthread_mutex_init(&log.mu, NULL);
    pthread_cond_init(&log.cv, NULL);
    log.block_on_first = true;
    CHECK(lume_local_media_receiver_start_pts(rx, log_pts_sink, &log) == 0);

    LumeLocalMediaSenderConfig scfg;
    memset(&scfg, 0, sizeof scfg);
    scfg.socket_path = path;
    scfg.tile_id = 7u;
    scfg.codec = LUME_CODEC_H264;
    scfg.ring_slots = 4u;
    scfg.slot_bytes = 4096u;

    LumeLocalMediaSender* tx = NULL;
    CHECK(lume_local_media_sender_connect(&scfg, &tx) == 0);

    /* Frame 1 blocks the consumer inside sink. */
    CHECK(lume_local_media_sender_send_au(tx, 1u, 1000u, 1000u, k_h264_idr, sizeof k_h264_idr,
                                          LUME_LOCAL_MEDIA_FLAG_KEY) == 0);
    WAIT_FOR(log_is_blocked(&log));

    /* Blast GOP 1 (seq 2..7) exceeding 4-slot queue, then fresh GOP 2 (IDR seq 8, P seq 9). */
    CHECK(lume_local_media_sender_send_au(tx, 2u, 2000u, 2000u, k_h264_idr, sizeof k_h264_idr,
                                          LUME_LOCAL_MEDIA_FLAG_KEY) == 0);
    for (uint64_t seq = 3u; seq <= 7u; ++seq) {
        CHECK(lume_local_media_sender_send_au(tx, seq, seq * 1000u, seq * 1000u, k_h264_p, sizeof k_h264_p, 0u) == 0);
    }
    CHECK(lume_local_media_sender_send_au(tx, 8u, 8000u, 80000u, k_h264_idr, sizeof k_h264_idr,
                                          LUME_LOCAL_MEDIA_FLAG_KEY) == 0);
    CHECK(lume_local_media_sender_send_au(tx, 9u, 9000u, 90000u, k_h264_p, sizeof k_h264_p, 0u) == 0);

    /* Wait until io_thread has received all 9 frames and jumped the ring to GOP 2. */
    LumeLocalMediaReceiverStats st;
    WAIT_FOR((lume_local_media_receiver_get_stats(rx, &st), st.aus_received == 9u));
    CHECK(st.dropped_old_frames >= 6u);
    CHECK(st.gop_jumps >= 1u);
    CHECK(st.queue_depth == 2u); /* Only [IDR 8, P 9] remain in bounded ring */

    /* Sender should also have received an IDR request when GOP 1 overflowed. */
    LumeLocalMediaKeyRequest kr;
    CHECK(lume_local_media_sender_poll_key_request(tx, &kr, 500) == 1);
    CHECK(kr.tile_id == 7u);

    /* Unblock consumer: must jump straight from seq 1 to seq 8 (IDR) and seq 9 (P), skipping 2..7! */
    pthread_mutex_lock(&log.mu);
    log.release_block = true;
    pthread_cond_broadcast(&log.cv);
    pthread_mutex_unlock(&log.mu);

    WAIT_FOR(log_has_count(&log, 3u));
    CHECK(log.seqs[0] == 1u);
    CHECK(log.seqs[1] == 8u && log.media_pts[1] == 80000u);
    CHECK(log.seqs[2] == 9u && log.media_pts[2] == 90000u);

    lume_local_media_sender_close(tx);
    lume_local_media_receiver_destroy(rx);
    pthread_cond_destroy(&log.cv);
    pthread_mutex_destroy(&log.mu);
}

static int raw_connect_and_read_auth(const char* path) {
    int fd = socket(AF_UNIX, TEST_SOCK_TYPE, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof addr.sun_path - 1);
    if (connect(fd, (struct sockaddr*)&addr, (socklen_t)sizeof addr) != 0) {
        close(fd);
        return -1;
    }
    LumeLocalMediaMsg auth;
    ssize_t got = recv(fd, &auth, sizeof auth, MSG_WAITALL);
    if (got != (ssize_t)sizeof auth || auth.type != LUME_LOCAL_MSG_AUTH_RESULT || (int32_t)auth.flags != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int raw_send_with_fd(int sock, const LumeLocalMediaMsg* msg, int pass_fd) {
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } ctl;
    struct iovec iov = {(void*)(uintptr_t)msg, sizeof *msg};
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    if (pass_fd >= 0) {
        memset(&ctl, 0, sizeof ctl);
        mh.msg_control = ctl.buf;
        mh.msg_controllen = sizeof ctl.buf;
        struct cmsghdr* c = CMSG_FIRSTHDR(&mh);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &pass_fd, sizeof(int));
    }
    return sendmsg(sock, &mh, 0) == (ssize_t)sizeof *msg ? 0 : -1;
}

static int make_small_shm(size_t size) {
    const char* tmp = getenv("TMPDIR");
    if (tmp == NULL || tmp[0] == '\0') {
        tmp = "/tmp";
    }
    char path[256];
    snprintf(path, sizeof path, "%s/lmt_test_shm_XXXXXX", tmp);
    int fd = mkstemp(path);
    if (fd >= 0) {
        (void)unlink(path);
        if (ftruncate(fd, (off_t)size) != 0) {
            close(fd);
            return -1;
        }
    }
    return fd;
}

static void test_malformed_bounds_and_abrupt_disconnect(void) {
    char path[96];
    make_sock_path(path, "bad");

    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof rcfg);
    rcfg.socket_path = path;
    rcfg.tile_id = 9u;
    rcfg.codec = LUME_CODEC_H264;
    rcfg.max_au_bytes = 2048u;

    LumeLocalMediaReceiver* rx = NULL;
    CHECK(lume_local_media_receiver_create(&rcfg, &rx) == 0);
    RecvLog log;
    memset(&log, 0, sizeof log);
    pthread_mutex_init(&log.mu, NULL);
    pthread_cond_init(&log.cv, NULL);
    CHECK(lume_local_media_receiver_start_pts(rx, log_pts_sink, &log) == 0);

    /* 1. Truncated message + abrupt disconnect. */
    int fd1 = raw_connect_and_read_auth(path);
    CHECK(fd1 >= 0);
    uint8_t trunc_bytes[12] = {0x31, 0x54, 0x4D, 0x4C, 1, 0, 3, 0, 9, 0, 0, 0};
    CHECK(send(fd1, trunc_bytes, sizeof trunc_bytes, 0) == (ssize_t)sizeof trunc_bytes);
    close(fd1);

    LumeLocalMediaReceiverStats st;
    WAIT_FOR((lume_local_media_receiver_get_stats(rx, &st), st.rejected_malformed >= 1u));

    /* 2. Valid HELLO with 4096-byte shm, then malicious out-of-bounds, overflow, mismatch, oversize AUs. */
    int fd2 = raw_connect_and_read_auth(path);
    CHECK(fd2 >= 0);
    int shm = make_small_shm(4096u);
    CHECK(shm >= 0);
    LumeLocalMediaMsg hello;
    memset(&hello, 0, sizeof hello);
    hello.magic = LUME_LOCAL_MEDIA_MAGIC;
    hello.version = LUME_LOCAL_MEDIA_VERSION;
    hello.type = LUME_LOCAL_MSG_HELLO;
    hello.tile_id = 9u;
    hello.codec = LUME_CODEC_H264;
    hello.au_len = 1024u;
    hello.seq = 4u;
    hello.shm_offset = 4096u;
    CHECK(raw_send_with_fd(fd2, &hello, shm) == 0);
    close(shm);

    /* 2a. Out-of-bounds offset + length (exceeds 4096). */
    LumeLocalMediaMsg m = {0};
    m.magic = LUME_LOCAL_MEDIA_MAGIC;
    m.version = LUME_LOCAL_MEDIA_VERSION;
    m.type = LUME_LOCAL_MSG_AU;
    m.tile_id = 9u;
    m.codec = LUME_CODEC_H264;
    m.au_len = 512u;
    m.seq = 1u;
    m.shm_offset = 3800u; /* 3800 + 512 > 4096 */
    CHECK(raw_send_with_fd(fd2, &m, -1) == 0);

    /* 2b. Integer wrap-around attack (UINT64_MAX - 10 + 100). */
    m.shm_offset = UINT64_MAX - 10u;
    m.au_len = 100u;
    CHECK(raw_send_with_fd(fd2, &m, -1) == 0);

    /* 2c. Oversize AU (> max_au_bytes 2048). */
    m.shm_offset = 0u;
    m.au_len = 3000u;
    CHECK(raw_send_with_fd(fd2, &m, -1) == 0);

    /* 2d. Wrong tile_id & wrong codec. */
    m.au_len = 32u;
    m.tile_id = 99u;
    CHECK(raw_send_with_fd(fd2, &m, -1) == 0);
    m.tile_id = 9u;
    m.codec = LUME_CODEC_H265;
    CHECK(raw_send_with_fd(fd2, &m, -1) == 0);

    /* 2e. Per-AU SCM_RIGHTS fd with out-of-bounds offset -> fd must be closed without leaking. */
    int bad_au_fd = make_small_shm(128u);
    CHECK(bad_au_fd >= 0);
    m.codec = LUME_CODEC_H264;
    m.shm_offset = 100u;
    m.au_len = 64u; /* 100 + 64 > 128 */
    CHECK(raw_send_with_fd(fd2, &m, bad_au_fd) == 0);
    close(bad_au_fd);

    /* 2f. Bad magic -> drops connection cleanly. */
    m.magic = 0xDEADBEEFu;
    CHECK(raw_send_with_fd(fd2, &m, -1) == 0);
    close(fd2);

    WAIT_FOR((lume_local_media_receiver_get_stats(rx, &st),
              st.rejected_bounds >= 3u && st.rejected_oversize >= 1u &&
                  st.rejected_mismatch >= 2u && st.rejected_malformed >= 2u));
    CHECK(st.aus_delivered == 0u);

    /* 3. Clean sender connects right after hostile peer and delivers normally. */
    LumeLocalMediaSenderConfig scfg = {
        .socket_path = path, .tile_id = 9u, .codec = LUME_CODEC_H264, .ring_slots = 4u, .slot_bytes = 2048u,
    };
    LumeLocalMediaSender* tx = NULL;
    CHECK(lume_local_media_sender_connect(&scfg, &tx) == 0);
    CHECK(lume_local_media_sender_send_au(tx, 42u, 42000u, 99942ull, k_h264_idr, sizeof k_h264_idr,
                                          LUME_LOCAL_MEDIA_FLAG_KEY) == 0);
    WAIT_FOR(log_has_count(&log, 1u));
    CHECK(log.seqs[0] == 42u && log.media_pts[0] == 99942ull);

    lume_local_media_sender_close(tx);
    lume_local_media_receiver_destroy(rx);
    pthread_cond_destroy(&log.cv);
    pthread_mutex_destroy(&log.mu);
}

static void test_video_transport_with_rtc_tile(void) {
    char path[96];
    make_sock_path(path, "tile");

    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof rcfg);
    rcfg.socket_path = path;
    rcfg.tile_id = 11u;
    rcfg.codec = LUME_CODEC_H264;
    LumeLocalMediaReceiver* rx = NULL;
    CHECK(lume_local_media_receiver_create(&rcfg, &rx) == 0);

    LumeVideoTransport vt;
    CHECK(lume_local_media_receiver_as_transport(rx, &vt) == 0);

    LumeRtcTileConfig tcfg;
    memset(&tcfg, 0, sizeof tcfg);
    tcfg.tile_id = 11u;
    tcfg.codec = LUME_CODEC_H264;
    tcfg.width = 640u;
    tcfg.height = 360u;
    tcfg.initial = LUME_TILE_FOCUS;
    tcfg.backend = "cpu_shm";

    LumeRtcTile* tile = NULL;
    CHECK(lume_rtc_tile_create_with_transport(&tcfg, &vt, &tile) == 0);
    CHECK(lume_rtc_tile_start(tile) == 0);

    LumeLocalMediaSenderConfig scfg = {
        .socket_path = path, .tile_id = 11u, .codec = LUME_CODEC_H264, .ring_slots = 4u, .slot_bytes = 4096u,
    };
    LumeLocalMediaSender* tx = NULL;
    CHECK(lume_local_media_sender_connect(&scfg, &tx) == 0);
    CHECK(lume_local_media_sender_send_au(tx, 1u, 10000u, 555000u, k_h264_idr, sizeof k_h264_idr,
                                          LUME_LOCAL_MEDIA_FLAG_KEY) == 0);
    CHECK(lume_local_media_sender_send_au(tx, 2u, 26667u, 588000u, k_h264_p, sizeof k_h264_p, 0u) == 0);

    LumeFrameDescriptor d;
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    CHECK(wait_tile_frame(tile, &d, &tok));
    CHECK(d.tile_id == 11u && d.handle_kind == LUME_HANDLE_CPU_SHM && d.native_handle >= 0);
    CHECK(d.width == 640u && d.height == 360u && (d.frame_seq == 1u || d.frame_seq == 2u));
    CHECK(lume_rtc_tile_release_frame(tile, tok) == 0);

    /* Ensure hidden pauses local media delivery without breaking session. */
    lume_rtc_tile_set_visibility(tile, LUME_TILE_HIDDEN);
    sleep_ms(20);
    CHECK(lume_local_media_sender_send_au(tx, 3u, 43333u, 621000u, k_h264_p, sizeof k_h264_p, 0u) == 0);
    LumeLocalMediaReceiverStats st;
    WAIT_FOR((lume_local_media_receiver_get_stats(rx, &st), st.aus_hidden >= 1u));

    lume_local_media_sender_close(tx);
    CHECK(lume_rtc_tile_destroy(tile) == 0);
    lume_local_media_receiver_destroy(rx);
}

int main(void) {
    test_normal_h264_h265_and_pts();
    test_peer_uid_auth_rejection();
    test_slow_consumer_jumps_to_latest_idr();
    test_malformed_bounds_and_abrupt_disconnect();
    test_video_transport_with_rtc_tile();

    if (g_failures != 0) {
        fprintf(stderr, "test_local_media_transport: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_local_media_transport: ALL PASSED\n");
    return 0;
}
