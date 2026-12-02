/* SPDX-License-Identifier: GPL-3.0-only */
/* Local SEQPACKET helpers for the rtc/ wire protocol (Linux). */

#define _GNU_SOURCE
#include "lume_rtc_wire.h"

#include <errno.h>
#include <stdbool.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

uint64_t lume_wire_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

int lume_wire_socketpair(int fds[2]) {
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds) != 0) {
        return -errno;
    }
    /* The kernel clamps this to net.core.wmem_max; the default still holds a
     * couple of maximum-size AU fragments in flight. */
    int sz = 1 << 20;
    for (int i = 0; i < 2; ++i) {
        (void)setsockopt(fds[i], SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
    }
    return 0;
}

static int send_iov(int fd, struct iovec* iov, size_t iovcnt, int pass_fd) {
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } ctl;
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = iov;
    mh.msg_iovlen = iovcnt;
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
    for (;;) {
        if (sendmsg(fd, &mh, MSG_DONTWAIT | MSG_NOSIGNAL) >= 0) {
            return 0;
        }
        if (errno == EINTR) {
            continue;
        }
        return (errno == EWOULDBLOCK) ? -EAGAIN : -errno;
    }
}

int lume_wire_send(int fd, const void* msg, size_t len, int pass_fd) {
    if (fd < 0 || msg == NULL || len == 0) {
        return -EINVAL;
    }
    struct iovec iov = {(void*)(uintptr_t)msg, len};
    return send_iov(fd, &iov, 1, pass_fd);
}

int lume_wire_send_au(int fd, uint32_t tile_id, uint64_t seq, uint64_t capture_ts_us,
                      uint32_t codec, const uint8_t* au, size_t len) {
    if (fd < 0 || au == NULL || len == 0 || len > LUME_WIRE_MAX_AU) {
        return -EINVAL;
    }
    LumeWireAu m;
    memset(&m, 0, sizeof m);
    lume_wire_hdr(&m.h, LUME_WIRE_AU, tile_id, seq);
    m.capture_ts_us = capture_ts_us;
    m.codec = codec;
    m.au_len = (uint32_t)len;
    for (size_t off = 0; off < len;) {
        size_t chunk = len - off;
        if (chunk > LUME_WIRE_MAX_FRAG) {
            chunk = LUME_WIRE_MAX_FRAG;
        }
        m.frag_off = (uint32_t)off;
        m.flags = (off == 0 ? LUME_AU_FLAG_FIRST : 0u) |
                  (off + chunk == len ? LUME_AU_FLAG_LAST : 0u);
        struct iovec iov[2] = {{&m, sizeof m}, {(void*)(uintptr_t)(au + off), chunk}};
        int rc = send_iov(fd, iov, 2, -1);
        if (rc != 0) {
            return rc;
        }
        off += chunk;
    }
    return 0;
}

ssize_t lume_wire_recv(int fd, void* buf, size_t cap, int* out_fd, int flags) {
    enum { MAX_FDS = 4 };
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int) * MAX_FDS)];
    } ctl;
    if (out_fd != NULL) {
        *out_fd = -1;
    }
    struct iovec iov = {buf, cap};
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctl.buf;
    mh.msg_controllen = sizeof ctl.buf;

    ssize_t n;
    do {
        n = recvmsg(fd, &mh, flags | MSG_CMSG_CLOEXEC);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        return (errno == EWOULDBLOCK) ? -EAGAIN : -errno;
    }

    int fds[MAX_FDS];
    int nfds = 0;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&mh); c != NULL; c = CMSG_NXTHDR(&mh, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        size_t k = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < k && nfds < MAX_FDS; ++i) {
            memcpy(&fds[nfds++], CMSG_DATA(c) + i * sizeof(int), sizeof(int));
        }
    }

    bool truncated = (mh.msg_flags & MSG_TRUNC) != 0;
    /* A 0-byte SEQPACKET message reads like EOF; one carrying fds must not
     * hand them to a caller that is about to treat it as end of stream. */
    bool bad_fds = (mh.msg_flags & MSG_CTRUNC) != 0 || nfds > 1 || (nfds == 1 && out_fd == NULL) ||
                   (n == 0 && nfds > 0);
    if (truncated || bad_fds) {
        for (int i = 0; i < nfds; ++i) {
            close(fds[i]);
        }
        return truncated ? -EMSGSIZE : -EPROTO;
    }
    if (nfds == 1) {
        *out_fd = fds[0];
    }
    return n;
}
