/* SPDX-License-Identifier: GPL-3.0-only */
/* "LAF1" AF_UNIX audio ingress: one tile, one producer thread, fail-closed framing. */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* struct ucred for SO_PEERCRED */
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1 /* getpeereid */
#endif

#include "lume_audio_laf1.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "LAF1 payloads are little-endian PCM and are pushed to the bus without swapping"
#endif

#define LAF1_MAX_PAYLOAD ((size_t)LUME_AUDIO_LAF1_MAX_FRAMES * LUME_AUDIO_CHANNELS * sizeof(float))
/* Packets handled per wake-up before poll() runs again, so destroy() is never starved. */
#define LAF1_PACKETS_PER_WAKE 64u

struct LumeAudioLaf1Ingress {
    LumeAudioBus *bus;
    uint32_t tile_id;
    int listen_fd;
    int lock_fd;
    int wake_rd;
    int wake_wr;
    int client_fd;
    size_t have;               /* bytes of the current packet already read */
    LumeAudioLaf1Header hdr;   /* valid once have >= LUME_AUDIO_LAF1_HEADER_SIZE */
    pthread_t thread;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    char lock_path[sizeof(((struct sockaddr_un *)0)->sun_path) + 8u];
    bool bound_id_valid;
    dev_t bound_dev;
    ino_t bound_ino;
    bool lock_id_valid;
    dev_t lock_dev;
    ino_t lock_ino;

    atomic_uint_fast64_t connections_accepted;
    atomic_uint_fast64_t connections_refused;
    atomic_uint_fast64_t packets_pushed;
    atomic_uint_fast64_t packets_rejected;
    atomic_uint_fast64_t frames_pushed;
    atomic_uint_fast64_t frames_dropped;

    union {
        uint8_t bytes[LUME_AUDIO_LAF1_HEADER_SIZE + LAF1_MAX_PAYLOAD];
        float align_f32;
    } buf;
};

static uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t get_le64(const uint8_t *p) {
    return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}

int lume_audio_laf1_decode_header(const uint8_t in[LUME_AUDIO_LAF1_HEADER_SIZE],
                                  LumeAudioLaf1Header *out) {
    if (in == NULL || out == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    LumeAudioLaf1Header h;
    h.magic = get_le32(in + 0);
    h.version = get_le16(in + 4);
    h.codec = in[6];
    h.channels = in[7];
    h.sample_rate_hz = get_le32(in + 8);
    h.tile_id = get_le32(in + 12);
    h.frames = get_le32(in + 16);
    h.data_bytes = get_le32(in + 20);
    h.pts_us = get_le64(in + 24);

    size_t sample_bytes;
    if (h.codec == (uint8_t)LUME_AUDIO_CODEC_PCM_F32) {
        sample_bytes = sizeof(float);
    } else if (h.codec == (uint8_t)LUME_AUDIO_CODEC_PCM_S16) {
        sample_bytes = sizeof(int16_t);
    } else {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (h.magic != LUME_AUDIO_LAF1_MAGIC || h.version != LUME_AUDIO_LAF1_VERSION ||
        h.channels != LUME_AUDIO_CHANNELS || h.sample_rate_hz != LUME_AUDIO_SAMPLE_RATE ||
        h.tile_id == 0u || h.frames == 0u || h.frames > LUME_AUDIO_LAF1_MAX_FRAMES ||
        (size_t)h.data_bytes != (size_t)h.frames * LUME_AUDIO_CHANNELS * sample_bytes) {
        return LUME_AUDIO_ERR_INVALID;
    }
    *out = h;
    return LUME_AUDIO_OK;
}

static void set_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
    }
}

static bool set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    return fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

static bool peer_is_same_user(int fd) {
#if defined(SO_PEERCRED)
    struct ucred cred;
    socklen_t len = (socklen_t)sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len != sizeof(cred)) {
        return false;
    }
    return cred.uid == geteuid();
#else
    uid_t uid;
    gid_t gid;
    if (getpeereid(fd, &uid, &gid) != 0) {
        return false;
    }
    return uid == geteuid();
#endif
}

static void close_client(LumeAudioLaf1Ingress *in) {
    if (in->client_fd >= 0) {
        close(in->client_fd);
        in->client_fd = -1;
        /* Discard queued PCM from the closed/revoked/replaced producer immediately
         * so MIX_ALL or FOCUS never keeps playing audio after session revocation or switch. */
        (void)lume_audio_bus_flush_tile(in->bus, in->tile_id);
    }
    in->have = 0u;
}

static void reject_client(LumeAudioLaf1Ingress *in) {
    atomic_fetch_add_explicit(&in->packets_rejected, 1u, memory_order_relaxed);
    close_client(in);
}

static void accept_client(LumeAudioLaf1Ingress *in) {
    int fd = accept(in->listen_fd, NULL, NULL);
    if (fd < 0) {
        return;
    }
    set_cloexec(fd);
    if (!peer_is_same_user(fd) || !set_nonblock(fd)) {
        close(fd);
        atomic_fetch_add_explicit(&in->connections_refused, 1u, memory_order_relaxed);
        return;
    }
    close_client(in);
    in->client_fd = fd;
    atomic_fetch_add_explicit(&in->connections_accepted, 1u, memory_order_relaxed);
}

static void push_packet(LumeAudioLaf1Ingress *in) {
    const LumeAudioLaf1Header *h = &in->hdr;
    LumeAudioFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.tile_id = h->tile_id;
    frame.sample_rate_hz = h->sample_rate_hz;
    frame.channels = h->channels;
    frame.codec = (LumeAudioCodec)h->codec;
    frame.pts_us = h->pts_us;
    frame.data = in->buf.bytes + LUME_AUDIO_LAF1_HEADER_SIZE;
    frame.data_bytes = h->data_bytes;
    frame.frames = h->frames;

    size_t written = 0u;
    int rc = lume_audio_bus_push_contract_frame(in->bus, &frame, &written);
    if (rc != LUME_AUDIO_OK || written > h->frames) {
        written = 0u;
    } else {
        atomic_fetch_add_explicit(&in->packets_pushed, 1u, memory_order_relaxed);
        atomic_fetch_add_explicit(&in->frames_pushed, (uint64_t)written, memory_order_relaxed);
    }
    atomic_fetch_add_explicit(&in->frames_dropped, (uint64_t)(h->frames - written),
                              memory_order_relaxed);
}

/* Reads whatever the connection has; returns once it would block or after a packet budget. */
static void read_client(LumeAudioLaf1Ingress *in) {
    unsigned packets = 0u;
    while (in->client_fd >= 0 && packets < LAF1_PACKETS_PER_WAKE) {
        size_t need = (in->have < LUME_AUDIO_LAF1_HEADER_SIZE)
                          ? LUME_AUDIO_LAF1_HEADER_SIZE
                          : LUME_AUDIO_LAF1_HEADER_SIZE + (size_t)in->hdr.data_bytes;
        ssize_t n = recv(in->client_fd, in->buf.bytes + in->have, need - in->have, 0);
        if (n == 0) {
            close_client(in);
            return;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                close_client(in);
            }
            return;
        }
        in->have += (size_t)n;
        if (in->have < need) {
            continue;
        }
        if (need == LUME_AUDIO_LAF1_HEADER_SIZE) {
            if (lume_audio_laf1_decode_header(in->buf.bytes, &in->hdr) != LUME_AUDIO_OK ||
                in->hdr.tile_id != in->tile_id) {
                reject_client(in);
                return;
            }
            continue; /* data_bytes > 0 always: read the payload next */
        }
        push_packet(in);
        in->have = 0u;
        packets++;
    }
}

static void *ingress_thread(void *arg) {
    LumeAudioLaf1Ingress *in = (LumeAudioLaf1Ingress *)arg;
    for (;;) {
        struct pollfd pfd[3];
        pfd[0].fd = in->wake_rd;
        pfd[1].fd = in->listen_fd;
        pfd[2].fd = in->client_fd;
        for (size_t i = 0u; i < 3u; i++) {
            pfd[i].events = POLLIN;
            pfd[i].revents = 0;
        }
        nfds_t nfds = (in->client_fd >= 0) ? 3u : 2u;
        if (poll(pfd, nfds, -1) < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == ENOMEM) {
                continue;
            }
            break;
        }
        if (pfd[0].revents != 0) {
            break;
        }
        /* The connection first: accept() may replace it. */
        if (nfds == 3u && pfd[2].revents != 0) {
            read_client(in);
        }
        if ((pfd[1].revents & POLLIN) != 0) {
            accept_client(in);
        }
    }
    close_client(in);
    return NULL;
}

static void close_fd(int *fd) {
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

static void free_ingress(LumeAudioLaf1Ingress *in, bool bound) {
    close_fd(&in->listen_fd);
    close_fd(&in->wake_rd);
    close_fd(&in->wake_wr);
    if (bound && in->bound_id_valid) {
        struct stat cur;
        if (lstat(in->path, &cur) == 0 && S_ISSOCK(cur.st_mode) &&
            cur.st_dev == in->bound_dev && cur.st_ino == in->bound_ino) {
            (void)unlink(in->path);
        }
    }
    /* Unlink our sibling ownership lockfile only while still holding LOCK_EX and matching inode. */
    if (in->lock_id_valid) {
        struct stat cur_lock;
        if (lstat(in->lock_path, &cur_lock) == 0 && S_ISREG(cur_lock.st_mode) &&
            cur_lock.st_dev == in->lock_dev && cur_lock.st_ino == in->lock_ino) {
            (void)unlink(in->lock_path);
        }
    }
    close_fd(&in->lock_fd);
    free(in);
}

/* Acquire a non-blocking per-path exclusive ownership lock (<socket_path>.lock) so overlapping
 * starts are serialized without ever issuing a data connect() against a live listener. */
static int acquire_path_lock(LumeAudioLaf1Ingress *in) {
    int n = snprintf(in->lock_path, sizeof(in->lock_path), "%s.lock", in->path);
    if (n <= 0 || (size_t)n >= sizeof(in->lock_path)) {
        return LUME_AUDIO_ERR_INVALID;
    }
    for (int attempt = 0; attempt < 8; attempt++) {
        int fd = open(in->lock_path, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, S_IRUSR | S_IWUSR);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            return (errno == ELOOP) ? LUME_AUDIO_ERR_EXISTS : LUME_AUDIO_ERR_IO;
        }
        set_cloexec(fd);
        struct stat fst;
        if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode)) {
            close(fd);
            return LUME_AUDIO_ERR_EXISTS;
        }
        int flrc;
        do {
            flrc = flock(fd, LOCK_EX | LOCK_NB);
        } while (flrc != 0 && errno == EINTR);
        if (flrc != 0) {
            int saved = errno;
            close(fd);
            return (saved == EWOULDBLOCK || saved == EAGAIN) ? LUME_AUDIO_ERR_EXISTS
                                                             : LUME_AUDIO_ERR_IO;
        }
        struct stat lst;
        if (lstat(in->lock_path, &lst) != 0 || lst.st_dev != fst.st_dev ||
            lst.st_ino != fst.st_ino) {
            /* Previous owner unlinked the lockfile just as it released the lock; retry cleanly. */
            close(fd);
            continue;
        }
        in->lock_fd = fd;
        in->lock_dev = fst.st_dev;
        in->lock_ino = fst.st_ino;
        in->lock_id_valid = true;
        return LUME_AUDIO_OK;
    }
    return LUME_AUDIO_ERR_EXISTS;
}

int lume_audio_laf1_ingress_create(LumeAudioBus *bus, const char *socket_path,
                                   uint32_t tile_id, LumeAudioLaf1Ingress **out) {
    if (out != NULL) {
        *out = NULL;
    }
    if (bus == NULL || socket_path == NULL || out == NULL || tile_id == 0u) {
        return LUME_AUDIO_ERR_INVALID;
    }
    size_t len = strlen(socket_path);
    struct sockaddr_un addr;
    if (len == 0u || len >= sizeof(addr.sun_path)) {
        return LUME_AUDIO_ERR_INVALID;
    }

    LumeAudioLaf1Ingress *in = (LumeAudioLaf1Ingress *)calloc(1u, sizeof(*in));
    if (in == NULL) {
        return LUME_AUDIO_ERR_NOMEM;
    }
    in->bus = bus;
    in->tile_id = tile_id;
    in->listen_fd = in->lock_fd = in->wake_rd = in->wake_wr = in->client_fd = -1;
    memcpy(in->path, socket_path, len + 1u);
    atomic_init(&in->connections_accepted, 0u);
    atomic_init(&in->connections_refused, 0u);
    atomic_init(&in->packets_pushed, 0u);
    atomic_init(&in->packets_rejected, 0u);
    atomic_init(&in->frames_pushed, 0u);
    atomic_init(&in->frames_dropped, 0u);

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, in->path, len + 1u);

    /* Serialize create/unlink with an exclusive per-path lockfile; never probe via connect(). */
    int lock_rc = acquire_path_lock(in);
    if (lock_rc != LUME_AUDIO_OK) {
        free_ingress(in, false);
        return lock_rc;
    }

    /* Holding the exclusive path lock guarantees no live LAF1 ingress owns this path;
     * replace only a stale socket and still refuse any non-socket entry. */
    struct stat st;
    if (lstat(in->path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            free_ingress(in, false);
            return LUME_AUDIO_ERR_EXISTS;
        }
        if (unlink(in->path) != 0 && errno != ENOENT) {
            free_ingress(in, false);
            return LUME_AUDIO_ERR_IO;
        }
    } else if (errno != ENOENT) {
        free_ingress(in, false);
        return LUME_AUDIO_ERR_IO;
    }

    int pipe_fds[2];
    if (pipe(pipe_fds) != 0) {
        free_ingress(in, false);
        return LUME_AUDIO_ERR_IO;
    }
    in->wake_rd = pipe_fds[0];
    in->wake_wr = pipe_fds[1];
    set_cloexec(in->wake_rd);
    set_cloexec(in->wake_wr);

    in->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (in->listen_fd < 0) {
        free_ingress(in, false);
        return LUME_AUDIO_ERR_IO;
    }
    set_cloexec(in->listen_fd);
    if (bind(in->listen_fd, (const struct sockaddr *)&addr, (socklen_t)sizeof(addr)) != 0) {
        int bind_err = errno;
        free_ingress(in, false);
        return (bind_err == EADDRINUSE) ? LUME_AUDIO_ERR_EXISTS : LUME_AUDIO_ERR_IO;
    }
    struct stat bound_st;
    if (lstat(in->path, &bound_st) != 0 || !S_ISSOCK(bound_st.st_mode)) {
        free_ingress(in, false);
        return LUME_AUDIO_ERR_IO;
    }
    in->bound_dev = bound_st.st_dev;
    in->bound_ino = bound_st.st_ino;
    in->bound_id_valid = true;
    if (chmod(in->path, S_IRUSR | S_IWUSR) != 0 || listen(in->listen_fd, 4) != 0 ||
        !set_nonblock(in->listen_fd)) {
        free_ingress(in, true);
        return LUME_AUDIO_ERR_IO;
    }
    if (pthread_create(&in->thread, NULL, ingress_thread, in) != 0) {
        free_ingress(in, true);
        return LUME_AUDIO_ERR_NOMEM;
    }
    *out = in;
    return LUME_AUDIO_OK;
}

void lume_audio_laf1_ingress_destroy(LumeAudioLaf1Ingress *ingress) {
    if (ingress == NULL) {
        return;
    }
    const char wake = 'q';
    ssize_t n;
    do {
        n = write(ingress->wake_wr, &wake, 1u);
    } while (n < 0 && errno == EINTR);
    (void)pthread_join(ingress->thread, NULL);
    free_ingress(ingress, true);
}

void lume_audio_laf1_ingress_get_stats(const LumeAudioLaf1Ingress *ingress,
                                       LumeAudioLaf1IngressStats *out) {
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (ingress == NULL) {
        return;
    }
    LumeAudioLaf1Ingress *in = (LumeAudioLaf1Ingress *)ingress;
    out->connections_accepted = atomic_load_explicit(&in->connections_accepted, memory_order_relaxed);
    out->connections_refused = atomic_load_explicit(&in->connections_refused, memory_order_relaxed);
    out->packets_pushed = atomic_load_explicit(&in->packets_pushed, memory_order_relaxed);
    out->packets_rejected = atomic_load_explicit(&in->packets_rejected, memory_order_relaxed);
    out->frames_pushed = atomic_load_explicit(&in->frames_pushed, memory_order_relaxed);
    out->frames_dropped = atomic_load_explicit(&in->frames_dropped, memory_order_relaxed);
}
