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

#include "lume_miracast_egress.h"
#include "miracast_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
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
#define LUME_MC_D2_SOCK_TYPE SOCK_SEQPACKET
#define LUME_MC_D2_IS_SEQPACKET 1
#else
#define LUME_MC_D2_SOCK_TYPE SOCK_STREAM
#define LUME_MC_D2_IS_SEQPACKET 0
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0
#endif

#define LUME_MC_D2_DEFAULT_SLOT_BYTES (256u * 1024u)
#define LUME_MC_D2_AUTH_TIMEOUT_MS    2000
#define LUME_MC_EGRESS_CONNECT_MS     500
#define LUME_MC_EGRESS_WRITE_MS       200

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
static _Atomic uint32_t g_mc_shm_seq = 1u;
#endif

struct LumeMiracastEgress {
    uint32_t tile_id;
    uint32_t stream_id;
    uint32_t codec;
    uint64_t next_seq;

    LumeMiracastVideoTransportKind video_kind;

    /* D2 same-host SOCK_SEQPACKET + memfd (Linux) / SOCK_STREAM + shm (macOS). */
    int d2_fd;
    int d2_shm_fd;
    uint8_t *d2_shm_map;
    size_t d2_shm_size;
    uint32_t d2_ring_slots;
    uint32_t d2_slot_bytes;
    size_t d2_slot_stride;
    uint32_t d2_next_slot;
    uint64_t d2_slot_gen[LUME_LOCAL_MEDIA_MAX_SLOTS];

    /* Fallback LAU1 TCP socket. */
    int lau1_fd;

    /* Optional LAF1 local audio Unix socket + optional direct Contract 5 callback. */
    int audio_fd;
    LumeWfdAudioFrameFn audio_direct_cb;
    void *audio_direct_ctx;

    /* Fail-closed consent gate & visibility pause (atomic for cross-thread safety). */
    _Atomic bool consent_approved;
    _Atomic bool hidden_paused;

    _Atomic uint64_t video_aus_sent;
    _Atomic uint64_t video_gated_drops;
    _Atomic uint64_t video_hidden_drops;
    _Atomic uint64_t video_send_errors;
    _Atomic uint64_t audio_frames_sent;
    _Atomic uint64_t audio_gated_drops;
    _Atomic uint64_t audio_send_errors;
    bool audio_socket_connected;
};

static size_t align16(size_t n) {
    return (n + 15u) & ~(size_t)15u;
}

static void set_cloexec(int fd) {
    if (fd >= 0) {
        int fl = fcntl(fd, F_GETFD);
        if (fl >= 0) {
            (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
        }
    }
}

static void configure_fd(int fd) {
    set_cloexec(fd);
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

static int poll_retry(struct pollfd *fds, nfds_t nfds, int timeout_ms) {
    if (timeout_ms <= 0) {
        int r;
        do {
            r = poll(fds, nfds, timeout_ms);
        } while (r < 0 && errno == EINTR);
        return r;
    }
    uint64_t deadline = lume_mc_mono_ms() + (uint64_t)timeout_ms;
    for (;;) {
        uint64_t now = lume_mc_mono_ms();
        int rem = (now < deadline) ? (int)(deadline - now) : 0;
        int r = poll(fds, nfds, rem);
        if (r < 0 && errno == EINTR) {
            if (lume_mc_mono_ms() >= deadline) {
                return 0;
            }
            continue;
        }
        return r;
    }
}

static int connect_bounded(int fd, const struct sockaddr *addr, socklen_t len) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) return -errno;
    if (connect(fd, addr, len) != 0) {
        if (errno != EINPROGRESS) return -errno;
        struct pollfd pending = {.fd = fd, .events = POLLOUT};
        int rc = poll_retry(&pending, 1, LUME_MC_EGRESS_CONNECT_MS);
        if (rc <= 0) return rc == 0 ? -ETIMEDOUT : -errno;
        int error = 0;
        socklen_t size = sizeof(error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0) return -errno;
        if (error != 0) return -error;
    }
    return fcntl(fd, F_SETFL, flags) == 0 ? 0 : -errno;
}

static int write_exact(int fd, const uint8_t *buf, size_t len) {
    return lume_mc_send_all(fd, buf, len, LUME_MC_EGRESS_WRITE_MS);
}

static int read_exact(int fd, uint8_t *buf, size_t len) {
    size_t got = 0u;
    while (got < len) {
        ssize_t n;
        do {
            n = recv(fd, buf + got, len - got, 0);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            return -errno;
        }
        if (n == 0) {
            return -EPIPE;
        }
        got += (size_t)n;
    }
    return 0;
}

/* ---- LAU1 44-byte big-endian header ---- */

int lume_miracast_build_lau1_header(uint8_t out[LUME_LAU1_WIRE_HEADER_BYTES],
                                    uint32_t tile_id,
                                    uint32_t stream_id,
                                    uint64_t seq,
                                    uint64_t capture_ts_us,
                                    uint8_t codec,
                                    uint8_t flags,
                                    uint32_t au_len) {
    if (!out || tile_id == 0u || au_len == 0u || au_len > LUME_WFD_MAX_VIDEO_AU_BYTES) {
        return -EINVAL;
    }
    if ((flags & ~LUME_LAU1_WIRE_FLAG_KEY) != 0u) {
        return -EINVAL;
    }
    if (codec != LUME_WFD_VIDEO_CODEC_H264 && codec != LUME_WFD_VIDEO_CODEC_H265) {
        return -EINVAL;
    }

    lume_mc_put_be32(out + 0u, LUME_LAU1_WIRE_MAGIC);
    out[4] = LUME_LAU1_WIRE_VERSION;
    out[5] = LUME_LAU1_WIRE_TYPE_AU;
    out[6] = codec;
    out[7] = flags;
    lume_mc_put_be32(out + 8u, tile_id);
    lume_mc_put_be32(out + 12u, stream_id);
    lume_mc_put_be64(out + 16u, seq);
    lume_mc_put_be64(out + 24u, capture_ts_us);
    lume_mc_put_be32(out + 32u, au_len);
    lume_mc_put_be16(out + 36u, 0u); /* frag_index */
    lume_mc_put_be16(out + 38u, 1u); /* frag_count = 1 for TCP single-AU */
    lume_mc_put_be16(out + 40u, 0u); /* frag_size = 0 when frag_count == 1 */
    lume_mc_put_be16(out + 42u, 0u); /* reserved */
    return 0;
}

/* ---- LAF1 canonical 32-byte little-endian Contract 5 local audio framing ---- */

static int validate_audio_frame(const LumeAudioFrame *frame) {
    if (!frame || !frame->data || frame->tile_id == 0u) {
        return -EINVAL;
    }
    if (frame->sample_rate_hz != LUME_AUDIO_SAMPLE_RATE ||
        frame->channels != LUME_AUDIO_CHANNELS ||
        frame->reserved != 0u) {
        return -EINVAL;
    }
    if (frame->data_bytes == 0u || frame->data_bytes > LUME_LAF1_MAX_PAYLOAD_BYTES) {
        return -EMSGSIZE;
    }
    if (frame->codec == LUME_AUDIO_CODEC_PCM_F32) {
        if (frame->frames == 0u ||
            (size_t)frame->frames > LUME_LAF1_MAX_PAYLOAD_BYTES / (sizeof(float) * 2u) ||
            frame->data_bytes != (size_t)frame->frames * sizeof(float) * 2u) {
            return -EINVAL;
        }
    } else if (frame->codec == LUME_AUDIO_CODEC_PCM_S16) {
        if (frame->frames == 0u ||
            (size_t)frame->frames > LUME_LAF1_MAX_PAYLOAD_BYTES / (sizeof(int16_t) * 2u) ||
            frame->data_bytes != (size_t)frame->frames * sizeof(int16_t) * 2u) {
            return -EINVAL;
        }
    } else if (frame->codec == LUME_AUDIO_CODEC_OPUS) {
        if (frame->frames == 0u) {
            return -EINVAL;
        }
    } else {
        return -EINVAL;
    }
    return 0;
}

int lume_laf1_encode_header(const LumeAudioFrame *frame,
                            uint8_t out[LUME_LAF1_WIRE_HEADER_BYTES]) {
    if (!out) {
        return -EINVAL;
    }
    int rc = validate_audio_frame(frame);
    if (rc != 0) {
        return rc;
    }
    lume_mc_put_le32(out + 0u, LUME_LAF1_WIRE_MAGIC);
    lume_mc_put_le16(out + 4u, (uint16_t)LUME_LAF1_WIRE_VERSION);
    out[6] = (uint8_t)frame->codec;
    out[7] = (uint8_t)frame->channels;
    lume_mc_put_le32(out + 8u, frame->sample_rate_hz);
    lume_mc_put_le32(out + 12u, frame->tile_id);
    lume_mc_put_le32(out + 16u, frame->frames);
    lume_mc_put_le32(out + 20u, (uint32_t)frame->data_bytes);
    lume_mc_put_le64(out + 24u, frame->pts_us);
    return 0;
}

int lume_laf1_decode_header(const uint8_t buf[LUME_LAF1_WIRE_HEADER_BYTES],
                            LumeLaf1Header *out) {
    if (!buf || !out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    if (lume_mc_get_le32(buf + 0u) != LUME_LAF1_WIRE_MAGIC ||
        lume_mc_get_le16(buf + 4u) != LUME_LAF1_WIRE_VERSION) {
        return -EBADMSG;
    }
    uint8_t codec = buf[6];
    uint16_t channels = (uint16_t)buf[7];
    uint32_t sample_rate = lume_mc_get_le32(buf + 8u);
    uint32_t tile_id = lume_mc_get_le32(buf + 12u);
    uint32_t frames = lume_mc_get_le32(buf + 16u);
    uint32_t data_bytes = lume_mc_get_le32(buf + 20u);
    uint64_t pts_us = lume_mc_get_le64(buf + 24u);

    if (tile_id == 0u || channels != LUME_AUDIO_CHANNELS ||
        sample_rate != LUME_AUDIO_SAMPLE_RATE ||
        data_bytes == 0u || data_bytes > LUME_LAF1_MAX_PAYLOAD_BYTES ||
        frames == 0u) {
        return -EBADMSG;
    }
    if (codec == LUME_AUDIO_CODEC_PCM_F32) {
        if ((uint64_t)frames * 8u != (uint64_t)data_bytes) {
            return -EBADMSG;
        }
    } else if (codec == LUME_AUDIO_CODEC_PCM_S16) {
        if ((uint64_t)frames * 4u != (uint64_t)data_bytes) {
            return -EBADMSG;
        }
    } else if (codec != LUME_AUDIO_CODEC_OPUS) {
        return -EBADMSG;
    }

    out->codec = codec;
    out->channels = channels;
    out->tile_id = tile_id;
    out->sample_rate_hz = sample_rate;
    out->pts_us = pts_us;
    out->frames = frames;
    out->data_bytes = data_bytes;
    return 0;
}

int lume_laf1_send_frame(int fd, const LumeAudioFrame *frame) {
    if (fd < 0) {
        return -EINVAL;
    }
    uint8_t hdr[LUME_LAF1_WIRE_HEADER_BYTES];
    int rc = lume_laf1_encode_header(frame, hdr);
    if (rc != 0) {
        return rc;
    }
    rc = write_exact(fd, hdr, sizeof(hdr));
    if (rc != 0) {
        return rc;
    }
    return write_exact(fd, (const uint8_t *)frame->data, frame->data_bytes);
}

int lume_laf1_recv_frame(int fd,
                         LumeLaf1Header *out_hdr,
                         uint8_t *payload_buf,
                         size_t payload_cap) {
    if (fd < 0 || !out_hdr || !payload_buf) {
        return -EINVAL;
    }
    uint8_t hdr[LUME_LAF1_WIRE_HEADER_BYTES];
    int rc = read_exact(fd, hdr, sizeof(hdr));
    if (rc != 0) {
        return rc;
    }
    rc = lume_laf1_decode_header(hdr, out_hdr);
    if (rc != 0) {
        return rc;
    }
    if ((size_t)out_hdr->data_bytes > payload_cap) {
        return -ENOBUFS;
    }
    return read_exact(fd, payload_buf, (size_t)out_hdr->data_bytes);
}

/* ---- D2 SOCK_SEQPACKET + sealed memfd (Linux) / SOCK_STREAM + shm (macOS) ---- */

static int create_d2_shm_fd(size_t size) {
    if (size == 0u || size > LUME_LOCAL_MEDIA_MAX_TOTAL_SHM) {
        return -EINVAL;
    }
#if defined(__linux__)
    int fd = -1;
#if defined(__ANDROID__)
    fd = (int)syscall(__NR_memfd_create, "lume-miracast-media",
                      (unsigned int)(MFD_CLOEXEC | MFD_ALLOW_SEALING));
#else
    fd = memfd_create("lume-miracast-media", MFD_CLOEXEC | MFD_ALLOW_SEALING);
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
    uint32_t id = atomic_fetch_add(&g_mc_shm_seq, 1u);
    snprintf(name, sizeof(name), "/lmc_%u_%u",
             (unsigned)(getpid() & 0xFFFFu), (unsigned)(id & 0xFFFFu));
    int fd_shm = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd_shm >= 0) {
        (void)shm_unlink(name);
        set_cloexec(fd_shm);
        if (ftruncate(fd_shm, (off_t)size) != 0) {
            int err = errno;
            close(fd_shm);
            return -err;
        }
        return fd_shm;
    }
#endif
    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || tmpdir[0] == '\0') {
        tmpdir = "/tmp";
    }
    char path[256];
    int n = snprintf(path, sizeof(path), "%s/lume_mc_shm_XXXXXX", tmpdir);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return -ENAMETOOLONG;
    }
    int fd2 = mkstemp(path);
    if (fd2 < 0) {
        return -errno;
    }
    (void)unlink(path);
    set_cloexec(fd2);
    if (ftruncate(fd2, (off_t)size) != 0) {
        int err = errno;
        close(fd2);
        return -err;
    }
    return fd2;
#endif
}

static int d2_send_msg(int fd, const LumeLocalMediaMsg *msg, int pass_fd) {
    const uint8_t *p = (const uint8_t *)msg;
    size_t sent = 0u;
    size_t total = sizeof(*msg);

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
            return -errno;
        }
        if (n == 0) {
            return -EPIPE;
        }
        sent += (size_t)n;
#if LUME_MC_D2_IS_SEQPACKET
        if (sent != total) {
            return -EMSGSIZE;
        }
#endif
    }
    return 0;
}

static ssize_t d2_recv_msg(int fd, LumeLocalMediaMsg *out) {
    uint8_t *dst = (uint8_t *)out;
    size_t got = 0u;
    size_t need = sizeof(*out);
    int flags = MSG_CMSG_CLOEXEC | MSG_DONTWAIT;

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
            if (err == EAGAIN || err == EWOULDBLOCK) {
                if (got == 0u) {
                    return -EAGAIN;
                }
                /* Once partial bytes of a SOCK_STREAM header were read, finish cleanly or fail
                 * with -EPROTO so the caller closes the desynchronized stream. */
                struct pollfd pfd;
                pfd.fd = fd;
                pfd.events = POLLIN;
                pfd.revents = 0;
                int pr = poll_retry(&pfd, 1, 200);
                if (pr > 0) {
                    continue;
                }
                return -EPROTO;
            }
            return -err;
        }
        if (n == 0) {
            return (got == 0u) ? 0 : -EBADMSG;
        }
        got += (size_t)n;
#if LUME_MC_D2_IS_SEQPACKET
        if (got != need || (mh.msg_flags & MSG_TRUNC) != 0) {
            return -EBADMSG;
        }
#endif
    }
    return (ssize_t)got;
}

static int connect_d2_local(LumeMiracastEgress *eg, const LumeMiracastEgressConfig *cfg) {
    if (!cfg->d2_unix_path || cfg->d2_unix_path[0] == '\0') {
        return -ENOENT;
    }
    struct sockaddr_un addr;
    if (strlen(cfg->d2_unix_path) >= sizeof(addr.sun_path)) {
        return -ENAMETOOLONG;
    }

    uint32_t slots = (cfg->d2_ring_slots != 0u) ? cfg->d2_ring_slots : LUME_LOCAL_MEDIA_DEFAULT_SLOTS;
    uint32_t slot_bytes = (cfg->d2_slot_bytes != 0u) ? cfg->d2_slot_bytes : LUME_MC_D2_DEFAULT_SLOT_BYTES;
    if (slots < LUME_LOCAL_MEDIA_MIN_SLOTS || slots > LUME_LOCAL_MEDIA_MAX_SLOTS ||
        slot_bytes == 0u || slot_bytes > LUME_LOCAL_MEDIA_LIMIT_MAX_AU) {
        return -EINVAL;
    }
    size_t slot_stride = align16((size_t)LUME_LOCAL_MEDIA_SLOT_HDR_BYTES + (size_t)slot_bytes);
    size_t total_shm = (size_t)slots * slot_stride;
    if (total_shm > LUME_LOCAL_MEDIA_MAX_TOTAL_SHM) {
        return -EINVAL;
    }

    int fd = socket(AF_UNIX, LUME_MC_D2_SOCK_TYPE, 0);
    if (fd < 0) {
        return -errno;
    }
    configure_fd(fd);

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, cfg->d2_unix_path, sizeof(addr.sun_path) - 1u);
    int connected = connect_bounded(fd, (const struct sockaddr *)&addr, sizeof(addr));
    if (connected != 0) {
        close(fd);
        return connected;
    }

    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll_retry(&pfd, 1, LUME_MC_D2_AUTH_TIMEOUT_MS);
    if (pr <= 0) {
        close(fd);
        return (pr == 0) ? -ETIMEDOUT : -errno;
    }

    LumeLocalMediaMsg auth;
    ssize_t rn = d2_recv_msg(fd, &auth);
    if (rn <= 0 || auth.magic != LUME_LOCAL_MEDIA_MAGIC ||
        auth.version != LUME_LOCAL_MEDIA_VERSION ||
        auth.type != LUME_LOCAL_MSG_AUTH_RESULT) {
        close(fd);
        return (rn == 0) ? -EACCES : -EPROTO;
    }
    int32_t auth_status = (int32_t)auth.flags;
    if (auth_status != 0) {
        close(fd);
        return (auth_status < 0) ? auth_status : -EACCES;
    }

    int shm_fd = create_d2_shm_fd(total_shm);
    if (shm_fd < 0) {
        close(fd);
        return shm_fd;
    }
    void *map = mmap(NULL, total_shm, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (map == MAP_FAILED) {
        close(shm_fd);
        close(fd);
        return -ENOMEM;
    }

    LumeLocalMediaMsg hello;
    memset(&hello, 0, sizeof(hello));
    hello.magic = LUME_LOCAL_MEDIA_MAGIC;
    hello.version = LUME_LOCAL_MEDIA_VERSION;
    hello.type = LUME_LOCAL_MSG_HELLO;
    hello.tile_id = eg->tile_id;
    hello.codec = eg->codec;
    hello.au_len = (uint32_t)slot_stride;
    hello.seq = slots;
    hello.shm_offset = total_shm;

    int rc = d2_send_msg(fd, &hello, shm_fd);
    if (rc != 0) {
        munmap(map, total_shm);
        close(shm_fd);
        close(fd);
        return rc;
    }

    eg->d2_fd = fd;
    eg->d2_shm_fd = shm_fd;
    eg->d2_shm_map = (uint8_t *)map;
    eg->d2_shm_size = total_shm;
    eg->d2_ring_slots = slots;
    eg->d2_slot_bytes = slot_bytes;
    eg->d2_slot_stride = slot_stride;
    eg->d2_next_slot = 0u;
    eg->video_kind = LUME_MIRACAST_VIDEO_D2_LOCAL;
    return 0;
}

static int connect_lau1_tcp(LumeMiracastEgress *eg, const char *host, uint16_t port) {
    if (!host || host[0] == '\0' || port == 0u) {
        return -ENOENT;
    }
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        return -EHOSTUNREACH;
    }

    int fd = -1;
    int last_err = -ECONNREFUSED;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            last_err = -errno;
            continue;
        }
        configure_fd(fd);
        last_err = connect_bounded(fd, ai->ai_addr, ai->ai_addrlen);
        if (last_err == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        return last_err;
    }
    eg->lau1_fd = fd;
    eg->video_kind = LUME_MIRACAST_VIDEO_LAU1_TCP;
    return 0;
}

static int connect_audio_unix(const char *path) {
    if (!path || path[0] == '\0') {
        return -1;
    }
    struct sockaddr_un addr;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        return -ENAMETOOLONG;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -errno;
    }
    configure_fd(fd);
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1u);
    int connected = connect_bounded(fd, (const struct sockaddr *)&addr, sizeof(addr));
    if (connected != 0) {
        close(fd);
        return connected;
    }
    return fd;
}

int lume_miracast_egress_open(const LumeMiracastEgressConfig *cfg,
                              LumeMiracastEgress **out) {
    if (!cfg || !out || cfg->tile_id == 0u) {
        return -EINVAL;
    }
    if (cfg->codec != LUME_WFD_VIDEO_CODEC_H264 && cfg->codec != LUME_WFD_VIDEO_CODEC_H265) {
        return -EINVAL;
    }
    *out = NULL;

    LumeMiracastEgress *eg = (LumeMiracastEgress *)calloc(1u, sizeof(*eg));
    if (!eg) {
        return -ENOMEM;
    }
    eg->tile_id = cfg->tile_id;
    eg->stream_id = (cfg->stream_id != 0u) ? cfg->stream_id : 1u;
    eg->codec = cfg->codec;
    eg->next_seq = 1u;
    eg->d2_fd = -1;
    eg->d2_shm_fd = -1;
    eg->lau1_fd = -1;
    eg->audio_fd = -1;
    eg->audio_direct_cb = cfg->audio_direct_cb;
    eg->audio_direct_ctx = cfg->audio_direct_ctx;
    atomic_init(&eg->consent_approved, false); /* Always fail-closed on open! */
    atomic_init(&eg->hidden_paused, false);
    atomic_init(&eg->video_aus_sent, 0u);
    atomic_init(&eg->video_gated_drops, 0u);
    atomic_init(&eg->video_hidden_drops, 0u);
    atomic_init(&eg->video_send_errors, 0u);
    atomic_init(&eg->audio_frames_sent, 0u);
    atomic_init(&eg->audio_gated_drops, 0u);
    atomic_init(&eg->audio_send_errors, 0u);

    /* Primary: D2 same-host SOCK_SEQPACKET + memfd; fallback: LAU1 TCP. */
    int vrc = -ENOENT;
    bool video_requested = (cfg->d2_unix_path && cfg->d2_unix_path[0] != '\0') ||
                           (cfg->lau1_host && cfg->lau1_host[0] != '\0' && cfg->lau1_port != 0u);
    if (cfg->d2_unix_path && cfg->d2_unix_path[0] != '\0') {
        vrc = connect_d2_local(eg, cfg);
    }
    if (vrc != 0 && cfg->lau1_host && cfg->lau1_host[0] != '\0' && cfg->lau1_port != 0u) {
        vrc = connect_lau1_tcp(eg, cfg->lau1_host, cfg->lau1_port);
    }
    if (video_requested && vrc != 0) {
        lume_miracast_egress_close(eg);
        return vrc;
    }

    if (cfg->audio_unix_path && cfg->audio_unix_path[0] != '\0') {
        int afd = connect_audio_unix(cfg->audio_unix_path);
        if (afd < 0) {
            lume_miracast_egress_close(eg);
            return afd;
        }
        eg->audio_fd = afd;
        eg->audio_socket_connected = true;
    }

    *out = eg;
    return 0;
}

void lume_miracast_egress_close(LumeMiracastEgress *eg) {
    if (!eg) {
        return;
    }
    if (eg->d2_shm_map) {
        munmap(eg->d2_shm_map, eg->d2_shm_size);
    }
    if (eg->d2_shm_fd >= 0) {
        close(eg->d2_shm_fd);
    }
    if (eg->d2_fd >= 0) {
        close(eg->d2_fd);
    }
    if (eg->lau1_fd >= 0) {
        close(eg->lau1_fd);
    }
    if (eg->audio_fd >= 0) {
        close(eg->audio_fd);
    }
    free(eg);
}

void lume_miracast_egress_set_consent(LumeMiracastEgress *eg, bool approved) {
    if (!eg) {
        return;
    }
    atomic_store_explicit(&eg->consent_approved, approved, memory_order_release);
}

bool lume_miracast_egress_is_consented(const LumeMiracastEgress *eg) {
    return eg ? atomic_load_explicit(&eg->consent_approved, memory_order_acquire) : false;
}

void lume_miracast_egress_set_hidden(LumeMiracastEgress *eg, bool hidden) {
    if (!eg) {
        return;
    }
    atomic_store_explicit(&eg->hidden_paused, hidden, memory_order_release);
}

int lume_miracast_egress_push_video(LumeMiracastEgress *eg, const LumeWfdVideoAu *au) {
    if (!eg || !au || !au->data || au->len == 0u) {
        return -EINVAL;
    }
    if (au->codec != eg->codec) {
        atomic_fetch_add_explicit(&eg->video_send_errors, 1u, memory_order_relaxed);
        return -EINVAL;
    }
    if (!atomic_load_explicit(&eg->consent_approved, memory_order_acquire)) {
        atomic_fetch_add_explicit(&eg->video_gated_drops, 1u, memory_order_relaxed);
        return -EACCES;
    }
    if (atomic_load_explicit(&eg->hidden_paused, memory_order_acquire)) {
        atomic_fetch_add_explicit(&eg->video_hidden_drops, 1u, memory_order_relaxed);
        return 0;
    }
    if (au->len > LUME_WFD_MAX_VIDEO_AU_BYTES) {
        atomic_fetch_add_explicit(&eg->video_send_errors, 1u, memory_order_relaxed);
        return -EMSGSIZE;
    }

    uint64_t seq = eg->next_seq;
    int rc = 0;

    if (eg->video_kind == LUME_MIRACAST_VIDEO_D2_LOCAL) {
        if (au->len > eg->d2_slot_bytes) {
            atomic_fetch_add_explicit(&eg->video_send_errors, 1u, memory_order_relaxed);
            return -EMSGSIZE;
        }
        uint32_t slot = eg->d2_next_slot;
        eg->d2_next_slot = (eg->d2_next_slot + 1u) % eg->d2_ring_slots;
        size_t offset = (size_t)slot * eg->d2_slot_stride;

        uint64_t next_even = eg->d2_slot_gen[slot] + 2u;
        if (next_even == 0u) {
            next_even = 2u;
        }
        uint64_t writing_odd = next_even - 1u;

        LumeLocalMediaSlotHdr *hdr = (LumeLocalMediaSlotHdr *)(void *)(eg->d2_shm_map + offset);
        __atomic_store_n(&hdr->gen, writing_odd, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_ACQ_REL);
        hdr->au_len = (uint32_t)au->len;
        hdr->reserved = 0u;
        memcpy(eg->d2_shm_map + offset + LUME_LOCAL_MEDIA_SLOT_HDR_BYTES, au->data, au->len);
        __atomic_store_n(&hdr->gen, next_even, __ATOMIC_RELEASE);
        eg->d2_slot_gen[slot] = next_even;

        LumeLocalMediaMsg m;
        memset(&m, 0, sizeof(m));
        m.magic = LUME_LOCAL_MEDIA_MAGIC;
        m.version = LUME_LOCAL_MEDIA_VERSION;
        m.type = LUME_LOCAL_MSG_AU;
        m.tile_id = eg->tile_id;
        m.codec = eg->codec;
        m.flags = au->is_irap ? LUME_LOCAL_MEDIA_FLAG_KEY : 0u;
        m.au_len = (uint32_t)au->len;
        m.seq = seq;
        m.capture_ts_us = au->capture_ts_us;
        m.media_pts_us = au->media_pts_us;
        m.shm_offset = offset;
        m.expected_gen = next_even;

        rc = d2_send_msg(eg->d2_fd, &m, -1);
    } else if (eg->video_kind == LUME_MIRACAST_VIDEO_LAU1_TCP) {
        uint8_t hdr[LUME_LAU1_WIRE_HEADER_BYTES];
        uint8_t flags = au->is_irap ? LUME_LAU1_WIRE_FLAG_KEY : 0u;
        uint64_t ts = (au->media_pts_us != 0u) ? au->media_pts_us : au->capture_ts_us;
        rc = lume_miracast_build_lau1_header(hdr, eg->tile_id, eg->stream_id, seq, ts,
                                             (uint8_t)eg->codec, flags, (uint32_t)au->len);
        if (rc == 0) {
            rc = write_exact(eg->lau1_fd, hdr, sizeof(hdr));
        }
        if (rc == 0) {
            rc = write_exact(eg->lau1_fd, au->data, au->len);
        }
    } else {
        return -ENOTCONN;
    }

    if (rc != 0) {
        atomic_fetch_add_explicit(&eg->video_send_errors, 1u, memory_order_relaxed);
        return rc;
    }
    eg->next_seq++;
    atomic_fetch_add_explicit(&eg->video_aus_sent, 1u, memory_order_relaxed);
    return 0;
}

int lume_miracast_egress_push_audio(LumeMiracastEgress *eg, const LumeAudioFrame *frame) {
    if (!eg || !frame) {
        return -EINVAL;
    }
    if (!atomic_load_explicit(&eg->consent_approved, memory_order_acquire)) {
        atomic_fetch_add_explicit(&eg->audio_gated_drops, 1u, memory_order_relaxed);
        return -EACCES;
    }
    if (eg->audio_fd < 0 && !eg->audio_direct_cb) {
        return -ENOTCONN;
    }
    int rc = validate_audio_frame(frame);
    if (rc != 0) {
        atomic_fetch_add_explicit(&eg->audio_send_errors, 1u, memory_order_relaxed);
        return rc;
    }

    if (eg->audio_fd >= 0) {
        rc = lume_laf1_send_frame(eg->audio_fd, frame);
        if (rc != 0) {
            atomic_fetch_add_explicit(&eg->audio_send_errors, 1u, memory_order_relaxed);
            return rc;
        }
    }
    if (eg->audio_direct_cb) {
        eg->audio_direct_cb(eg->audio_direct_ctx, frame);
    }
    atomic_fetch_add_explicit(&eg->audio_frames_sent, 1u, memory_order_relaxed);
    return 0;
}

int lume_miracast_egress_poll_key_request(LumeMiracastEgress *eg,
                                          LumeLocalMediaKeyRequest *out,
                                          int timeout_ms) {
    if (!eg || !out) {
        return -EINVAL;
    }
    if (eg->video_kind != LUME_MIRACAST_VIDEO_D2_LOCAL || eg->d2_fd < 0) {
        return 0;
    }
    struct pollfd pfd;
    pfd.fd = eg->d2_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll_retry(&pfd, 1, timeout_ms);
    if (pr <= 0) {
        return (pr < 0) ? -errno : 0;
    }
    LumeLocalMediaMsg m;
    ssize_t n = d2_recv_msg(eg->d2_fd, &m);
    if (n == -EAGAIN) {
        return 0;
    }
    if (n == 0 || n == -EPROTO || n == -EBADMSG) {
        close(eg->d2_fd);
        eg->d2_fd = -1;
        eg->video_kind = LUME_MIRACAST_VIDEO_NONE;
        return (n == 0) ? -EPIPE : (int)n;
    }
    if (n < 0) {
        return (int)n;
    }
    if (m.magic != LUME_LOCAL_MEDIA_MAGIC || m.version != LUME_LOCAL_MEDIA_VERSION ||
        m.type != LUME_LOCAL_MSG_KEY_REQUEST) {
        close(eg->d2_fd);
        eg->d2_fd = -1;
        eg->video_kind = LUME_MIRACAST_VIDEO_NONE;
        return -EBADMSG;
    }
    out->tile_id = m.tile_id;
    out->reason = m.codec;
    out->attempt = m.flags;
    return 1;
}

void lume_miracast_egress_get_stats(const LumeMiracastEgress *eg,
                                    LumeMiracastEgressStats *out) {
    if (!eg || !out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->active_video_transport = eg->video_kind;
    out->audio_socket_connected = eg->audio_socket_connected;
    out->consent_approved = atomic_load_explicit(&eg->consent_approved, memory_order_acquire);
    out->hidden_paused = atomic_load_explicit(&eg->hidden_paused, memory_order_acquire);
    out->video_aus_sent = atomic_load_explicit(&eg->video_aus_sent, memory_order_relaxed);
    out->video_gated_drops = atomic_load_explicit(&eg->video_gated_drops, memory_order_relaxed);
    out->video_hidden_drops = atomic_load_explicit(&eg->video_hidden_drops, memory_order_relaxed);
    out->video_send_errors = atomic_load_explicit(&eg->video_send_errors, memory_order_relaxed);
    out->audio_frames_sent = atomic_load_explicit(&eg->audio_frames_sent, memory_order_relaxed);
    out->audio_gated_drops = atomic_load_explicit(&eg->audio_gated_drops, memory_order_relaxed);
    out->audio_send_errors = atomic_load_explicit(&eg->audio_send_errors, memory_order_relaxed);
}
