/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Test-only backend: does not decode. Each accepted AU becomes an NV12 memfd
 * frame (LUME_HANDLE_CPU_SHM) stamped with its seq in the first 8 luma bytes,
 * so the self-test can prove the right buffer crossed both process hops.
 * Selected only by an explicit `--backend null`.
 */

#define _GNU_SOURCE
#include "decode_backend.h"

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "lume_frame_ingress.h"
#include "lume_rtc_wire.h"

#define NULL_BUFS 8u

typedef struct NullBuf {
    int fd;
    uint8_t* map;
    bool busy;
} NullBuf;

typedef struct NullQ {
    uint64_t seq;
    uint64_t ready_us;
    uint32_t idx;
} NullQ;

typedef struct NullDec {
    uint32_t width, height, stride, ver_stride, decode_us;
    size_t size;
    NullBuf buf[NULL_BUFS];
    pthread_mutex_t mu;
    pthread_cond_t cv;
    NullQ q[NULL_BUFS];
    uint32_t q_head, q_len;
} NullDec;

static void null_close(void* p) {
    NullDec* d = p;
    if (d == NULL) {
        return;
    }
    for (uint32_t i = 0; i < NULL_BUFS; ++i) {
        if (d->buf[i].map != NULL) {
            munmap(d->buf[i].map, d->size);
        }
        if (d->buf[i].fd >= 0) {
            close(d->buf[i].fd);
        }
    }
    pthread_cond_destroy(&d->cv);
    pthread_mutex_destroy(&d->mu);
    free(d);
}

static int null_open(const LumeDecOpts* o, void** out) {
    if (o->width == 0 || o->height == 0 || o->width > 8192 || o->height > 8192) {
        return -EINVAL;
    }
    NullDec* d = calloc(1, sizeof *d);
    if (d == NULL) {
        return -ENOMEM;
    }
    for (uint32_t i = 0; i < NULL_BUFS; ++i) {
        d->buf[i].fd = -1;
    }
    pthread_mutex_init(&d->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&d->cv, &ca);
    pthread_condattr_destroy(&ca);

    d->width = o->width;
    d->height = o->height;
    d->stride = (o->width + 63u) & ~63u; /* hardware-like alignment */
    d->ver_stride = (o->height + 15u) & ~15u;
    d->decode_us = o->decode_us;
    d->size = (size_t)d->stride * d->ver_stride * 3u / 2u;
    for (uint32_t i = 0; i < NULL_BUFS; ++i) {
        int fd = memfd_create("lume-null-frame", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, (off_t)d->size) != 0) {
            int err = errno;
            if (fd >= 0) {
                close(fd);
            }
            null_close(d);
            return -err;
        }
        d->buf[i].fd = fd;
        void* map = mmap(NULL, d->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) {
            null_close(d);
            return -ENOMEM;
        }
        d->buf[i].map = map;
    }
    *out = d;
    return 0;
}

static int null_put_au(void* p, const uint8_t* au, size_t len, uint64_t seq) {
    NullDec* d = p;
    (void)au;
    (void)len;
    pthread_mutex_lock(&d->mu);
    for (uint32_t i = 0; i < NULL_BUFS; ++i) {
        if (!d->buf[i].busy) {
            d->buf[i].busy = true;
            memcpy(d->buf[i].map, &seq, sizeof seq);
            NullQ* q = &d->q[(d->q_head + d->q_len) % NULL_BUFS];
            q->seq = seq;
            q->ready_us = lume_wire_now_us() + d->decode_us;
            q->idx = i;
            d->q_len++;
            pthread_cond_signal(&d->cv);
            break;
        }
    }
    /* All buffers held downstream: the frame is lost, like a stalled decoder. */
    pthread_mutex_unlock(&d->mu);
    return 0;
}

static int null_get_frame(void* p, LumeDecFrame* out, int timeout_ms) {
    NullDec* d = p;
    uint64_t deadline = lume_wire_now_us() + (uint64_t)timeout_ms * 1000u;
    pthread_mutex_lock(&d->mu);
    for (;;) {
        uint64_t now = lume_wire_now_us();
        uint64_t wake = deadline;
        if (d->q_len > 0) {
            if (d->q[d->q_head].ready_us <= now) {
                break;
            }
            if (d->q[d->q_head].ready_us < wake) {
                wake = d->q[d->q_head].ready_us;
            }
        }
        if (now >= deadline) {
            pthread_mutex_unlock(&d->mu);
            return 0;
        }
        struct timespec ts = {(time_t)(wake / 1000000u), (long)(wake % 1000000u) * 1000L};
        pthread_cond_timedwait(&d->cv, &d->mu, &ts);
    }
    NullQ q = d->q[d->q_head];
    d->q_head = (d->q_head + 1u) % NULL_BUFS;
    d->q_len--;
    pthread_mutex_unlock(&d->mu);

    memset(out, 0, sizeof *out);
    out->seq = q.seq;
    out->fd = d->buf[q.idx].fd;
    out->width = d->width;
    out->height = d->height;
    out->stride[0] = out->stride[1] = d->stride;
    out->offset[1] = d->stride * d->ver_stride;
    out->format = LUME_FMT_NV12;
    out->handle_kind = LUME_HANDLE_CPU_SHM;
    out->priv = (void*)(uintptr_t)(q.idx + 1u);
    return 1;
}

static void null_release(void* p, void* priv) {
    NullDec* d = p;
    uintptr_t idx = (uintptr_t)priv - 1u;
    if (idx >= NULL_BUFS) {
        return;
    }
    pthread_mutex_lock(&d->mu);
    d->buf[idx].busy = false;
    pthread_mutex_unlock(&d->mu);
}

const LumeDecBackend lume_backend_null = {
    "null", null_open, null_put_au, null_get_frame, null_release, null_close,
};
