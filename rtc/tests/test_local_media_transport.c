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

#if defined(__linux__)
#include <linux/memfd.h>
#include <sys/syscall.h>
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001u
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002u
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif
#ifndef F_SEAL_SEAL
#define F_SEAL_SEAL 0x0001
#endif
#ifndef F_SEAL_SHRINK
#define F_SEAL_SHRINK 0x0002
#endif
#ifndef F_SEAL_GROW
#define F_SEAL_GROW 0x0004
#endif
#endif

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
    scfg.ring_slots = 12u; /* Larger than 9-frame burst to isolate receiver ring overflow */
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
#if defined(__linux__)
    int fd = -1;
#if defined(__ANDROID__)
    fd = (int)syscall(__NR_memfd_create, "lmt-test-shm", (unsigned int)(MFD_CLOEXEC | MFD_ALLOW_SEALING));
#else
    fd = memfd_create("lmt-test-shm", MFD_CLOEXEC | MFD_ALLOW_SEALING);
#endif
    if (fd < 0) {
        return -1;
    }
    if (ftruncate(fd, (off_t)size) != 0 ||
        fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) != 0) {
        close(fd);
        return -1;
    }
    return fd;
#else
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
#endif
}

static int raw_send_with_many_fds(int sock, const LumeLocalMediaMsg* msg, const int* fds, size_t nfds) {
    size_t payload_bytes = nfds * sizeof(int);
    size_t ctl_bytes = CMSG_SPACE(payload_bytes);
    char* ctl_buf = calloc(1, ctl_bytes);
    if (ctl_buf == NULL) {
        return -1;
    }
    struct iovec iov = {(void*)(uintptr_t)msg, sizeof *msg};
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctl_buf;
    mh.msg_controllen = (socklen_t)ctl_bytes;
    struct cmsghdr* c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = (socklen_t)CMSG_LEN(payload_bytes);
    memcpy(CMSG_DATA(c), fds, payload_bytes);
    ssize_t rc = sendmsg(sock, &mh, 0);
    free(ctl_buf);
    return rc == (ssize_t)sizeof *msg ? 0 : -1;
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
    m.shm_offset = 3800u; /* 3800 + 16 + 512 > 4096 */
    m.expected_gen = 2u;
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

    /* 2e. Odd or zero seqlock expected_gen -> rejected as malformed. */
    m.codec = LUME_CODEC_H264;
    m.shm_offset = 0u;
    m.au_len = 32u;
    m.expected_gen = 3u;
    CHECK(raw_send_with_fd(fd2, &m, -1) == 0);
    m.expected_gen = 0u;
    CHECK(raw_send_with_fd(fd2, &m, -1) == 0);

    /* 2f. Per-AU SCM_RIGHTS fd with out-of-bounds offset -> fd must be closed without leaking. */
    int bad_au_fd = make_small_shm(128u);
    CHECK(bad_au_fd >= 0);
    m.shm_offset = 100u;
    m.au_len = 64u; /* 100 + 64 > 128 */
    m.expected_gen = 0u;
    CHECK(raw_send_with_fd(fd2, &m, bad_au_fd) == 0);
    close(bad_au_fd);

    /* 2g. Bad magic -> drops connection cleanly. */
    m.magic = 0xDEADBEEFu;
    CHECK(raw_send_with_fd(fd2, &m, -1) == 0);
    close(fd2);

    /* Drain all fd2 rejections before connecting fd3 so io_main does not replace fd2 early. */
    WAIT_FOR((lume_local_media_receiver_get_stats(rx, &st),
              st.rejected_bounds >= 3u && st.rejected_oversize >= 1u &&
                  st.rejected_mismatch >= 2u && st.rejected_malformed >= 4u));
    uint64_t malformed_before_fd3 = st.rejected_malformed;

    /* 2h. Excess SCM_RIGHTS fds (> 8) -> cleanly closed & rejected without fd leak. */
    int fd3 = raw_connect_and_read_auth(path);
    CHECK(fd3 >= 0);
    int flood_fds[10];
    int base_fd = make_small_shm(4096u);
    CHECK(base_fd >= 0);
    for (int i = 0; i < 10; ++i) {
        flood_fds[i] = base_fd;
    }
    CHECK(raw_send_with_many_fds(fd3, &hello, flood_fds, 10u) == 0);
    close(base_fd);
    close(fd3);

    WAIT_FOR((lume_local_media_receiver_get_stats(rx, &st),
              st.rejected_malformed > malformed_before_fd3 && st.rejected_malformed >= 5u));
    CHECK(st.aus_delivered == 0u);

#if defined(__linux__)
    /* 2i. Linux-only: unsealed memfd and unsealed regular file in HELLO MUST be rejected
     * (prevents peer ftruncate SIGBUS via F_GET_SEALS & F_SEAL_SHRINK check). */
    int fd4 = raw_connect_and_read_auth(path);
    CHECK(fd4 >= 0);
#if defined(__ANDROID__)
    int unsealed = (int)syscall(__NR_memfd_create, "lmt-unsealed", (unsigned int)MFD_CLOEXEC);
#else
    int unsealed = memfd_create("lmt-unsealed", MFD_CLOEXEC);
#endif
    CHECK(unsealed >= 0 && ftruncate(unsealed, 4096) == 0);
    uint64_t bounds_before = st.rejected_bounds;
    CHECK(raw_send_with_fd(fd4, &hello, unsealed) == 0);
    close(unsealed);
    close(fd4);
    WAIT_FOR((lume_local_media_receiver_get_stats(rx, &st), st.rejected_bounds > bounds_before));

    /* Also verify a regular non-memfd file (F_GET_SEALS returns -1/EINVAL) is rejected. */
    int fd5 = raw_connect_and_read_auth(path);
    CHECK(fd5 >= 0);
    const char* td = getenv("TMPDIR");
    if (td == NULL || td[0] == '\0') {
        td = "/tmp";
    }
    char tmp_path[256];
    snprintf(tmp_path, sizeof tmp_path, "%s/lmt_unsealed_XXXXXX", td);
    int reg_fd = mkstemp(tmp_path);
    if (reg_fd >= 0) {
        (void)unlink(tmp_path);
        CHECK(ftruncate(reg_fd, 4096) == 0);
        bounds_before = st.rejected_bounds;
        CHECK(raw_send_with_fd(fd5, &hello, reg_fd) == 0);
        close(reg_fd);
        close(fd5);
        WAIT_FOR((lume_local_media_receiver_get_stats(rx, &st), st.rejected_bounds > bounds_before));
    } else {
        close(fd5);
    }
#endif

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

    /* P1-4 regression: verify decoupled media_pts_us flows end-to-end through LumeVideoTransport.start_pts! */
    CHECK(lume_local_media_sender_send_au(tx, 1u, 10000u, 555000u, k_h264_idr, sizeof k_h264_idr,
                                          LUME_LOCAL_MEDIA_FLAG_KEY) == 0);
    LumeFrameDescriptor d;
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    CHECK(wait_tile_frame(tile, &d, &tok));
    CHECK(d.tile_id == 11u && d.handle_kind == LUME_HANDLE_CPU_SHM && d.native_handle >= 0);
    CHECK(d.width == 640u && d.height == 360u && d.frame_seq == 1u);
    CHECK(d.capture_ts_us == 10000u && d.media_pts_us == 555000u && d.media_pts_us != d.capture_ts_us);
    CHECK(lume_rtc_tile_release_frame(tile, tok) == 0);

    CHECK(lume_local_media_sender_send_au(tx, 2u, 26667u, 588000u, k_h264_p, sizeof k_h264_p, 0u) == 0);
    CHECK(wait_tile_frame(tile, &d, &tok));
    CHECK(d.frame_seq == 2u && d.capture_ts_us == 26667u && d.media_pts_us == 588000u);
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

typedef struct PatternCheckLog {
    pthread_mutex_t mu;
    uint32_t delivered;
    uint32_t torn_count;
    uint64_t last_seq;
    bool slow_sink;
} PatternCheckLog;

static int pattern_pts_sink(void* ctx, uint64_t seq, uint64_t cap_ts, uint64_t media_pts,
                            const uint8_t* au, size_t len) {
    (void)cap_ts;
    (void)media_pts;
    PatternCheckLog* l = ctx;
    uint8_t expect = (uint8_t)((seq * 37u) ^ 0x5Au);
    bool torn = (len < sizeof k_h264_idr + 64u);
    if (!torn) {
        size_t hdr_len = (au[4] == 0x67) ? sizeof k_h264_idr : sizeof k_h264_p;
        for (size_t i = hdr_len; i < len; ++i) {
            if (au[i] != expect) {
                torn = true;
                break;
            }
        }
    }
    if (l->slow_sink && (seq & 3u) == 0u) {
        sleep_us(200u);
    }
    pthread_mutex_lock(&l->mu);
    l->delivered++;
    if (torn) {
        l->torn_count++;
    }
    l->last_seq = seq;
    pthread_mutex_unlock(&l->mu);
    return 0;
}

static bool pattern_last_seq_at_least(PatternCheckLog* l, uint64_t want) {
    pthread_mutex_lock(&l->mu);
    bool ok = l->last_seq >= want;
    pthread_mutex_unlock(&l->mu);
    return ok;
}

static void test_seqlock_lapped_ring_never_delivers_torn_data(void) {
    char path[96];
    make_sock_path(path, "seqlock");

    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof rcfg);
    rcfg.socket_path = path;
    rcfg.tile_id = 13u;
    rcfg.codec = LUME_CODEC_H264;
    rcfg.ring_slots = 4u;
    rcfg.max_au_bytes = 4096u;

    LumeLocalMediaReceiver* rx = NULL;
    CHECK(lume_local_media_receiver_create(&rcfg, &rx) == 0);

    /* Part A: Deterministic raw seqlock mismatch (lapped even gen + mid-write odd gen). */
    RecvLog log;
    memset(&log, 0, sizeof log);
    pthread_mutex_init(&log.mu, NULL);
    pthread_cond_init(&log.cv, NULL);
    CHECK(lume_local_media_receiver_start_pts(rx, log_pts_sink, &log) == 0);

    int raw_fd = raw_connect_and_read_auth(path);
    CHECK(raw_fd >= 0);
    int shm = make_small_shm(4096u);
    CHECK(shm >= 0);
    uint8_t* map = mmap(NULL, 4096u, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0);
    CHECK(map != MAP_FAILED);

    LumeLocalMediaMsg hello = {0};
    hello.magic = LUME_LOCAL_MEDIA_MAGIC;
    hello.version = LUME_LOCAL_MEDIA_VERSION;
    hello.type = LUME_LOCAL_MSG_HELLO;
    hello.tile_id = 13u;
    hello.codec = LUME_CODEC_H264;
    hello.au_len = 4096u - LUME_LOCAL_MEDIA_SLOT_HDR_BYTES;
    hello.seq = 1u;
    hello.shm_offset = 4096u;
    CHECK(raw_send_with_fd(raw_fd, &hello, shm) == 0);
    close(shm);

    LumeLocalMediaSlotHdr* hdr = (LumeLocalMediaSlotHdr*)(void*)map;
    uint8_t* payload = map + LUME_LOCAL_MEDIA_SLOT_HDR_BYTES;
    memcpy(payload, k_h264_idr, sizeof k_h264_idr);

    /* 1. Writer already lapped slot to gen=4 while message references gen=2 -> MUST drop & request IDR. */
    hdr->au_len = (uint32_t)sizeof k_h264_idr;
    __atomic_store_n(&hdr->gen, 4u, __ATOMIC_RELEASE);
    LumeLocalMediaMsg au_msg = {0};
    au_msg.magic = LUME_LOCAL_MEDIA_MAGIC;
    au_msg.version = LUME_LOCAL_MEDIA_VERSION;
    au_msg.type = LUME_LOCAL_MSG_AU;
    au_msg.tile_id = 13u;
    au_msg.codec = LUME_CODEC_H264;
    au_msg.au_len = (uint32_t)sizeof k_h264_idr;
    au_msg.seq = 1u;
    au_msg.shm_offset = 0u;
    au_msg.expected_gen = 2u;
    CHECK(raw_send_with_fd(raw_fd, &au_msg, -1) == 0);

    LumeLocalMediaReceiverStats st;
    WAIT_FOR((lume_local_media_receiver_get_stats(rx, &st), st.dropped_lapped_frames >= 1u));
    CHECK(log.count == 0u);

    /* Expect KEY_REQUEST back on socket after lap. */
    LumeLocalMediaMsg kr_msg;
    CHECK(recv(raw_fd, &kr_msg, sizeof kr_msg, MSG_WAITALL) == (ssize_t)sizeof kr_msg);
    CHECK(kr_msg.type == LUME_LOCAL_MSG_KEY_REQUEST && kr_msg.tile_id == 13u);

    /* 2. Writer currently mid-write (odd gen=5) while message says gen=4 -> MUST drop cleanly. */
    __atomic_store_n(&hdr->gen, 5u, __ATOMIC_RELEASE);
    au_msg.seq = 2u;
    au_msg.expected_gen = 4u;
    CHECK(raw_send_with_fd(raw_fd, &au_msg, -1) == 0);
    WAIT_FOR((lume_local_media_receiver_get_stats(rx, &st), st.dropped_lapped_frames >= 2u));
    CHECK(log.count == 0u);

    /* 3. Subsequent P-frame with valid gen=6 is STILL gated until a fresh IDR arrives. */
    memcpy(payload, k_h264_p, sizeof k_h264_p);
    hdr->au_len = (uint32_t)sizeof k_h264_p;
    __atomic_store_n(&hdr->gen, 6u, __ATOMIC_RELEASE);
    au_msg.seq = 3u;
    au_msg.au_len = (uint32_t)sizeof k_h264_p;
    au_msg.expected_gen = 6u;
    CHECK(raw_send_with_fd(raw_fd, &au_msg, -1) == 0);
    WAIT_FOR((lume_local_media_receiver_get_stats(rx, &st), st.aus_received >= 1u));
    CHECK(log.count == 0u);

    /* 4. Fresh IDR with matching gen=8 recovers cleanly and delivers intact. */
    memcpy(payload, k_h264_idr, sizeof k_h264_idr);
    hdr->au_len = (uint32_t)sizeof k_h264_idr;
    __atomic_store_n(&hdr->gen, 8u, __ATOMIC_RELEASE);
    au_msg.seq = 4u;
    au_msg.au_len = (uint32_t)sizeof k_h264_idr;
    au_msg.media_pts_us = 444000u;
    au_msg.expected_gen = 8u;
    CHECK(raw_send_with_fd(raw_fd, &au_msg, -1) == 0);
    WAIT_FOR(log_has_count(&log, 1u));
    CHECK(log.seqs[0] == 4u && log.media_pts[0] == 444000u && log.last_byte[0] == 0xAA);

    munmap(map, 4096u);
    close(raw_fd);
    lume_local_media_receiver_stop(rx);

    /* P2-2 regression: stop() cleared queue & wake pipe; restart works cleanly for burst stress. */
    lume_local_media_receiver_get_stats(rx, &st);
    CHECK(st.queue_depth == 0u);

    /* Part B: High-frequency 2-slot ring burst lap stress -> ZERO torn bytes ever delivered! */
    PatternCheckLog plog;
    memset(&plog, 0, sizeof plog);
    pthread_mutex_init(&plog.mu, NULL);
    plog.slow_sink = true;
    CHECK(lume_local_media_receiver_start_pts(rx, pattern_pts_sink, &plog) == 0);

    LumeLocalMediaSenderConfig scfg = {
        .socket_path = path, .tile_id = 13u, .codec = LUME_CODEC_H264,
        .ring_slots = 2u, /* Deliberately tiny ring to maximize seqlock lap contention */
        .slot_bytes = 3072u,
    };
    LumeLocalMediaSender* tx = NULL;
    CHECK(lume_local_media_sender_connect(&scfg, &tx) == 0);

    /* Initial calm IDR(1) establishes baseline delivery before blasting the 2-slot ring. */
    uint8_t frame_buf[2048];
    memcpy(frame_buf, k_h264_idr, sizeof k_h264_idr);
    memset(frame_buf + sizeof k_h264_idr, (int)((1u * 37u) ^ 0x5Au), sizeof frame_buf - sizeof k_h264_idr);
    CHECK(lume_local_media_sender_send_au(tx, 1u, 1000u, 16667u, frame_buf, sizeof frame_buf,
                                          LUME_LOCAL_MEDIA_FLAG_KEY) == 0);
    WAIT_FOR(pattern_last_seq_at_least(&plog, 1u));

    /* Blast 400 frames back-to-back into a 2-slot ring: sender WILL lap slots; zero torn bytes may pass! */
    for (uint64_t seq = 2u; seq <= 401u; ++seq) {
        bool is_key = ((seq - 1u) % 20u) == 0u;
        size_t hdr_len = is_key ? sizeof k_h264_idr : sizeof k_h264_p;
        memcpy(frame_buf, is_key ? k_h264_idr : k_h264_p, hdr_len);
        memset(frame_buf + hdr_len, (int)((seq * 37u) ^ 0x5Au), sizeof frame_buf - hdr_len);
        CHECK(lume_local_media_sender_send_au(tx, seq, seq * 1000u, seq * 16667u, frame_buf, sizeof frame_buf,
                                              is_key ? LUME_LOCAL_MEDIA_FLAG_KEY : 0u) == 0);
    }
    /* Send a calm final IDR so receiver reliably settles and delivers seq 402. */
    sleep_ms(30);
    memcpy(frame_buf, k_h264_idr, sizeof k_h264_idr);
    memset(frame_buf + sizeof k_h264_idr, (int)((402u * 37u) ^ 0x5Au), sizeof frame_buf - sizeof k_h264_idr);
    CHECK(lume_local_media_sender_send_au(tx, 402u, 402000u, 4020000u, frame_buf, sizeof frame_buf,
                                          LUME_LOCAL_MEDIA_FLAG_KEY) == 0);

    WAIT_FOR(pattern_last_seq_at_least(&plog, 402u));
    pthread_mutex_lock(&plog.mu);
    CHECK(plog.torn_count == 0u);
    CHECK(plog.delivered >= 2u);
    pthread_mutex_unlock(&plog.mu);
    lume_local_media_receiver_get_stats(rx, &st);
    CHECK(st.dropped_lapped_frames >= 1u);

    lume_local_media_sender_close(tx);
    lume_local_media_receiver_destroy(rx);
    pthread_mutex_destroy(&plog.mu);
    pthread_cond_destroy(&log.cv);
    pthread_mutex_destroy(&log.mu);
}

int main(void) {
    test_normal_h264_h265_and_pts();
    test_peer_uid_auth_rejection();
    test_slow_consumer_jumps_to_latest_idr();
    test_malformed_bounds_and_abrupt_disconnect();
    test_video_transport_with_rtc_tile();
    test_seqlock_lapped_ring_never_delivers_torn_data();

    if (g_failures != 0) {
        fprintf(stderr, "test_local_media_transport: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_local_media_transport: ALL PASSED\n");
    return 0;
}
