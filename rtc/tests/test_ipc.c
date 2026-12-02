/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Unit tests for the rtc/ IPC edges (Linux): wire.c fd hygiene, the ingress
 * bridge's duplicate-seq and release-backlog paths, and the decode worker's
 * seq rules. The test plays the peer on the other end of each socket.
 *
 * usage: test_ipc <path to lume-decode-worker>
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "lume_frame_ingress.h"
#include "lume_ingress_bridge.h"
#include "lume_rtc_wire.h"

extern char** environ;

static int g_failures;

#define CHECK(expr)                                                                \
    do {                                                                           \
        if (!(expr)) {                                                             \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

#define TILE 9u
#define W 64u
#define H 64u
#define JUNK_SEQ UINT64_MAX

static int count_fds(void) {
    int n = 0;
    DIR* d = opendir("/proc/self/fd");
    if (d == NULL) {
        return -1;
    }
    while (readdir(d) != NULL) {
        n++;
    }
    closedir(d);
    return n;
}

static int make_nv12_memfd(void) {
    int fd = memfd_create("lume-test-frame", MFD_CLOEXEC);
    if (fd >= 0 && ftruncate(fd, (off_t)W * H * 3 / 2) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Sends one FRAME as the worker would, passing a fresh memfd; returns 0/-errno. */
static int send_frame(int fd, uint64_t seq) {
    LumeWireFrame m;
    memset(&m, 0, sizeof m);
    lume_wire_hdr(&m.h, LUME_WIRE_FRAME, TILE, seq);
    m.capture_ts_us = m.decode_done_ts_us = lume_wire_now_us();
    m.width = W;
    m.height = H;
    m.stride[0] = m.stride[1] = W;
    m.offset[1] = W * H;
    m.format = LUME_FMT_NV12;
    m.handle_kind = LUME_HANDLE_CPU_SHM;
    int buf = make_nv12_memfd();
    if (buf < 0) {
        return -errno;
    }
    int rc = lume_wire_send(fd, &m, sizeof m, buf);
    close(buf); /* the receiver now holds its own reference */
    return rc;
}

static LumeIngressBridgeStats bstats(LumeIngressBridge* b) {
    LumeIngressBridgeStats s;
    lume_ingress_bridge_get_stats(b, &s);
    return s;
}

/* Polls bridge stats until field >= want or ~2 s pass. */
#define WAIT_STAT(b, field, want)                                                  \
    do {                                                                           \
        for (int i_ = 0; i_ < 400 && bstats(b).field < (want); ++i_) {             \
            usleep(5000);                                                          \
        }                                                                          \
    } while (0)

/* Reads RELEASE messages until `seq` shows up, EOF, or timeout. Junk filler
 * (JUNK_SEQ) is skipped. Returns how many RELEASEs for `seq` were seen. */
static int read_releases(int fd, uint64_t seq, int timeout_ms, bool until_eof) {
    int seen = 0;
    uint64_t deadline = lume_wire_now_us() + (uint64_t)timeout_ms * 1000u;
    while (lume_wire_now_us() < deadline) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 20) <= 0) {
            continue;
        }
        LumeWireRelease m;
        ssize_t n = lume_wire_recv(fd, &m, sizeof m, NULL, MSG_DONTWAIT);
        if (n == 0) {
            break;
        }
        if (n == (ssize_t)sizeof m && m.h.type == LUME_WIRE_RELEASE && m.h.seq == seq) {
            seen++;
            if (!until_eof) {
                break;
            }
        }
    }
    return seen;
}

/* ---- wire.c ------------------------------------------------------------------ */

static void send_zero_byte_with_fd(int sock) {
    int fd = make_nv12_memfd();
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } ctl;
    memset(&ctl, 0, sizeof ctl);
    struct iovec iov = {NULL, 0};
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctl.buf;
    mh.msg_controllen = sizeof ctl.buf;
    struct cmsghdr* c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    CHECK(sendmsg(sock, &mh, MSG_DONTWAIT | MSG_NOSIGNAL) == 0);
    close(fd);
}

static void test_zero_byte_scm_rights(void) {
    int sp[2];
    CHECK(lume_wire_socketpair(sp) == 0);
    int fds0 = count_fds();

    send_zero_byte_with_fd(sp[0]);
    uint8_t buf[64];
    int got = 12345;
    CHECK(lume_wire_recv(sp[1], buf, sizeof buf, &got, MSG_DONTWAIT) == -EPROTO);
    CHECK(got == -1);
    CHECK(count_fds() == fds0); /* the passed fd was closed, not leaked */

    /* The bridge must neither leak it nor take it for the worker hanging up. */
    LumeFramePool* pool = NULL;
    LumeIngressBridge* b = NULL;
    CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    CHECK(lume_ingress_bridge_start(pool, TILE, sp[1], &b) == 0);
    send_zero_byte_with_fd(sp[0]);
    CHECK(send_frame(sp[0], 1) == 0);
    WAIT_STAT(b, frames_submitted, 1u);
    LumeIngressBridgeStats s = bstats(b);
    CHECK(s.frames_submitted == 1);
    CHECK(s.dropped_invalid == 1);
    CHECK(s.worker_eof == 0);

    lume_ingress_bridge_stop(b);
    lume_frame_pool_destroy(pool);
    CHECK(read_releases(sp[0], 1, 1000, false) == 1);
    CHECK(lume_ingress_bridge_destroy(b) == 0);
    close(sp[0]);
    CHECK(count_fds() == fds0 - 2); /* sp[1] (and the bridge's eventfd) closed by destroy */
}

/* ---- bridge: duplicate seq ----------------------------------------------------- */

static void test_bridge_duplicate_seq(void) {
    int sp[2];
    CHECK(lume_wire_socketpair(sp) == 0);
    int fds0 = count_fds();
    LumeFramePool* pool = NULL;
    LumeIngressBridge* b = NULL;
    CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    CHECK(lume_ingress_bridge_start(pool, TILE, sp[1], &b) == 0);
    int fds_running = count_fds();

    CHECK(send_frame(sp[0], 5) == 0);
    WAIT_STAT(b, frames_submitted, 1u);
    CHECK(send_frame(sp[0], 5) == 0); /* same seq while the first is still in the pool */
    WAIT_STAT(b, dropped_invalid, 1u);
    LumeIngressBridgeStats s = bstats(b);
    CHECK(s.frames_submitted == 1);
    CHECK(s.dropped_invalid == 1);
    CHECK(s.outstanding == 1);
    CHECK(count_fds() == fds_running + 1); /* only the first frame's fd is held */

    LumeFrameDescriptor d;
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_consume_latest(pool, &d, &tok) == LUME_POOL_OK);
    CHECK(d.frame_seq == 5);
    CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);
    /* Exactly one RELEASE: the duplicate must not free the live frame's buffer. */
    lume_ingress_bridge_stop(b);
    lume_frame_pool_destroy(pool);
    CHECK(lume_ingress_bridge_destroy(b) == 0);
    CHECK(read_releases(sp[0], 5, 300, true) == 1);
    close(sp[0]);
    CHECK(count_fds() == fds0 - 2);
}

/* ---- bridge: EAGAIN backlog ----------------------------------------------------- */

/* Shrinks the bridge end's send buffer and fills it with junk the bridge never
 * sees, so the next RELEASE hits EAGAIN. Returns the number of junk messages. */
static int fill_send_buffer(int bridge_end) {
    int one = 1;
    CHECK(setsockopt(bridge_end, SOL_SOCKET, SO_SNDBUF, &one, sizeof one) == 0);
    int k = 0;
    LumeWireRelease junk;
    lume_wire_hdr(&junk.h, LUME_WIRE_RELEASE, TILE, JUNK_SEQ);
    while (k < 100000 && lume_wire_send(bridge_end, &junk, sizeof junk, -1) == 0) {
        k++;
    }
    return k;
}

/* Brings one frame (seq 7) into the pool and hands its token back. */
static LumeFrameToken frame_in_pool(int worker_end, LumeIngressBridge* b, LumeFramePool* pool) {
    CHECK(send_frame(worker_end, 7) == 0);
    WAIT_STAT(b, frames_submitted, 1u);
    LumeFrameDescriptor d;
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    CHECK(lume_frame_pool_consume_latest(pool, &d, &tok) == LUME_POOL_OK);
    return tok;
}

static void test_backlog_wakeup(void) {
    int sp[2];
    CHECK(lume_wire_socketpair(sp) == 0);
    CHECK(fill_send_buffer(sp[1]) > 0);
    LumeFramePool* pool = NULL;
    LumeIngressBridge* b = NULL;
    CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    CHECK(lume_ingress_bridge_start(pool, TILE, sp[1], &b) == 0);
    LumeFrameToken tok = frame_in_pool(sp[0], b, pool);
    usleep(20000); /* let the receive thread go back to sleep with an empty backlog */

    /* release_cb runs here, on the "renderer" thread, and hits EAGAIN. */
    CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);
    LumeIngressBridgeStats s = bstats(b);
    CHECK(s.releases_deferred == 1);
    CHECK(s.releases_sent == 0);

    /* The worker starts reading again; no new frame arrives to wake the bridge,
     * so only the eventfd + POLLOUT path can deliver the queued RELEASE. */
    CHECK(read_releases(sp[0], 7, 2000, false) == 1);
    WAIT_STAT(b, releases_sent, 1u);
    CHECK(bstats(b).releases_sent == 1);

    lume_ingress_bridge_stop(b);
    lume_frame_pool_destroy(pool);
    CHECK(lume_ingress_bridge_destroy(b) == 0);
    close(sp[0]);
}

typedef struct Reader {
    int fd;
    int seen;
} Reader;

static void* late_reader(void* arg) {
    Reader* r = arg;
    usleep(50000); /* the worker is stalled while teardown starts */
    r->seen = read_releases(r->fd, 7, 2000, true);
    return NULL;
}

static void test_teardown_drains_backlog(void) {
    int sp[2];
    CHECK(lume_wire_socketpair(sp) == 0);
    CHECK(fill_send_buffer(sp[1]) > 0);
    LumeFramePool* pool = NULL;
    LumeIngressBridge* b = NULL;
    CHECK(lume_frame_pool_create(TILE, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK);
    CHECK(lume_ingress_bridge_start(pool, TILE, sp[1], &b) == 0);
    LumeFrameToken tok = frame_in_pool(sp[0], b, pool);

    lume_ingress_bridge_stop(b); /* receive thread gone */
    CHECK(lume_frame_pool_release(pool, tok) == LUME_POOL_OK);
    lume_frame_pool_destroy(pool);
    CHECK(bstats(b).releases_deferred == 1);

    Reader r = {sp[0], 0};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, late_reader, &r) == 0);
    CHECK(lume_ingress_bridge_destroy(b) == 0); /* waits for POLLOUT, then sends */
    pthread_join(th, NULL);
    CHECK(r.seen == 1);
    close(sp[0]);
}

/* ---- worker: seq rules ---------------------------------------------------------- */

static const uint8_t k_idr[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0xAC, 0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80,
                                0, 0, 0, 1, 0x65, 0x88, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A};
static const uint8_t k_p[] = {0, 0, 0, 1, 0x41, 0x88, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A};

static pid_t spawn_worker(const char* path, int* au_fd, int* fr_fd) {
    int au[2], fr[2];
    if (lume_wire_socketpair(au) != 0 || lume_wire_socketpair(fr) != 0) {
        return -1;
    }
    int c_au = fcntl(au[1], F_DUPFD_CLOEXEC, 10);
    int c_fr = fcntl(fr[1], F_DUPFD_CLOEXEC, 10);
    close(au[1]);
    close(fr[1]);
    char tile[16];
    snprintf(tile, sizeof tile, "%u", TILE);
    char* argv[] = {(char*)path, "--backend", "null", "--codec", "h264", "--tile", tile,
                    "--width", "64", "--height", "64", NULL};
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, c_au, 3);
    posix_spawn_file_actions_adddup2(&fa, c_fr, 4);
    pid_t pid = -1;
    int rc = posix_spawn(&pid, path, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(c_au);
    close(c_fr);
    if (rc != 0) {
        close(au[0]);
        close(fr[0]);
        return -1;
    }
    *au_fd = au[0];
    *fr_fd = fr[0];
    return pid;
}

static bool worker_stats(int au_fd, LumeWireStats* out) {
    LumeWireCtrl c;
    memset(&c, 0, sizeof c);
    lume_wire_hdr(&c.h, LUME_WIRE_CTRL, TILE, 0);
    c.cmd = LUME_CTRL_STATS;
    if (lume_wire_send(au_fd, &c, sizeof c, -1) != 0) {
        return false;
    }
    for (int i = 0; i < 100; ++i) {
        struct pollfd p = {au_fd, POLLIN, 0};
        if (poll(&p, 1, 20) <= 0) {
            continue;
        }
        union {
            LumeWireStats s;
            uint8_t raw[256];
        } u;
        ssize_t n = lume_wire_recv(au_fd, &u, sizeof u, NULL, MSG_DONTWAIT);
        if (n == (ssize_t)sizeof u.s && u.s.h.type == LUME_WIRE_STATS) {
            *out = u.s;
            return true;
        }
    }
    return false;
}

/* Receives one FRAME, closes its fd and returns the buffer to the worker. */
static bool recv_and_release(int fr_fd, uint64_t* seq) {
    struct pollfd p = {fr_fd, POLLIN, 0};
    if (poll(&p, 1, 2000) <= 0) {
        return false;
    }
    LumeWireFrame m;
    int fd = -1;
    ssize_t n = lume_wire_recv(fr_fd, &m, sizeof m, &fd, 0);
    if (fd >= 0) {
        close(fd);
    }
    if (n != (ssize_t)sizeof m || m.h.type != LUME_WIRE_FRAME) {
        return false;
    }
    *seq = m.h.seq;
    LumeWireRelease r;
    lume_wire_hdr(&r.h, LUME_WIRE_RELEASE, TILE, m.h.seq);
    return lume_wire_send(fr_fd, &r, sizeof r, -1) == 0;
}

static void test_worker_seq_rules(const char* worker) {
    int au_fd = -1, fr_fd = -1;
    pid_t pid = spawn_worker(worker, &au_fd, &fr_fd);
    CHECK(pid > 0);
    if (pid <= 0) {
        return;
    }
    /* 1 (IDR), 2, 2 again, 1 again, 3: the repeat and the step back are rejected. */
    CHECK(lume_wire_send_au(au_fd, TILE, 1, 0, LUME_CODEC_H264, k_idr, sizeof k_idr) == 0);
    CHECK(lume_wire_send_au(au_fd, TILE, 2, 0, LUME_CODEC_H264, k_p, sizeof k_p) == 0);
    CHECK(lume_wire_send_au(au_fd, TILE, 2, 0, LUME_CODEC_H264, k_p, sizeof k_p) == 0);
    CHECK(lume_wire_send_au(au_fd, TILE, 1, 0, LUME_CODEC_H264, k_idr, sizeof k_idr) == 0);
    CHECK(lume_wire_send_au(au_fd, TILE, 3, 0, LUME_CODEC_H264, k_p, sizeof k_p) == 0);

    uint64_t want[] = {1, 2, 3};
    for (size_t i = 0; i < sizeof want / sizeof want[0]; ++i) {
        uint64_t seq = 0;
        CHECK(recv_and_release(fr_fd, &seq));
        CHECK(seq == want[i]);
    }
    LumeWireStats s;
    memset(&s, 0, sizeof s);
    for (int i = 0; i < 50; ++i) { /* RELEASEs are processed asynchronously */
        if (!worker_stats(au_fd, &s) || s.outstanding == 0) {
            break;
        }
        usleep(10000);
    }
    CHECK(s.aus_decoded == 3);
    CHECK(s.aus_malformed == 2);
    CHECK(s.aus_gated == 0); /* a rejected seq does not move the expected seq */
    CHECK(s.frames_sent == 3);
    CHECK(s.outstanding == 0);

    close(au_fd);
    int st = -1;
    CHECK(waitpid(pid, &st, 0) == pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    close(fr_fd);
}

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: test_ipc <lume-decode-worker>\n");
        return 2;
    }
    test_zero_byte_scm_rights();
    test_bridge_duplicate_seq();
    test_backlog_wakeup();
    test_teardown_drains_backlog();
    test_worker_seq_rules(argv[1]);
    if (g_failures != 0) {
        fprintf(stderr, "test_ipc: %d check(s) failed\n", g_failures);
        return 1;
    }
    printf("test_ipc: all checks passed\n");
    return 0;
}
