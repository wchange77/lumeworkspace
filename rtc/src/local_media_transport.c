/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Same-host secure low-latency media transport implementation.
 *
 * Linux/Android: AF_UNIX SOCK_SEQPACKET + SCM_RIGHTS sealed memfd_create()
 *                (F_SEAL_SHRINK verified on receive) + SO_PEERCRED same-UID auth.
 * macOS/BSD:     AF_UNIX SOCK_STREAM + fixed-size LumeLocalMediaMsg +
 *                SCM_RIGHTS anonymous unlinked shm fd + getpeereid() same-UID auth.
 *
 * Per-slot atomic seqlock generation headers prevent torn reads when a fast
 * producer laps a slow consumer; lapped slots are discarded cleanly, gating
 * until the next IDR and emitting a KEY_REQUEST.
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

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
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
#ifndef F_GET_SEALS
#define F_GET_SEALS 1034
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

#include "lume_annexb.h"
#include "lume_rtc_wire.h"

#if defined(__linux__)
#define LUME_LOCAL_SOCK_TYPE SOCK_SEQPACKET
#define LUME_LOCAL_IS_SEQPACKET 1
#else
#define LUME_LOCAL_SOCK_TYPE SOCK_STREAM
#define LUME_LOCAL_IS_SEQPACKET 0
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0
#endif

#define LUME_LOCAL_DEFAULT_QUEUE_BYTES (8u * 1024u * 1024u)
#define LUME_LOCAL_DEFAULT_SENDER_SLOT (256u * 1024u)
#define LUME_LOCAL_AUTH_TIMEOUT_MS 2000

#ifdef LUME_LOCAL_MEDIA_TEST_HOOK
/* Test-only seam: overrides OS peer UID lookup to verify -EACCES rejection. */
int (*lume_local_media_test_peer_uid_hook)(int client_fd, uid_t* out_uid);
#endif

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
static _Atomic uint32_t g_local_shm_seq = 1u;
#endif

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int poll_retry(struct pollfd* fds, nfds_t nfds, int timeout_ms) {
    if (timeout_ms <= 0) {
        int r;
        do {
            r = poll(fds, nfds, timeout_ms);
        } while (r < 0 && errno == EINTR);
        return r;
    }
    uint64_t deadline = mono_ms() + (uint64_t)timeout_ms;
    for (;;) {
        uint64_t now = mono_ms();
        int rem = now < deadline ? (int)(deadline - now) : 0;
        int r = poll(fds, nfds, rem);
        if (r < 0 && errno == EINTR) {
            if (mono_ms() >= deadline) {
                return 0;
            }
            continue;
        }
        return r;
    }
}

static void set_fd_cloexec(int fd) {
    if (fd >= 0) {
        int fl = fcntl(fd, F_GETFD);
        if (fl >= 0) {
            (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
        }
    }
}

static void configure_socket_fd(int fd) {
    set_fd_cloexec(fd);
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    int sz = 512 * 1024;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
}

static void set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
}

static int query_peer_uid(int client_fd, uid_t* out_uid) {
#ifdef LUME_LOCAL_MEDIA_TEST_HOOK
    if (lume_local_media_test_peer_uid_hook != NULL) {
        return lume_local_media_test_peer_uid_hook(client_fd, out_uid);
    }
#endif
#if defined(__linux__)
    struct ucred cred;
    socklen_t len = sizeof cred;
    if (getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len != sizeof cred) {
        return -EACCES;
    }
    *out_uid = cred.uid;
    return 0;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    uid_t euid = (uid_t)-1;
    gid_t egid = (gid_t)-1;
    if (getpeereid(client_fd, &euid, &egid) != 0) {
        return -EACCES;
    }
    *out_uid = euid;
    return 0;
#else
    (void)client_fd;
    (void)out_uid;
    return -ENOTSUP;
#endif
}

static int create_local_shm_fd(size_t size) {
    if (size == 0 || size > LUME_LOCAL_MEDIA_MAX_TOTAL_SHM) {
        return -EINVAL;
    }
#if defined(__linux__)
    int fd = -1;
#if defined(__ANDROID__)
    fd = (int)syscall(__NR_memfd_create, "lume-local-media", (unsigned int)(MFD_CLOEXEC | MFD_ALLOW_SEALING));
#else
    fd = memfd_create("lume-local-media", MFD_CLOEXEC | MFD_ALLOW_SEALING);
#endif
    if (fd < 0) {
        return -errno;
    }
    if (ftruncate(fd, (off_t)size) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    return fd;
#else
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    char name[32];
    uint32_t id = atomic_fetch_add(&g_local_shm_seq, 1u);
    snprintf(name, sizeof name, "/lmt_%u_%u", (unsigned)(getpid() & 0xFFFFu), (unsigned)(id & 0xFFFFu));
    int fd_shm = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd_shm >= 0) {
        (void)shm_unlink(name);
        set_fd_cloexec(fd_shm);
        if (ftruncate(fd_shm, (off_t)size) != 0) {
            int err = errno;
            close(fd_shm);
            return -err;
        }
        return fd_shm;
    }
#endif
    const char* tmpdir = getenv("TMPDIR");
    if (tmpdir == NULL || tmpdir[0] == '\0') {
        tmpdir = "/tmp";
    }
    char path[256];
    int n = snprintf(path, sizeof path, "%s/lume_lmt_shm_XXXXXX", tmpdir);
    if (n <= 0 || (size_t)n >= sizeof path) {
        return -ENAMETOOLONG;
    }
    int fd2 = mkstemp(path);
    if (fd2 < 0) {
        return -errno;
    }
    (void)unlink(path);
    set_fd_cloexec(fd2);
    if (ftruncate(fd2, (off_t)size) != 0) {
        int err = errno;
        close(fd2);
        return -err;
    }
    return fd2;
#endif
}

/* Verifies a received shm fd is safe to mmap without SIGBUS risk. */
static bool validate_received_shm_fd(int fd, uint64_t required_size, uint64_t* out_actual_size) {
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        return false;
    }
#if defined(__linux__)
    if (!S_ISREG(st.st_mode)) {
        return false;
    }
#else
    /* macOS/BSD shm_open() fds report st_mode with S_IFMT == 0; reject sockets/pipes/dirs/devices. */
    if (!S_ISREG(st.st_mode) && (st.st_mode & S_IFMT) != 0) {
        return false;
    }
#endif
    uint64_t actual = (uint64_t)st.st_size;
    if (actual > LUME_LOCAL_MEDIA_MAX_TOTAL_SHM || actual < required_size) {
        return false;
    }
#if defined(__linux__)
    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0 || (seals & F_SEAL_SHRINK) == 0) {
        return false; /* Reject unsealed fds to prevent peer ftruncate SIGBUS */
    }
#endif
    if (out_actual_size != NULL) {
        *out_actual_size = actual;
    }
    return true;
}

static int local_send_msg(int fd, const LumeLocalMediaMsg* msg, int pass_fd, bool nonblock) {
    if (fd < 0 || msg == NULL) {
        return -EINVAL;
    }
    const uint8_t* p = (const uint8_t*)msg;
    size_t sent = 0;
    size_t total = sizeof *msg;
    int flags = MSG_NOSIGNAL | (nonblock ? MSG_DONTWAIT : 0);

    while (sent < total) {
        union {
            struct cmsghdr align;
            char buf[CMSG_SPACE(sizeof(int))];
        } ctl;
        struct iovec iov = {(void*)(uintptr_t)(p + sent), total - sent};
        struct msghdr mh;
        memset(&mh, 0, sizeof mh);
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        if (sent == 0 && pass_fd >= 0) {
            memset(&ctl, 0, sizeof ctl);
            mh.msg_control = ctl.buf;
            mh.msg_controllen = sizeof ctl.buf;
            struct cmsghdr* c = CMSG_FIRSTHDR(&mh);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(c), &pass_fd, sizeof(int));
        }
        ssize_t n;
        do {
            n = sendmsg(fd, &mh, flags);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            int err = errno;
            if (err == EAGAIN || err == EWOULDBLOCK) {
                if (sent == 0 && nonblock) {
                    return -EAGAIN;
                }
                struct pollfd pfd = {fd, POLLOUT, 0};
                int pr = poll_retry(&pfd, 1, 200);
                if (pr <= 0) {
                    return -EPIPE;
                }
                continue;
            }
            return -err;
        }
        if (n == 0) {
            return -EPIPE;
        }
        sent += (size_t)n;
#if LUME_LOCAL_IS_SEQPACKET
        if (sent != total) {
            return -EMSGSIZE;
        }
#endif
    }
    return 0;
}

/* Returns (ssize_t)sizeof(LumeLocalMediaMsg) on complete message, 0 on clean EOF,
 * -EAGAIN when nonblocking with no data, or negative -errno on malformed/error.
 * Guarantees zero leaked fds even when hostile peers pack > MAX_FDS descriptors. */
static ssize_t local_recv_msg(int fd, LumeLocalMediaMsg* out, int* out_fd, bool nonblock) {
    enum { MAX_FDS = 8 };
    if (out_fd != NULL) {
        *out_fd = -1;
    }
    uint8_t* dst = (uint8_t*)out;
    size_t got = 0;
    size_t need = sizeof *out;
    int saved_fd = -1;
    int flags = MSG_CMSG_CLOEXEC | (nonblock ? MSG_DONTWAIT : 0);

    while (got < need) {
        union {
            struct cmsghdr align;
            char buf[CMSG_SPACE(sizeof(int) * MAX_FDS)];
        } ctl;
        struct iovec iov = {dst + got, need - got};
        struct msghdr mh;
        memset(&mh, 0, sizeof mh);
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = ctl.buf;
        mh.msg_controllen = sizeof ctl.buf;

        ssize_t n;
        do {
            n = recvmsg(fd, &mh, flags);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            int err = errno;
            if ((err == EAGAIN || err == EWOULDBLOCK) && got == 0 && nonblock) {
                return -EAGAIN;
            }
            if ((err == EAGAIN || err == EWOULDBLOCK) && got > 0) {
                struct pollfd pfd = {fd, POLLIN, 0};
                int pr = poll_retry(&pfd, 1, 200);
                if (pr > 0) {
                    continue;
                }
                err = EBADMSG;
            }
            if (saved_fd >= 0) {
                close(saved_fd);
            }
            return -err;
        }

        int fds[MAX_FDS];
        int nfds = 0;
        bool overflow_fds = false;
        size_t ctl_bytes = mh.msg_controllen < sizeof ctl.buf ? (size_t)mh.msg_controllen : sizeof ctl.buf;
        const uint8_t* ctl_end = (const uint8_t*)ctl.buf + ctl_bytes;
        for (struct cmsghdr* c = CMSG_FIRSTHDR(&mh); c != NULL; c = CMSG_NXTHDR(&mh, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
                continue;
            }
            if (c->cmsg_len < CMSG_LEN(0)) {
                continue;
            }
            const uint8_t* data_start = CMSG_DATA(c);
            const uint8_t* data_end = (const uint8_t*)c + c->cmsg_len;
            /* Clamp against actual received control buffer (BSD/macOS leaves untruncated cmsg_len on MSG_CTRUNC). */
            if (data_end > ctl_end) {
                data_end = ctl_end;
                overflow_fds = true;
            }
            if (data_end <= data_start) {
                continue;
            }
            size_t k = (size_t)(data_end - data_start) / sizeof(int);
            for (size_t i = 0; i < k; ++i) {
                int rfd = -1;
                memcpy(&rfd, data_start + i * sizeof(int), sizeof(int));
                if (rfd >= 0) {
                    set_fd_cloexec(rfd);
                    if (nfds < MAX_FDS) {
                        fds[nfds++] = rfd;
                    } else {
                        close(rfd);
                        overflow_fds = true;
                    }
                }
            }
        }

        bool ctrunc = (mh.msg_flags & MSG_CTRUNC) != 0;
        bool trunc = (mh.msg_flags & MSG_TRUNC) != 0;
        if (n == 0) {
            for (int i = 0; i < nfds; ++i) {
                close(fds[i]);
            }
            if (saved_fd >= 0) {
                close(saved_fd);
            }
            if (got == 0 && nfds == 0 && !overflow_fds && !ctrunc) {
                return 0; /* clean EOF */
            }
            return -EBADMSG;
        }

        bool bad_fds = ctrunc || overflow_fds || nfds > 1 ||
                       (nfds == 1 && (out_fd == NULL || saved_fd >= 0 || got > 0));
        if (trunc || bad_fds) {
            for (int i = 0; i < nfds; ++i) {
                close(fds[i]);
            }
            if (saved_fd >= 0) {
                close(saved_fd);
            }
            return trunc ? -EMSGSIZE : -EPROTO;
        }
        if (nfds == 1) {
            saved_fd = fds[0];
        }
        got += (size_t)n;
#if LUME_LOCAL_IS_SEQPACKET
        if (got != need) {
            if (saved_fd >= 0) {
                close(saved_fd);
            }
            return -EBADMSG;
        }
#endif
    }

    if (out_fd != NULL) {
        *out_fd = saved_fd;
    } else if (saved_fd >= 0) {
        close(saved_fd);
    }
    return (ssize_t)got;
}

static bool codec_valid(uint32_t c) {
    return c == LUME_CODEC_H264 || c == LUME_CODEC_H265;
}

/* ---- Bounded Latest-GOP Ring Queue ---- */

typedef struct LocalRingSlot {
    uint64_t seq;
    uint64_t capture_ts_us;
    uint64_t media_pts_us;
    uint32_t codec;
    bool is_key;
    uint8_t* data;
    size_t cap;
    size_t len;
} LocalRingSlot;

struct LumeLocalMediaReceiver {
    char socket_path[sizeof(((struct sockaddr_un*)0)->sun_path)];
    uint32_t tile_id;
    uint32_t codec;
    uint32_t ring_slots;
    uint32_t max_au_bytes;
    size_t max_queue_bytes;
    bool forward_while_hidden;

    int listen_fd;
    int wake_pipe[2];

    pthread_t io_thread;
    pthread_t dispatch_thread;
    bool running;
    atomic_bool quit;
    _Atomic int visibility;

    LumeVideoAuSinkFn legacy_sink;
    LumeLocalMediaAuPtsSinkFn pts_sink;
    void* sink_ctx;

    /* Pending key request sent back to the active peer from io_thread. */
    pthread_mutex_t kr_mu;
    bool kr_pending;
    uint32_t kr_reason;
    uint32_t kr_attempt;

    /* Bounded latest-GOP ring queue + stats. */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    LocalRingSlot slots[LUME_LOCAL_MEDIA_MAX_SLOTS];
    uint32_t q_head;
    uint32_t q_count;
    size_t q_bytes;
    bool q_dropping_until_idr;
    LumeLocalMediaReceiverStats st;
};

static void wake_io(LumeLocalMediaReceiver* rx) {
    uint8_t b = 1;
    ssize_t ignored = write(rx->wake_pipe[1], &b, 1);
    (void)ignored;
}

static void drain_wake_pipe(int fd) {
    uint8_t buf[64];
    while (read(fd, buf, sizeof buf) > 0) {
    }
}

static void queue_key_request(LumeLocalMediaReceiver* rx, uint32_t reason, uint32_t attempt) {
    pthread_mutex_lock(&rx->kr_mu);
    rx->kr_pending = true;
    rx->kr_reason = reason;
    rx->kr_attempt = attempt;
    pthread_mutex_unlock(&rx->kr_mu);
    wake_io(rx);
}

static int slot_copy(LocalRingSlot* s, const uint8_t* data, size_t len) {
    if (len > s->cap) {
        uint8_t* nb = realloc(s->data, len);
        if (nb == NULL) {
            return -ENOMEM;
        }
        s->data = nb;
        s->cap = len;
    }
    memcpy(s->data, data, len);
    s->len = len;
    return 0;
}

static void ring_clear_locked(LumeLocalMediaReceiver* rx, bool count_dropped) {
    if (count_dropped) {
        rx->st.dropped_old_frames += rx->q_count;
    }
    rx->q_head = 0;
    rx->q_count = 0;
    rx->q_bytes = 0;
    rx->st.queue_depth = 0;
}

static void handle_lapped_frame(LumeLocalMediaReceiver* rx) {
    pthread_mutex_lock(&rx->mu);
    rx->st.dropped_lapped_frames++;
    rx->st.dropped_old_frames++;
    rx->q_dropping_until_idr = true;
    pthread_mutex_unlock(&rx->mu);
    queue_key_request(rx, LUME_QOS_IDR_GAP, 1u);
}

/* Enqueues one validated AU into the bounded latest-GOP ring queue.
 * On overflow: drops stale frames and jumps straight to the newest IDR. */
static void ring_enqueue(LumeLocalMediaReceiver* rx, uint64_t seq, uint64_t capture_ts_us,
                         uint64_t media_pts_us, uint32_t codec, const uint8_t* au, size_t len) {
    bool is_key = lume_annexb_is_key(au, len, codec);
    bool ask_idr = false;

    pthread_mutex_lock(&rx->mu);
    if (!rx->forward_while_hidden && atomic_load(&rx->visibility) == LUME_TILE_HIDDEN) {
        rx->st.aus_hidden++;
        pthread_mutex_unlock(&rx->mu);
        return;
    }

    if (is_key) {
        if (rx->q_dropping_until_idr || rx->q_count >= rx->ring_slots ||
            len > rx->max_queue_bytes - rx->q_bytes) {
            if (rx->q_count > 0) {
                ring_clear_locked(rx, true);
                rx->st.gop_jumps++;
            }
            rx->q_dropping_until_idr = false;
        }
    } else {
        if (rx->q_dropping_until_idr) {
            rx->st.dropped_old_frames++;
            pthread_mutex_unlock(&rx->mu);
            return;
        }
        if (rx->q_count >= rx->ring_slots || len > rx->max_queue_bytes - rx->q_bytes) {
            int latest_idr = -1;
            for (uint32_t i = 1; i < rx->q_count; ++i) {
                uint32_t idx = (rx->q_head + i) % rx->ring_slots;
                if (rx->slots[idx].is_key) {
                    latest_idr = (int)i;
                }
            }
            if (latest_idr > 0) {
                for (int i = 0; i < latest_idr; ++i) {
                    uint32_t idx = (rx->q_head + (uint32_t)i) % rx->ring_slots;
                    rx->q_bytes -= rx->slots[idx].len;
                }
                rx->q_head = (rx->q_head + (uint32_t)latest_idr) % rx->ring_slots;
                rx->q_count -= (uint32_t)latest_idr;
                rx->st.dropped_old_frames += (uint64_t)latest_idr;
                rx->st.gop_jumps++;
            }
            if (rx->q_count >= rx->ring_slots || len > rx->max_queue_bytes - rx->q_bytes) {
                rx->st.dropped_old_frames++;
                rx->q_dropping_until_idr = true;
                rx->st.queue_depth = rx->q_count;
                ask_idr = true;
                pthread_mutex_unlock(&rx->mu);
                if (ask_idr) {
                    queue_key_request(rx, LUME_QOS_IDR_GAP, 1u);
                }
                return;
            }
        }
    }

    uint32_t tail = (rx->q_head + rx->q_count) % rx->ring_slots;
    if (slot_copy(&rx->slots[tail], au, len) == 0) {
        rx->slots[tail].seq = seq;
        rx->slots[tail].capture_ts_us = capture_ts_us;
        rx->slots[tail].media_pts_us = media_pts_us;
        rx->slots[tail].codec = codec;
        rx->slots[tail].is_key = is_key;
        rx->q_count++;
        rx->q_bytes += len;
        rx->st.queue_depth = rx->q_count;
        pthread_cond_signal(&rx->cv);
    } else {
        /* OOM while staging AU: gate until next IDR so broken refs are never delivered. */
        rx->st.dropped_old_frames++;
        rx->q_dropping_until_idr = true;
        ask_idr = true;
    }
    pthread_mutex_unlock(&rx->mu);
    if (ask_idr) {
        queue_key_request(rx, LUME_QOS_IDR_GAP, 1u);
    }
}

static void* dispatch_main(void* arg) {
    LumeLocalMediaReceiver* rx = arg;
    uint8_t* scratch = NULL;
    size_t scratch_cap = 0;

    for (;;) {
        uint64_t seq = 0, cap_ts = 0, media_pts = 0;
        size_t len = 0;

        pthread_mutex_lock(&rx->mu);
        while (rx->q_count == 0 && !atomic_load(&rx->quit)) {
            pthread_cond_wait(&rx->cv, &rx->mu);
        }
        if (atomic_load(&rx->quit)) {
            pthread_mutex_unlock(&rx->mu);
            break;
        }
        LocalRingSlot* s = &rx->slots[rx->q_head];
        len = s->len;
        if (len > scratch_cap) {
            uint8_t* nb = realloc(scratch, len);
            if (nb == NULL) {
                rx->q_head = (rx->q_head + 1u) % rx->ring_slots;
                rx->q_count--;
                rx->q_bytes -= len;
                rx->st.queue_depth = rx->q_count;
                rx->st.dropped_old_frames++;
                rx->q_dropping_until_idr = true;
                pthread_mutex_unlock(&rx->mu);
                queue_key_request(rx, LUME_QOS_IDR_GAP, 1u);
                continue;
            }
            scratch = nb;
            scratch_cap = len;
        }
        memcpy(scratch, s->data, len);
        seq = s->seq;
        cap_ts = s->capture_ts_us;
        media_pts = s->media_pts_us;
        rx->q_head = (rx->q_head + 1u) % rx->ring_slots;
        rx->q_count--;
        rx->q_bytes -= len;
        rx->st.queue_depth = rx->q_count;
        pthread_mutex_unlock(&rx->mu);

        int rc = 0;
        if (rx->pts_sink != NULL) {
            rc = rx->pts_sink(rx->sink_ctx, seq, cap_ts, media_pts, scratch, len);
        } else if (rx->legacy_sink != NULL) {
            rc = rx->legacy_sink(rx->sink_ctx, seq, cap_ts, scratch, len);
        }
        pthread_mutex_lock(&rx->mu);
        rx->st.aus_delivered++;
        if (rc != 0) {
            rx->st.aus_sink_refused++;
        }
        pthread_mutex_unlock(&rx->mu);
    }

    free(scratch);
    return NULL;
}

typedef struct ActivePeer {
    int fd;
    int shm_fd;
    uint8_t* shm_map;
    size_t shm_size;
    uint32_t codec;
    uint8_t* stage_buf;
    size_t stage_cap;
} ActivePeer;

static void peer_reset(ActivePeer* p) {
    if (p->shm_map != NULL) {
        munmap(p->shm_map, p->shm_size);
        p->shm_map = NULL;
    }
    p->shm_size = 0;
    if (p->shm_fd >= 0) {
        close(p->shm_fd);
        p->shm_fd = -1;
    }
    if (p->fd >= 0) {
        close(p->fd);
        p->fd = -1;
    }
    p->codec = 0;
}

static uint8_t* peer_ensure_stage(ActivePeer* p, size_t len) {
    if (len <= p->stage_cap) {
        return p->stage_buf;
    }
    uint8_t* nb = realloc(p->stage_buf, len);
    if (nb == NULL) {
        return NULL;
    }
    p->stage_buf = nb;
    p->stage_cap = len;
    return nb;
}

static void send_auth_result(int fd, uint32_t tile_id, int32_t status) {
    LumeLocalMediaMsg rsp;
    memset(&rsp, 0, sizeof rsp);
    rsp.magic = LUME_LOCAL_MEDIA_MAGIC;
    rsp.version = LUME_LOCAL_MEDIA_VERSION;
    rsp.type = LUME_LOCAL_MSG_AUTH_RESULT;
    rsp.tile_id = tile_id;
    rsp.flags = (uint32_t)status;
    (void)local_send_msg(fd, &rsp, -1, true);
}

/* Performs a seqlock-verified snapshot copy from a PROT_READ shm mapping.
 * Returns 0 on tear-free copy into peer->stage_buf, -EAGAIN if lapped/torn, -ENOMEM on OOM. */
static int copy_seqlock_slot(ActivePeer* peer, const uint8_t* shm_base, size_t shm_offset,
                             size_t au_len, uint64_t expected_gen) {
    const LumeLocalMediaSlotHdr* hdr = (const LumeLocalMediaSlotHdr*)(const void*)(shm_base + shm_offset);
    uint64_t g1 = __atomic_load_n(&hdr->gen, __ATOMIC_ACQUIRE);
    if (g1 != expected_gen || (g1 & 1u) != 0u) {
        return -EAGAIN;
    }
    uint32_t hdr_len = hdr->au_len;
    if (hdr_len != au_len) {
        return -EAGAIN;
    }
    uint8_t* dst = peer_ensure_stage(peer, au_len);
    if (dst == NULL) {
        return -ENOMEM;
    }
    memcpy(dst, shm_base + shm_offset + LUME_LOCAL_MEDIA_SLOT_HDR_BYTES, au_len);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint64_t g2 = __atomic_load_n(&hdr->gen, __ATOMIC_ACQUIRE);
    if (g2 != expected_gen || g2 != g1) {
        return -EAGAIN;
    }
    return 0;
}

static bool handle_peer_message(LumeLocalMediaReceiver* rx, ActivePeer* peer) {
    LumeLocalMediaMsg m;
    int rfd = -1;
    ssize_t n = local_recv_msg(peer->fd, &m, &rfd, true);
    if (n == -EAGAIN) {
        return true;
    }
    if (n == 0) {
        return false; /* peer disconnected cleanly */
    }
    if (n < 0) {
        pthread_mutex_lock(&rx->mu);
        rx->st.rejected_malformed++;
        pthread_mutex_unlock(&rx->mu);
        return false;
    }

    if (m.magic != LUME_LOCAL_MEDIA_MAGIC || m.version != LUME_LOCAL_MEDIA_VERSION) {
        if (rfd >= 0) {
            close(rfd);
        }
        pthread_mutex_lock(&rx->mu);
        rx->st.rejected_malformed++;
        pthread_mutex_unlock(&rx->mu);
        return false;
    }

    if (m.tile_id != rx->tile_id) {
        if (rfd >= 0) {
            close(rfd);
        }
        pthread_mutex_lock(&rx->mu);
        rx->st.rejected_mismatch++;
        pthread_mutex_unlock(&rx->mu);
        return true;
    }

    if (m.type == LUME_LOCAL_MSG_HELLO) {
        if (rfd < 0 || !codec_valid(m.codec) ||
            (rx->codec != LUME_CODEC_ANY && m.codec != rx->codec)) {
            if (rfd >= 0) {
                close(rfd);
            }
            pthread_mutex_lock(&rx->mu);
            if (rfd < 0) {
                rx->st.rejected_malformed++;
            } else {
                rx->st.rejected_mismatch++;
            }
            pthread_mutex_unlock(&rx->mu);
            return false;
        }
        if (m.shm_offset == 0 || m.shm_offset > LUME_LOCAL_MEDIA_MAX_TOTAL_SHM) {
            close(rfd);
            pthread_mutex_lock(&rx->mu);
            rx->st.rejected_oversize++;
            pthread_mutex_unlock(&rx->mu);
            return false;
        }
        if (!validate_received_shm_fd(rfd, m.shm_offset, NULL)) {
            close(rfd);
            pthread_mutex_lock(&rx->mu);
            rx->st.rejected_bounds++;
            pthread_mutex_unlock(&rx->mu);
            return false;
        }
        void* map = mmap(NULL, (size_t)m.shm_offset, PROT_READ, MAP_SHARED, rfd, 0);
        if (map == MAP_FAILED) {
            close(rfd);
            pthread_mutex_lock(&rx->mu);
            rx->st.rejected_malformed++;
            pthread_mutex_unlock(&rx->mu);
            return false;
        }
        if (peer->shm_map != NULL) {
            munmap(peer->shm_map, peer->shm_size);
        }
        if (peer->shm_fd >= 0) {
            close(peer->shm_fd);
        }
        peer->shm_fd = rfd;
        peer->shm_map = map;
        peer->shm_size = (size_t)m.shm_offset;
        peer->codec = m.codec;
        return true;
    }

    if (m.type == LUME_LOCAL_MSG_AU) {
        if (!codec_valid(m.codec) || (rx->codec != LUME_CODEC_ANY && m.codec != rx->codec)) {
            if (rfd >= 0) {
                close(rfd);
            }
            pthread_mutex_lock(&rx->mu);
            rx->st.rejected_mismatch++;
            pthread_mutex_unlock(&rx->mu);
            return true;
        }
        if (m.au_len == 0 || m.au_len > rx->max_au_bytes) {
            if (rfd >= 0) {
                close(rfd);
            }
            pthread_mutex_lock(&rx->mu);
            rx->st.rejected_oversize++;
            pthread_mutex_unlock(&rx->mu);
            return true;
        }

        if (rfd >= 0) {
            /* Per-AU SCM_RIGHTS fd path: verify regular + sealed + bounds, copy out, close fd. */
            uint64_t actual_size = 0;
            if (!validate_received_shm_fd(rfd, 1u, &actual_size)) {
                close(rfd);
                pthread_mutex_lock(&rx->mu);
                rx->st.rejected_bounds++;
                pthread_mutex_unlock(&rx->mu);
                return true;
            }
            bool use_seqlock = (m.expected_gen != 0u);
            size_t hdr_bytes = use_seqlock ? LUME_LOCAL_MEDIA_SLOT_HDR_BYTES : 0u;
            if ((use_seqlock && ((m.expected_gen & 1u) != 0u || (m.shm_offset & 7u) != 0u)) ||
                m.shm_offset > actual_size || hdr_bytes > actual_size - m.shm_offset ||
                (uint64_t)m.au_len > actual_size - m.shm_offset - hdr_bytes) {
                close(rfd);
                pthread_mutex_lock(&rx->mu);
                rx->st.rejected_bounds++;
                pthread_mutex_unlock(&rx->mu);
                return true;
            }
            void* map = mmap(NULL, (size_t)actual_size, PROT_READ, MAP_SHARED, rfd, 0);
            if (map == MAP_FAILED) {
                close(rfd);
                pthread_mutex_lock(&rx->mu);
                rx->st.rejected_malformed++;
                pthread_mutex_unlock(&rx->mu);
                return true;
            }
            if (use_seqlock) {
                int crc = copy_seqlock_slot(peer, (const uint8_t*)map, (size_t)m.shm_offset, m.au_len,
                                            m.expected_gen);
                munmap(map, (size_t)actual_size);
                close(rfd);
                if (crc == -EAGAIN) {
                    handle_lapped_frame(rx);
                    return true;
                }
                if (crc != 0) {
                    handle_lapped_frame(rx);
                    return true;
                }
                pthread_mutex_lock(&rx->mu);
                rx->st.aus_received++;
                pthread_mutex_unlock(&rx->mu);
                ring_enqueue(rx, m.seq, m.capture_ts_us, m.media_pts_us, m.codec, peer->stage_buf, m.au_len);
            } else {
                pthread_mutex_lock(&rx->mu);
                rx->st.aus_received++;
                pthread_mutex_unlock(&rx->mu);
                ring_enqueue(rx, m.seq, m.capture_ts_us, m.media_pts_us, m.codec,
                             (const uint8_t*)map + (size_t)m.shm_offset, m.au_len);
                munmap(map, (size_t)actual_size);
                close(rfd);
            }
            return true;
        }

        /* Registered shared-ring memfd path: check bounds first, then even seqlock expected_gen & alignment. */
        if (peer->shm_map == NULL || peer->shm_fd < 0) {
            pthread_mutex_lock(&rx->mu);
            rx->st.rejected_malformed++;
            pthread_mutex_unlock(&rx->mu);
            return true;
        }
        struct stat cur_st;
        if (fstat(peer->shm_fd, &cur_st) != 0 || cur_st.st_size <= 0 ||
            (uint64_t)cur_st.st_size < peer->shm_size ||
            m.shm_offset > peer->shm_size ||
            LUME_LOCAL_MEDIA_SLOT_HDR_BYTES > peer->shm_size - m.shm_offset ||
            (uint64_t)m.au_len > peer->shm_size - m.shm_offset - LUME_LOCAL_MEDIA_SLOT_HDR_BYTES) {
            pthread_mutex_lock(&rx->mu);
            rx->st.rejected_bounds++;
            pthread_mutex_unlock(&rx->mu);
            return true;
        }
        if (m.expected_gen == 0u || (m.expected_gen & 1u) != 0u || (m.shm_offset & 7u) != 0u) {
            pthread_mutex_lock(&rx->mu);
            rx->st.rejected_malformed++;
            pthread_mutex_unlock(&rx->mu);
            return true;
        }

        int crc = copy_seqlock_slot(peer, peer->shm_map, (size_t)m.shm_offset, m.au_len, m.expected_gen);
        if (crc != 0) {
            /* Writer lapped reader (or transient OOM): drop cleanly, gate to next IDR, never decode torn data. */
            handle_lapped_frame(rx);
            return true;
        }
        pthread_mutex_lock(&rx->mu);
        rx->st.aus_received++;
        pthread_mutex_unlock(&rx->mu);
        ring_enqueue(rx, m.seq, m.capture_ts_us, m.media_pts_us, m.codec, peer->stage_buf, m.au_len);
        return true;
    }

    if (rfd >= 0) {
        close(rfd);
    }
    pthread_mutex_lock(&rx->mu);
    rx->st.rejected_malformed++;
    pthread_mutex_unlock(&rx->mu);
    return false;
}

static void maybe_send_key_request(LumeLocalMediaReceiver* rx, ActivePeer* peer) {
    if (peer->fd < 0) {
        return;
    }
    pthread_mutex_lock(&rx->kr_mu);
    bool pending = rx->kr_pending;
    uint32_t reason = rx->kr_reason;
    uint32_t attempt = rx->kr_attempt;
    rx->kr_pending = false;
    pthread_mutex_unlock(&rx->kr_mu);
    if (!pending) {
        return;
    }
    LumeLocalMediaMsg kr;
    memset(&kr, 0, sizeof kr);
    kr.magic = LUME_LOCAL_MEDIA_MAGIC;
    kr.version = LUME_LOCAL_MEDIA_VERSION;
    kr.type = LUME_LOCAL_MSG_KEY_REQUEST;
    kr.tile_id = rx->tile_id;
    kr.codec = reason;
    kr.flags = attempt;
    if (local_send_msg(peer->fd, &kr, -1, true) == 0) {
        pthread_mutex_lock(&rx->mu);
        rx->st.key_requests_sent++;
        pthread_mutex_unlock(&rx->mu);
    }
}

static void* io_main(void* arg) {
    LumeLocalMediaReceiver* rx = arg;
    ActivePeer peer = {
        .fd = -1, .shm_fd = -1, .shm_map = NULL, .shm_size = 0, .codec = 0, .stage_buf = NULL, .stage_cap = 0,
    };
    uid_t my_uid = geteuid();

    while (!atomic_load(&rx->quit)) {
        maybe_send_key_request(rx, &peer);

        struct pollfd pfds[3];
        nfds_t nfds = 0;
        pfds[nfds++] = (struct pollfd){rx->wake_pipe[0], POLLIN, 0};
        pfds[nfds++] = (struct pollfd){rx->listen_fd, POLLIN, 0};
        if (peer.fd >= 0) {
            pfds[nfds++] = (struct pollfd){peer.fd, POLLIN, 0};
        }

        int r = poll_retry(pfds, nfds, 50);
        if (r < 0) {
            break;
        }
        if (r == 0) {
            continue;
        }
        if (pfds[0].revents & POLLIN) {
            drain_wake_pipe(rx->wake_pipe[0]);
            if (atomic_load(&rx->quit)) {
                break;
            }
        }
        bool peer_replaced = false;
        if (pfds[1].revents & POLLIN) {
            for (;;) {
                int cfd = accept(rx->listen_fd, NULL, NULL);
                if (cfd < 0) {
                    break;
                }
                configure_socket_fd(cfd);
                set_nonblock(cfd);

                uid_t peer_uid = (uid_t)-1;
                if (query_peer_uid(cfd, &peer_uid) != 0 || peer_uid != my_uid) {
                    send_auth_result(cfd, rx->tile_id, -EACCES);
                    close(cfd);
                    pthread_mutex_lock(&rx->mu);
                    rx->st.auth_rejected++;
                    pthread_mutex_unlock(&rx->mu);
                    continue;
                }

                peer_reset(&peer);
                peer.fd = cfd;
                peer_replaced = true;
                send_auth_result(cfd, rx->tile_id, 0);
                pthread_mutex_lock(&rx->mu);
                rx->st.connections_accepted++;
                pthread_mutex_unlock(&rx->mu);
            }
        }
        if (!peer_replaced && nfds == 3 && (pfds[2].revents & (POLLIN | POLLHUP | POLLERR))) {
            while (!atomic_load(&rx->quit)) {
                bool alive = handle_peer_message(rx, &peer);
                if (!alive) {
                    peer_reset(&peer);
                    break;
                }
                struct pollfd probe = {peer.fd, POLLIN, 0};
                if (poll_retry(&probe, 1, 0) <= 0) {
                    break;
                }
            }
        }
    }

    peer_reset(&peer);
    free(peer.stage_buf);
    return NULL;
}

int lume_local_media_receiver_create(const LumeLocalMediaReceiverConfig* cfg, LumeLocalMediaReceiver** out) {
    if (cfg == NULL || out == NULL || cfg->socket_path == NULL || cfg->socket_path[0] == '\0' ||
        (cfg->codec != LUME_CODEC_H264 && cfg->codec != LUME_CODEC_H265 && cfg->codec != LUME_CODEC_ANY)) {
        return -EINVAL;
    }
    struct sockaddr_un addr;
    if (strlen(cfg->socket_path) >= sizeof addr.sun_path) {
        return -ENAMETOOLONG;
    }
    uint32_t slots = cfg->ring_slots != 0 ? cfg->ring_slots : LUME_LOCAL_MEDIA_DEFAULT_SLOTS;
    if (slots < LUME_LOCAL_MEDIA_MIN_SLOTS || slots > LUME_LOCAL_MEDIA_MAX_SLOTS) {
        return -EINVAL;
    }
    uint32_t max_au = cfg->max_au_bytes != 0 ? cfg->max_au_bytes : LUME_LOCAL_MEDIA_DEFAULT_MAX_AU;
    if (max_au > LUME_LOCAL_MEDIA_LIMIT_MAX_AU) {
        return -EINVAL;
    }
    size_t max_q = cfg->max_queue_bytes;
    if (max_q == 0) {
        size_t prod = (size_t)slots * (size_t)max_au;
        max_q = prod < LUME_LOCAL_DEFAULT_QUEUE_BYTES ? prod : LUME_LOCAL_DEFAULT_QUEUE_BYTES;
    }
    if (max_q < max_au || max_q > LUME_LOCAL_MEDIA_MAX_TOTAL_SHM) {
        return -EINVAL;
    }

    *out = NULL;
    LumeLocalMediaReceiver* rx = calloc(1, sizeof *rx);
    if (rx == NULL) {
        return -ENOMEM;
    }
    rx->listen_fd = -1;
    rx->wake_pipe[0] = rx->wake_pipe[1] = -1;
    strncpy(rx->socket_path, cfg->socket_path, sizeof rx->socket_path - 1);
    rx->tile_id = cfg->tile_id;
    rx->codec = cfg->codec;
    rx->ring_slots = slots;
    rx->max_au_bytes = max_au;
    rx->max_queue_bytes = max_q;
    rx->forward_while_hidden = cfg->forward_while_hidden;
    atomic_init(&rx->quit, false);
    atomic_init(&rx->visibility, LUME_TILE_FOCUS);

    if (pipe(rx->wake_pipe) != 0) {
        int err = errno;
        free(rx);
        return -err;
    }
    set_fd_cloexec(rx->wake_pipe[0]);
    set_fd_cloexec(rx->wake_pipe[1]);
    set_nonblock(rx->wake_pipe[0]);
    set_nonblock(rx->wake_pipe[1]);

    rx->listen_fd = socket(AF_UNIX, LUME_LOCAL_SOCK_TYPE, 0);
    if (rx->listen_fd < 0) {
        int err = errno;
        close(rx->wake_pipe[0]);
        close(rx->wake_pipe[1]);
        free(rx);
        return -err;
    }
    configure_socket_fd(rx->listen_fd);
    set_nonblock(rx->listen_fd);

    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, rx->socket_path, sizeof addr.sun_path - 1);
    (void)unlink(rx->socket_path);
    if (bind(rx->listen_fd, (struct sockaddr*)&addr, (socklen_t)sizeof addr) != 0 ||
        listen(rx->listen_fd, 4) != 0) {
        int err = errno;
        close(rx->listen_fd);
        close(rx->wake_pipe[0]);
        close(rx->wake_pipe[1]);
        (void)unlink(rx->socket_path);
        free(rx);
        return -err;
    }
    (void)chmod(rx->socket_path, 0600);

    if (pthread_mutex_init(&rx->mu, NULL) != 0) {
        close(rx->listen_fd);
        close(rx->wake_pipe[0]);
        close(rx->wake_pipe[1]);
        (void)unlink(rx->socket_path);
        free(rx);
        return -ENOMEM;
    }
    if (pthread_cond_init(&rx->cv, NULL) != 0) {
        pthread_mutex_destroy(&rx->mu);
        close(rx->listen_fd);
        close(rx->wake_pipe[0]);
        close(rx->wake_pipe[1]);
        (void)unlink(rx->socket_path);
        free(rx);
        return -ENOMEM;
    }
    if (pthread_mutex_init(&rx->kr_mu, NULL) != 0) {
        pthread_cond_destroy(&rx->cv);
        pthread_mutex_destroy(&rx->mu);
        close(rx->listen_fd);
        close(rx->wake_pipe[0]);
        close(rx->wake_pipe[1]);
        (void)unlink(rx->socket_path);
        free(rx);
        return -ENOMEM;
    }

    *out = rx;
    return 0;
}

static int start_internal(LumeLocalMediaReceiver* rx, LumeVideoAuSinkFn legacy, LumeLocalMediaAuPtsSinkFn pts,
                          void* sink_ctx) {
    if (rx == NULL || (legacy == NULL && pts == NULL)) {
        return -EINVAL;
    }
    if (rx->running) {
        return -EALREADY;
    }
    atomic_store(&rx->quit, false);
    rx->legacy_sink = legacy;
    rx->pts_sink = pts;
    rx->sink_ctx = sink_ctx;

    int rc = pthread_create(&rx->dispatch_thread, NULL, dispatch_main, rx);
    if (rc != 0) {
        return -rc;
    }
    rc = pthread_create(&rx->io_thread, NULL, io_main, rx);
    if (rc != 0) {
        atomic_store(&rx->quit, true);
        pthread_mutex_lock(&rx->mu);
        pthread_cond_broadcast(&rx->cv);
        pthread_mutex_unlock(&rx->mu);
        pthread_join(rx->dispatch_thread, NULL);
        return -rc;
    }
    rx->running = true;
    return 0;
}

int lume_local_media_receiver_start(LumeLocalMediaReceiver* rx, LumeVideoAuSinkFn sink, void* sink_ctx) {
    return start_internal(rx, sink, NULL, sink_ctx);
}

int lume_local_media_receiver_start_pts(LumeLocalMediaReceiver* rx, LumeLocalMediaAuPtsSinkFn sink, void* sink_ctx) {
    return start_internal(rx, NULL, sink, sink_ctx);
}

static int transport_start(void* ctx, LumeVideoAuSinkFn sink, void* sink_ctx) {
    return lume_local_media_receiver_start((LumeLocalMediaReceiver*)ctx, sink, sink_ctx);
}

static int transport_start_pts(void* ctx, LumeVideoAuPtsSinkFn sink, void* sink_ctx) {
    return lume_local_media_receiver_start_pts((LumeLocalMediaReceiver*)ctx, sink, sink_ctx);
}

static void transport_stop(void* ctx) {
    lume_local_media_receiver_stop((LumeLocalMediaReceiver*)ctx);
}

int lume_local_media_receiver_as_transport(LumeLocalMediaReceiver* rx, LumeVideoTransport* out) {
    if (rx == NULL || out == NULL) {
        return -EINVAL;
    }
    *out = (LumeVideoTransport){
        .ctx = rx,
        .start = transport_start,
        .set_visibility = lume_local_media_receiver_set_visibility,
        .request_idr = lume_local_media_receiver_request_idr,
        .stop = transport_stop,
        .start_pts = transport_start_pts,
    };
    return 0;
}

void lume_local_media_receiver_set_visibility(void* ctx, LumeTileVisibility v) {
    LumeLocalMediaReceiver* rx = ctx;
    if (rx == NULL) {
        return;
    }
    atomic_store(&rx->visibility, (int)v);
    if (v == LUME_TILE_HIDDEN && !rx->forward_while_hidden) {
        pthread_mutex_lock(&rx->mu);
        ring_clear_locked(rx, false);
        rx->q_dropping_until_idr = false;
        pthread_mutex_unlock(&rx->mu);
    }
}

void lume_local_media_receiver_request_idr(void* ctx, uint32_t tile_id, uint32_t reason, uint32_t attempt) {
    LumeLocalMediaReceiver* rx = ctx;
    if (rx == NULL || tile_id != rx->tile_id) {
        return;
    }
    queue_key_request(rx, reason, attempt);
}

void lume_local_media_receiver_get_stats(LumeLocalMediaReceiver* rx, LumeLocalMediaReceiverStats* out) {
    if (rx == NULL || out == NULL) {
        return;
    }
    pthread_mutex_lock(&rx->mu);
    *out = rx->st;
    pthread_mutex_unlock(&rx->mu);
}

void lume_local_media_receiver_stop(LumeLocalMediaReceiver* rx) {
    if (rx == NULL || !rx->running) {
        return;
    }
    atomic_store(&rx->quit, true);
    wake_io(rx);
    pthread_mutex_lock(&rx->mu);
    pthread_cond_broadcast(&rx->cv);
    pthread_mutex_unlock(&rx->mu);
    pthread_join(rx->io_thread, NULL);
    pthread_join(rx->dispatch_thread, NULL);

    /* Drain residual queue, key requests, and wake pipe so any restart begins clean. */
    pthread_mutex_lock(&rx->mu);
    ring_clear_locked(rx, false);
    rx->q_dropping_until_idr = false;
    pthread_mutex_unlock(&rx->mu);
    pthread_mutex_lock(&rx->kr_mu);
    rx->kr_pending = false;
    pthread_mutex_unlock(&rx->kr_mu);
    drain_wake_pipe(rx->wake_pipe[0]);
    rx->running = false;
}

void lume_local_media_receiver_destroy(LumeLocalMediaReceiver* rx) {
    if (rx == NULL) {
        return;
    }
    lume_local_media_receiver_stop(rx);
    for (uint32_t i = 0; i < LUME_LOCAL_MEDIA_MAX_SLOTS; ++i) {
        free(rx->slots[i].data);
    }
    if (rx->listen_fd >= 0) {
        close(rx->listen_fd);
    }
    if (rx->wake_pipe[0] >= 0) {
        close(rx->wake_pipe[0]);
    }
    if (rx->wake_pipe[1] >= 0) {
        close(rx->wake_pipe[1]);
    }
    if (rx->socket_path[0] != '\0') {
        (void)unlink(rx->socket_path);
    }
    pthread_mutex_destroy(&rx->kr_mu);
    pthread_cond_destroy(&rx->cv);
    pthread_mutex_destroy(&rx->mu);
    free(rx);
}

/* ---- Sender ---- */

struct LumeLocalMediaSender {
    int fd;
    int shm_fd;
    uint8_t* shm_map;
    size_t shm_size;
    uint32_t tile_id;
    uint32_t codec;
    uint32_t ring_slots;
    uint32_t slot_bytes;
    size_t slot_stride;
    uint32_t next_slot;
    uint64_t slot_gen[LUME_LOCAL_MEDIA_MAX_SLOTS];
};

static size_t align16(size_t n) {
    return (n + 15u) & ~(size_t)15u;
}

int lume_local_media_sender_connect(const LumeLocalMediaSenderConfig* cfg, LumeLocalMediaSender** out) {
    if (cfg == NULL || out == NULL || cfg->socket_path == NULL || cfg->socket_path[0] == '\0' ||
        !codec_valid(cfg->codec)) {
        return -EINVAL;
    }
    struct sockaddr_un addr;
    if (strlen(cfg->socket_path) >= sizeof addr.sun_path) {
        return -ENAMETOOLONG;
    }
    uint32_t slots = cfg->ring_slots != 0 ? cfg->ring_slots : LUME_LOCAL_MEDIA_DEFAULT_SLOTS;
    uint32_t slot_bytes = cfg->slot_bytes != 0 ? cfg->slot_bytes : LUME_LOCAL_DEFAULT_SENDER_SLOT;
    if (slots < LUME_LOCAL_MEDIA_MIN_SLOTS || slots > LUME_LOCAL_MEDIA_MAX_SLOTS ||
        slot_bytes == 0 || slot_bytes > LUME_LOCAL_MEDIA_LIMIT_MAX_AU) {
        return -EINVAL;
    }
    size_t slot_stride = align16((size_t)LUME_LOCAL_MEDIA_SLOT_HDR_BYTES + (size_t)slot_bytes);
    size_t total_shm = (size_t)slots * slot_stride;
    if (total_shm > LUME_LOCAL_MEDIA_MAX_TOTAL_SHM) {
        return -EINVAL;
    }

    *out = NULL;
    LumeLocalMediaSender* tx = calloc(1, sizeof *tx);
    if (tx == NULL) {
        return -ENOMEM;
    }
    tx->fd = -1;
    tx->shm_fd = -1;
    tx->tile_id = cfg->tile_id;
    tx->codec = cfg->codec;
    tx->ring_slots = slots;
    tx->slot_bytes = slot_bytes;
    tx->slot_stride = slot_stride;
    tx->shm_size = total_shm;

    tx->fd = socket(AF_UNIX, LUME_LOCAL_SOCK_TYPE, 0);
    if (tx->fd < 0) {
        int err = errno;
        lume_local_media_sender_close(tx);
        return -err;
    }
    configure_socket_fd(tx->fd);

    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, cfg->socket_path, sizeof addr.sun_path - 1);
    if (connect(tx->fd, (struct sockaddr*)&addr, (socklen_t)sizeof addr) != 0) {
        int err = errno;
        lume_local_media_sender_close(tx);
        return -err;
    }

    struct pollfd pfd = {tx->fd, POLLIN, 0};
    int pr = poll_retry(&pfd, 1, LUME_LOCAL_AUTH_TIMEOUT_MS);
    if (pr <= 0) {
        lume_local_media_sender_close(tx);
        return pr == 0 ? -ETIMEDOUT : -errno;
    }
    LumeLocalMediaMsg auth;
    ssize_t rn = local_recv_msg(tx->fd, &auth, NULL, false);
    if (rn <= 0 || auth.magic != LUME_LOCAL_MEDIA_MAGIC || auth.version != LUME_LOCAL_MEDIA_VERSION ||
        auth.type != LUME_LOCAL_MSG_AUTH_RESULT) {
        lume_local_media_sender_close(tx);
        return rn == 0 ? -EACCES : -EPROTO;
    }
    int32_t auth_status = (int32_t)auth.flags;
    if (auth_status != 0) {
        lume_local_media_sender_close(tx);
        return auth_status < 0 ? auth_status : -EACCES;
    }

    tx->shm_fd = create_local_shm_fd(total_shm);
    if (tx->shm_fd < 0) {
        int err = tx->shm_fd;
        lume_local_media_sender_close(tx);
        return err;
    }
    void* map = mmap(NULL, total_shm, PROT_READ | PROT_WRITE, MAP_SHARED, tx->shm_fd, 0);
    if (map == MAP_FAILED) {
        lume_local_media_sender_close(tx);
        return -ENOMEM;
    }
    tx->shm_map = map;

    LumeLocalMediaMsg hello;
    memset(&hello, 0, sizeof hello);
    hello.magic = LUME_LOCAL_MEDIA_MAGIC;
    hello.version = LUME_LOCAL_MEDIA_VERSION;
    hello.type = LUME_LOCAL_MSG_HELLO;
    hello.tile_id = tx->tile_id;
    hello.codec = tx->codec;
    hello.au_len = (uint32_t)tx->slot_stride;
    hello.seq = tx->ring_slots;
    hello.shm_offset = tx->shm_size;
    int rc = local_send_msg(tx->fd, &hello, tx->shm_fd, false);
    if (rc != 0) {
        lume_local_media_sender_close(tx);
        return rc;
    }

    *out = tx;
    return 0;
}

int lume_local_media_sender_send_au(LumeLocalMediaSender* tx, uint64_t seq, uint64_t capture_ts_us,
                                    uint64_t media_pts_us, const uint8_t* au, size_t len, uint32_t flags) {
    if (tx == NULL || au == NULL || len == 0) {
        return -EINVAL;
    }
    if (len > tx->slot_bytes) {
        return -EMSGSIZE;
    }
    uint32_t slot = tx->next_slot;
    tx->next_slot = (tx->next_slot + 1u) % tx->ring_slots;
    size_t offset = (size_t)slot * tx->slot_stride;

    uint64_t next_even = tx->slot_gen[slot] + 2u;
    if (next_even == 0u) {
        next_even = 2u;
    }
    uint64_t writing_odd = next_even - 1u;

    LumeLocalMediaSlotHdr* hdr = (LumeLocalMediaSlotHdr*)(void*)(tx->shm_map + offset);
    /* Mark slot odd before mutating payload so any concurrent reader detects the lap. */
    __atomic_store_n(&hdr->gen, writing_odd, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_ACQ_REL);
    hdr->au_len = (uint32_t)len;
    hdr->reserved = 0u;
    memcpy(tx->shm_map + offset + LUME_LOCAL_MEDIA_SLOT_HDR_BYTES, au, len);
    __atomic_store_n(&hdr->gen, next_even, __ATOMIC_RELEASE);
    tx->slot_gen[slot] = next_even;

    LumeLocalMediaMsg m;
    memset(&m, 0, sizeof m);
    m.magic = LUME_LOCAL_MEDIA_MAGIC;
    m.version = LUME_LOCAL_MEDIA_VERSION;
    m.type = LUME_LOCAL_MSG_AU;
    m.tile_id = tx->tile_id;
    m.codec = tx->codec;
    m.flags = flags;
    m.au_len = (uint32_t)len;
    m.seq = seq;
    m.capture_ts_us = capture_ts_us;
    m.media_pts_us = media_pts_us;
    m.shm_offset = offset;
    m.expected_gen = next_even;
    return local_send_msg(tx->fd, &m, -1, false);
}

int lume_local_media_sender_poll_key_request(LumeLocalMediaSender* tx, LumeLocalMediaKeyRequest* out,
                                             int timeout_ms) {
    if (tx == NULL || out == NULL) {
        return -EINVAL;
    }
    struct pollfd pfd = {tx->fd, POLLIN, 0};
    int pr = poll_retry(&pfd, 1, timeout_ms);
    if (pr < 0) {
        return -errno;
    }
    if (pr == 0) {
        return 0;
    }
    LumeLocalMediaMsg m;
    ssize_t n = local_recv_msg(tx->fd, &m, NULL, true);
    if (n == -EAGAIN) {
        return 0;
    }
    if (n == 0) {
        return -EPIPE;
    }
    if (n < 0) {
        return (int)n;
    }
    if (m.magic != LUME_LOCAL_MEDIA_MAGIC || m.version != LUME_LOCAL_MEDIA_VERSION ||
        m.type != LUME_LOCAL_MSG_KEY_REQUEST) {
        return -EBADMSG;
    }
    out->tile_id = m.tile_id;
    out->reason = m.codec;
    out->attempt = m.flags;
    return 1;
}

void lume_local_media_sender_close(LumeLocalMediaSender* tx) {
    if (tx == NULL) {
        return;
    }
    if (tx->shm_map != NULL) {
        munmap(tx->shm_map, tx->shm_size);
    }
    if (tx->shm_fd >= 0) {
        close(tx->shm_fd);
    }
    if (tx->fd >= 0) {
        close(tx->fd);
    }
    free(tx);
}
