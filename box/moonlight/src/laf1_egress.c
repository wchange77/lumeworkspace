/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "laf1_egress.h"
#include "ml_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define LAF1_MAGIC 0x3146414Cu
#define LAF1_VERSION 1u
#define LAF1_HEADER_BYTES 32u
#define LAF1_MAX_PAYLOAD (64u * 1024u)
/* A packet is written whole or the connection is dropped; finishing a partial write may wait this
 * long, in total, for the receiver to drain (the audio thread must not stall longer). */
#define LAF1_FINISH_WRITE_MS 4

#ifdef MSG_NOSIGNAL
#define LAF1_SEND_FLAGS (MSG_DONTWAIT | MSG_NOSIGNAL)
#else
#define LAF1_SEND_FLAGS MSG_DONTWAIT
#endif

struct LumeMlLaf1Egress {
    pthread_mutex_t mu;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    int fd;
    uint64_t next_connect_ms;
    LumeMlLaf1Stats stats;
    uint8_t pkt[LAF1_HEADER_BYTES + LAF1_MAX_PAYLOAD]; /* heap with the struct: keeps the audio thread's stack small */
};

static void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xFFu);
}

static void put_le64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xFFu);
}

int lume_ml_laf1_create(const char *socket_path, LumeMlLaf1Egress **out) {
    if (!out) return -EINVAL;
    *out = NULL;
    if (!socket_path || socket_path[0] == '\0') return -EINVAL;
    LumeMlLaf1Egress *eg = (LumeMlLaf1Egress *)calloc(1u, sizeof(*eg));
    if (!eg) return -ENOMEM;
    if (strlen(socket_path) >= sizeof(eg->path)) {
        free(eg);
        return -EINVAL;
    }
    memcpy(eg->path, socket_path, strlen(socket_path) + 1u);
    eg->fd = -1;
    if (pthread_mutex_init(&eg->mu, NULL) != 0) {
        free(eg);
        return -ENOMEM;
    }
    *out = eg;
    return 0;
}

void lume_ml_laf1_destroy(LumeMlLaf1Egress *eg) {
    if (!eg) return;
    if (eg->fd >= 0) close(eg->fd);
    pthread_mutex_destroy(&eg->mu);
    free(eg);
}

static void close_locked(LumeMlLaf1Egress *eg) {
    if (eg->fd >= 0) {
        close(eg->fd);
        eg->fd = -1;
    }
}

static void connect_locked(LumeMlLaf1Egress *eg, uint64_t now_ms) {
    if (eg->fd >= 0 || now_ms < eg->next_connect_ms) return;
    eg->next_connect_ms = now_ms + LUME_ML_LAF1_RECONNECT_MS;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return;
    int fl = fcntl(fd, F_GETFL, 0);
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    memcpy(un.sun_path, eg->path, strlen(eg->path) + 1u);
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    /* An AF_UNIX connect to a listening socket completes at once (or fails at once with
     * ECONNREFUSED / ENOENT / EAGAIN when the backlog is full): no wait on the audio thread. */
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0 ||
        connect(fd, (struct sockaddr *)&un, (socklen_t)sizeof(un)) != 0) {
        close(fd);
        return;
    }
    eg->fd = fd;
    eg->stats.connects++;
}

int lume_ml_laf1_send_frame(void *ctx, const LumeAudioFrame *frame) {
    LumeMlLaf1Egress *eg = (LumeMlLaf1Egress *)ctx;
    if (!eg || !frame) return -EINVAL;
    if (!frame->data || frame->tile_id == 0u || frame->frames == 0u || frame->data_bytes == 0u ||
        frame->data_bytes > LAF1_MAX_PAYLOAD) {
        return -EINVAL;
    }
    pthread_mutex_lock(&eg->mu);
    /* Only decoded PCM leaves this process; an undecoded Opus frame has no consumer here. */
    if (frame->codec != LUME_AUDIO_CODEC_PCM_S16 || frame->channels != 2u ||
        frame->sample_rate_hz != 48000u ||
        frame->data_bytes != (size_t)frame->frames * 2u * sizeof(int16_t)) {
        eg->stats.packets_dropped++;
        pthread_mutex_unlock(&eg->mu);
        return 0;
    }
    connect_locked(eg, lume_ml_mono_ms());
    if (eg->fd < 0) {
        eg->stats.packets_dropped++;
        pthread_mutex_unlock(&eg->mu);
        return 0;
    }

    uint8_t *pkt = eg->pkt;
    put_le32(pkt + 0, LAF1_MAGIC);
    put_le16(pkt + 4, (uint16_t)LAF1_VERSION);
    pkt[6] = (uint8_t)LUME_AUDIO_CODEC_PCM_S16;
    pkt[7] = 2u;
    put_le32(pkt + 8, 48000u);
    put_le32(pkt + 12, frame->tile_id);
    put_le32(pkt + 16, frame->frames);
    put_le32(pkt + 20, (uint32_t)frame->data_bytes);
    put_le64(pkt + 24, frame->pts_us);
    memcpy(pkt + LAF1_HEADER_BYTES, frame->data, frame->data_bytes);
    const size_t total = LAF1_HEADER_BYTES + frame->data_bytes;

    size_t off = 0u;
    uint64_t deadline_ms = 0u;
    int rc = 0;
    while (off < total) {
        ssize_t n = send(eg->fd, pkt + off, total - off, LAF1_SEND_FLAGS);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (off == 0u) {
                rc = 1; /* nothing written: drop this packet, keep the connection */
                break;
            }
            /* Mid-packet: the stream must not be torn. Give the receiver a moment, then give up. */
            uint64_t now = lume_ml_mono_ms();
            if (deadline_ms == 0u) deadline_ms = now + LAF1_FINISH_WRITE_MS;
            if (now >= deadline_ms) {
                rc = 2;
                break;
            }
            struct pollfd pfd = { eg->fd, POLLOUT, 0 };
            (void)poll(&pfd, 1, (int)(deadline_ms - now));
            continue;
        }
        rc = 2; /* EPIPE, ECONNRESET, ... */
        break;
    }
    if (rc == 0) {
        eg->stats.packets_sent++;
    } else {
        eg->stats.packets_dropped++;
        if (rc == 2) {
            eg->stats.broken++;
            close_locked(eg);
        }
    }
    pthread_mutex_unlock(&eg->mu);
    return 0;
}

void lume_ml_laf1_get_stats(LumeMlLaf1Egress *eg, LumeMlLaf1Stats *out) {
    if (!eg || !out) return;
    pthread_mutex_lock(&eg->mu);
    *out = eg->stats;
    pthread_mutex_unlock(&eg->mu);
}
