/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "airplay_local_transport.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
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
#ifndef F_SEAL_SEAL
#define F_SEAL_SEAL 0x0001
#endif
#ifndef F_SEAL_SHRINK
#define F_SEAL_SHRINK 0x0002
#endif
#ifndef F_SEAL_GROW
#define F_SEAL_GROW 0x0004
#endif
#define LMT_SOCK_TYPE SOCK_SEQPACKET
#define LMT_IS_SEQPACKET 1
#else
#define LMT_SOCK_TYPE SOCK_STREAM
#define LMT_IS_SEQPACKET 0
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0
#endif

#define LMT_AUTH_TIMEOUT_MS 500
#define LMT_SEND_TIMEOUT_MS 200

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
static _Atomic uint32_t g_airplay_shm_seq = 1u;
#endif

static uint64_t lmt_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static int lmt_poll_retry(struct pollfd *fds, nfds_t nfds, int timeout_ms) {
    if (timeout_ms <= 0) {
        int r;
        do {
            r = poll(fds, nfds, timeout_ms);
        } while (r < 0 && errno == EINTR);
        return r;
    }
    uint64_t deadline = lmt_mono_ms() + (uint64_t)timeout_ms;
    for (;;) {
        uint64_t now = lmt_mono_ms();
        int rem = now < deadline ? (int)(deadline - now) : 0;
        int r = poll(fds, nfds, rem);
        if (r < 0 && errno == EINTR) {
            if (lmt_mono_ms() >= deadline) return 0;
            continue;
        }
        return r;
    }
}

static void lmt_set_cloexec(int fd) {
    if (fd >= 0) {
        int fl = fcntl(fd, F_GETFD);
        if (fl >= 0) (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
    }
}

static void lmt_configure_socket(int fd) {
    lmt_set_cloexec(fd);
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    int sz = 512 * 1024;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
    struct timeval tv;
    tv.tv_sec = LMT_SEND_TIMEOUT_MS / 1000;
    tv.tv_usec = (LMT_SEND_TIMEOUT_MS % 1000) * 1000;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int lmt_check_peer_uid(int fd) {
    uid_t my_uid = geteuid();
#if defined(__linux__)
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len != sizeof(cred)) {
        return -EACCES;
    }
    return (cred.uid == my_uid) ? 0 : -EACCES;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    uid_t euid = (uid_t)-1;
    gid_t egid = (gid_t)-1;
    if (getpeereid(fd, &euid, &egid) != 0) {
        return -EACCES;
    }
    return (euid == my_uid) ? 0 : -EACCES;
#else
    (void)fd;
    (void)my_uid;
    return -ENOTSUP;
#endif
}

static int lmt_create_shm_fd(size_t size) {
    if (size == 0u || size > LUME_AIRPLAY_LMT_MAX_TOTAL_SHM) {
        return -EINVAL;
    }
#if defined(__linux__)
    int fd = (int)syscall(__NR_memfd_create, "lume-airplay-lmt",
                          (unsigned int)(MFD_CLOEXEC | MFD_ALLOW_SEALING));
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
    uint32_t id = atomic_fetch_add(&g_airplay_shm_seq, 1u);
    snprintf(name, sizeof(name), "/lap_%u_%u",
             (unsigned int)(getpid() & 0xFFFFu), (unsigned int)(id & 0xFFFFu));
    int fd_shm = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd_shm >= 0) {
        (void)shm_unlink(name);
        lmt_set_cloexec(fd_shm);
        if (ftruncate(fd_shm, (off_t)size) != 0) {
            int err = errno;
            close(fd_shm);
            return -err;
        }
        return fd_shm;
    }
#endif
    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || tmpdir[0] == '\0') tmpdir = "/tmp";
    char path[256];
    int n = snprintf(path, sizeof(path), "%s/lume_airplay_lmt_XXXXXX", tmpdir);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return -ENAMETOOLONG;
    }
    int fd2 = mkstemp(path);
    if (fd2 < 0) return -errno;
    (void)unlink(path);
    lmt_set_cloexec(fd2);
    if (ftruncate(fd2, (off_t)size) != 0) {
        int err = errno;
        close(fd2);
        return -err;
    }
    return fd2;
#endif
}

static int lmt_send_msg(int fd, const lume_airplay_lmt_msg_t *msg, int pass_fd) {
    if (fd < 0 || !msg) return -EINVAL;
    const uint8_t *p = (const uint8_t *)msg;
    size_t sent = 0u;
    size_t total = sizeof(*msg);
    uint64_t deadline = lmt_mono_ms() + (uint64_t)LMT_SEND_TIMEOUT_MS;

    while (sent < total) {
        union {
            struct cmsghdr align;
            char buf[CMSG_SPACE(sizeof(int))];
        } ctl;
        struct iovec iov;
        iov.iov_base = (void *)(uintptr_t)(p + sent);
        iov.iov_len = total - sent;

        struct msghdr mh;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        if (sent == 0u && pass_fd >= 0) {
            memset(&ctl, 0, sizeof(ctl));
            mh.msg_control = ctl.buf;
            mh.msg_controllen = sizeof(ctl.buf);
            struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(c), &pass_fd, sizeof(int));
        }

        ssize_t n;
        do {
            n = sendmsg(fd, &mh, MSG_NOSIGNAL | MSG_DONTWAIT);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            int err = errno;
            if (err == EAGAIN || err == EWOULDBLOCK) {
                uint64_t now = lmt_mono_ms();
                if (now >= deadline) {
                    return -EPIPE;
                }
                int rem = (int)(deadline - now);
                struct pollfd pfd = {fd, POLLOUT, 0};
                if (lmt_poll_retry(&pfd, 1, rem) <= 0) {
                    return -EPIPE;
                }
                continue;
            }
            return -err;
        }
        if (n == 0) return -EPIPE;
        sent += (size_t)n;
#if LMT_IS_SEQPACKET
        if (sent != total) return -EMSGSIZE;
#endif
    }
    return 0;
}

static ssize_t lmt_recv_msg(int fd, lume_airplay_lmt_msg_t *out, bool nonblock) {
    uint8_t *dst = (uint8_t *)out;
    size_t got = 0u;
    size_t need = sizeof(*out);
    int flags = MSG_CMSG_CLOEXEC | (nonblock ? MSG_DONTWAIT : 0);

    while (got < need) {
        struct iovec iov;
        iov.iov_base = dst + got;
        iov.iov_len = need - got;
        struct msghdr mh;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;

        ssize_t n;
        do {
            n = recvmsg(fd, &mh, flags);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            int err = errno;
            if ((err == EAGAIN || err == EWOULDBLOCK) && got == 0u && nonblock) {
                return -EAGAIN;
            }
            if ((err == EAGAIN || err == EWOULDBLOCK) && got > 0u) {
                struct pollfd pfd = {fd, POLLIN, 0};
                if (lmt_poll_retry(&pfd, 1, 200) > 0) continue;
                return -EBADMSG;
            }
            return -err;
        }
        if (n == 0) {
            return (got == 0u) ? 0 : -EBADMSG;
        }
        if ((mh.msg_flags & MSG_TRUNC) != 0) {
            return -EMSGSIZE;
        }
        got += (size_t)n;
#if LMT_IS_SEQPACKET
        if (got != need) return -EBADMSG;
#endif
    }
    return (ssize_t)got;
}

static size_t lmt_align16(size_t n) {
    return (n + 15u) & ~(size_t)15u;
}

bool lume_airplay_parse_media_sock_cmd(const char *line, char *out_path, size_t out_cap) {
    if (!line || !out_path || out_cap == 0u) return false;
    static const char kPrefix[] = "MEDIA_SOCK";
    const size_t kLen = sizeof(kPrefix) - 1u;
    if (strncmp(line, kPrefix, kLen) != 0) return false;
    const char *p = line + kLen;
    if (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') return false;
    while (*p == ' ' || *p == '\t') p++;
    size_t len = strlen(p);
    while (len > 0u && (p[len - 1u] == '\r' || p[len - 1u] == '\n' ||
                        p[len - 1u] == ' ' || p[len - 1u] == '\t')) {
        len--;
    }
    if (len == 0u || (len == 1u && p[0] == '-')) {
        out_path[0] = '\0';
        return true;
    }
    if (len >= out_cap) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c < 0x20u || c == 0x7fu) return false;
    }
    memcpy(out_path, p, len);
    out_path[len] = '\0';
    return true;
}

void lume_airplay_lmt_init(lume_airplay_lmt_sender_t *tx) {
    if (!tx) return;
    memset(tx, 0, sizeof(*tx));
    tx->fd = -1;
    tx->shm_fd = -1;
}

bool lume_airplay_lmt_is_connected(const lume_airplay_lmt_sender_t *tx) {
    return tx != NULL && tx->fd >= 0 && tx->shm_map != NULL;
}

int lume_airplay_lmt_connect(
    lume_airplay_lmt_sender_t *tx,
    const char *socket_path,
    uint32_t tile_id,
    uint32_t codec,
    uint32_t ring_slots,
    uint32_t slot_bytes
) {
    if (!tx || !socket_path || socket_path[0] == '\0' || tile_id == 0u ||
        (codec != LUME_AIRPLAY_LMT_CODEC_H264 && codec != LUME_AIRPLAY_LMT_CODEC_H265)) {
        return -EINVAL;
    }
    struct sockaddr_un addr;
    size_t path_len = strlen(socket_path);
    if (path_len >= sizeof(addr.sun_path) || path_len >= sizeof(tx->socket_path)) {
        return -ENAMETOOLONG;
    }
    uint32_t slots = ring_slots ? ring_slots : LUME_AIRPLAY_LMT_DEFAULT_SLOTS;
    uint32_t sbytes = slot_bytes ? slot_bytes : LUME_AIRPLAY_LMT_DEFAULT_SLOT_SZ;
    if (slots < LUME_AIRPLAY_LMT_MIN_SLOTS || slots > LUME_AIRPLAY_LMT_MAX_SLOTS ||
        sbytes == 0u || sbytes > LUME_AIRPLAY_LMT_LIMIT_MAX_AU) {
        return -EINVAL;
    }
    size_t stride = lmt_align16((size_t)LUME_AIRPLAY_LMT_SLOT_HDR_BYTES + (size_t)sbytes);
    size_t total_shm = (size_t)slots * stride;
    if (total_shm > LUME_AIRPLAY_LMT_MAX_TOTAL_SHM) {
        return -EINVAL;
    }

    lume_airplay_lmt_close(tx);
    tx->tile_id = tile_id;
    tx->codec = codec;
    tx->ring_slots = slots;
    tx->slot_bytes = sbytes;
    tx->slot_stride = stride;
    tx->shm_size = total_shm;
    memcpy(tx->socket_path, socket_path, path_len + 1u);

    tx->fd = socket(AF_UNIX, LMT_SOCK_TYPE, 0);
    if (tx->fd < 0) {
        int err = errno;
        lume_airplay_lmt_close(tx);
        return -err;
    }
    lmt_configure_socket(tx->fd);

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1u);
    if (connect(tx->fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) != 0) {
        int err = errno;
        lume_airplay_lmt_close(tx);
        return -err;
    }

    int uid_rc = lmt_check_peer_uid(tx->fd);
    if (uid_rc != 0) {
        lume_airplay_lmt_close(tx);
        return uid_rc;
    }

    struct pollfd pfd = {tx->fd, POLLIN, 0};
    int pr = lmt_poll_retry(&pfd, 1, LMT_AUTH_TIMEOUT_MS);
    if (pr <= 0) {
        lume_airplay_lmt_close(tx);
        return (pr == 0) ? -ETIMEDOUT : -errno;
    }
    lume_airplay_lmt_msg_t auth;
    ssize_t rn = lmt_recv_msg(tx->fd, &auth, false);
    if (rn <= 0 || auth.magic != LUME_AIRPLAY_LMT_MAGIC ||
        auth.version != LUME_AIRPLAY_LMT_VERSION ||
        auth.type != LUME_AIRPLAY_LMT_MSG_AUTH_RESULT) {
        lume_airplay_lmt_close(tx);
        return (rn == 0) ? -EACCES : -EPROTO;
    }
    int32_t auth_status = (int32_t)auth.flags;
    if (auth_status != 0) {
        lume_airplay_lmt_close(tx);
        return auth_status < 0 ? auth_status : -EACCES;
    }

    tx->shm_fd = lmt_create_shm_fd(total_shm);
    if (tx->shm_fd < 0) {
        int err = tx->shm_fd;
        lume_airplay_lmt_close(tx);
        return err;
    }
    void *map = mmap(NULL, total_shm, PROT_READ | PROT_WRITE, MAP_SHARED, tx->shm_fd, 0);
    if (map == MAP_FAILED) {
        lume_airplay_lmt_close(tx);
        return -ENOMEM;
    }
    tx->shm_map = (uint8_t *)map;

    lume_airplay_lmt_msg_t hello;
    memset(&hello, 0, sizeof(hello));
    hello.magic = LUME_AIRPLAY_LMT_MAGIC;
    hello.version = LUME_AIRPLAY_LMT_VERSION;
    hello.type = LUME_AIRPLAY_LMT_MSG_HELLO;
    hello.tile_id = tx->tile_id;
    hello.codec = tx->codec;
    hello.au_len = (uint32_t)tx->slot_stride;
    hello.seq = tx->ring_slots;
    hello.shm_offset = tx->shm_size;
    int rc = lmt_send_msg(tx->fd, &hello, tx->shm_fd);
    if (rc != 0) {
        lume_airplay_lmt_close(tx);
        return rc;
    }
    return 0;
}

int lume_airplay_lmt_send_au(
    lume_airplay_lmt_sender_t *tx,
    uint64_t seq,
    uint64_t capture_ts_us,
    uint64_t media_pts_us,
    uint32_t codec,
    bool irap,
    const uint8_t *au,
    size_t len
) {
    if (!lume_airplay_lmt_is_connected(tx) || !au || len == 0u) {
        return -EINVAL;
    }
    if (codec != tx->codec) {
        return -EPROTOTYPE;
    }
    if (len > tx->slot_bytes) {
        return -EMSGSIZE;
    }

    uint32_t slot = tx->next_slot;
    tx->next_slot = (tx->next_slot + 1u) % tx->ring_slots;
    size_t offset = (size_t)slot * tx->slot_stride;

    uint64_t next_even = tx->slot_gen[slot] + 2u;
    if (next_even == 0u) next_even = 2u;
    uint64_t writing_odd = next_even - 1u;

    lume_airplay_lmt_slot_hdr_t *hdr =
        (lume_airplay_lmt_slot_hdr_t *)(void *)(tx->shm_map + offset);
    __atomic_store_n(&hdr->gen, writing_odd, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_ACQ_REL);
    hdr->au_len = (uint32_t)len;
    hdr->reserved = 0u;
    memcpy(tx->shm_map + offset + LUME_AIRPLAY_LMT_SLOT_HDR_BYTES, au, len);
    __atomic_store_n(&hdr->gen, next_even, __ATOMIC_RELEASE);
    tx->slot_gen[slot] = next_even;

    lume_airplay_lmt_msg_t m;
    memset(&m, 0, sizeof(m));
    m.magic = LUME_AIRPLAY_LMT_MAGIC;
    m.version = LUME_AIRPLAY_LMT_VERSION;
    m.type = LUME_AIRPLAY_LMT_MSG_AU;
    m.tile_id = tx->tile_id;
    m.codec = tx->codec;
    m.flags = irap ? LUME_AIRPLAY_LMT_FLAG_KEY : 0u;
    m.au_len = (uint32_t)len;
    m.seq = seq;
    m.capture_ts_us = capture_ts_us;
    m.media_pts_us = media_pts_us;
    m.shm_offset = offset;
    m.expected_gen = next_even;
    return lmt_send_msg(tx->fd, &m, -1);
}

int lume_airplay_lmt_poll_incoming(
    lume_airplay_lmt_sender_t *tx,
    uint32_t *out_reason,
    uint32_t *out_attempt
) {
    if (!lume_airplay_lmt_is_connected(tx)) {
        return -ENOTCONN;
    }
    struct pollfd pfd = {tx->fd, POLLIN, 0};
    int pr = lmt_poll_retry(&pfd, 1, 0);
    if (pr < 0) return -errno;
    if (pr == 0) return 0;

    lume_airplay_lmt_msg_t m;
    ssize_t n = lmt_recv_msg(tx->fd, &m, true);
    if (n == -EAGAIN) return 0;
    if (n == 0) return -EPIPE;
    if (n < 0) return (int)n;
    if (m.magic != LUME_AIRPLAY_LMT_MAGIC || m.version != LUME_AIRPLAY_LMT_VERSION ||
        m.type != LUME_AIRPLAY_LMT_MSG_KEY_REQUEST) {
        return -EBADMSG;
    }
    if (out_reason) *out_reason = m.codec;
    if (out_attempt) *out_attempt = m.flags;
    return 1;
}

void lume_airplay_lmt_close(lume_airplay_lmt_sender_t *tx) {
    if (!tx) return;
    if (tx->shm_map != NULL) {
        munmap(tx->shm_map, tx->shm_size);
        tx->shm_map = NULL;
    }
    tx->shm_size = 0u;
    if (tx->shm_fd >= 0) {
        close(tx->shm_fd);
        tx->shm_fd = -1;
    }
    if (tx->fd >= 0) {
        close(tx->fd);
        tx->fd = -1;
    }
    tx->next_slot = 0u;
    memset(tx->slot_gen, 0, sizeof(tx->slot_gen));
}
