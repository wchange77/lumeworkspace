/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Portable hardware-independent "cpu_shm" decode backend for headless E2E
 * testing and host verification (Linux memfd + macOS POSIX shm / unlinked fd).
 *
 * Outputs Contract 1 LUME_HANDLE_CPU_SHM NV12 descriptors stamped with magic
 * and frame_seq, supports non-output fast-forward catch-up via min_render_seq,
 * and requires an IRAP to establish clean reference state.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "decode_backend.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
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

#include "lume_annexb.h"
#include "lume_frame_ingress.h"
#include "lume_rtc_wire.h"

#define CPU_SHM_BUFS (LUME_FRAME_POOL_MAX_IN_FLIGHT + 1u)
#define CPU_SHM_FRAME_MAGIC 0x4C554D45u /* "LUME" */

typedef struct CpuShmBuf {
    int fd;
    uint8_t* map;
    bool busy;
} CpuShmBuf;

typedef struct CpuShmQueueItem {
    uint64_t seq;
    uint32_t idx;
} CpuShmQueueItem;

typedef struct CpuShmDec {
    LumeDecOpts opts;
    uint32_t stride;
    uint32_t ver_stride;
    size_t size;
    bool active;
    bool ref_valid;
    uint64_t last_seq;
    _Atomic uint64_t min_render_seq;
    CpuShmBuf bufs[CPU_SHM_BUFS];
    pthread_mutex_t mu;
    pthread_cond_t cv;
    CpuShmQueueItem q[CPU_SHM_BUFS];
    uint32_t q_head;
    uint32_t q_len;
} CpuShmDec;

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
static _Atomic uint32_t g_shm_counter = 1u;
#endif

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static struct timespec cv_deadline(uint64_t deadline_us) {
    struct timespec ts;
#if defined(__APPLE__)
    uint64_t now = mono_us();
    uint64_t wait = deadline_us > now ? deadline_us - now : 0;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(wait / 1000000u);
    ts.tv_nsec += (long)(wait % 1000000u) * 1000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
#else
    ts.tv_sec = (time_t)(deadline_us / 1000000u);
    ts.tv_nsec = (long)(deadline_us % 1000000u) * 1000L;
#endif
    return ts;
}

static int create_anon_shm_fd(size_t size) {
    int fd = -1;
#if defined(__linux__)
#if defined(__ANDROID__)
    fd = (int)syscall(__NR_memfd_create, "lume-cpu-shm", (unsigned int)(MFD_CLOEXEC | MFD_ALLOW_SEALING));
#else
    fd = memfd_create("lume-cpu-shm", MFD_CLOEXEC | MFD_ALLOW_SEALING);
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
    /* POSIX shm_open + immediate shm_unlink (macOS / BSD). */
    char name[32];
    uint32_t id = atomic_fetch_add(&g_shm_counter, 1u);
    snprintf(name, sizeof name, "/lmc_%u_%u", (unsigned)(getpid() & 0xFFFFu), (unsigned)(id & 0xFFFFu));
    fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd >= 0) {
        (void)shm_unlink(name);
        (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
        if (ftruncate(fd, (off_t)size) != 0) {
            int err = errno;
            close(fd);
            return -err;
        }
        return fd;
    }
#endif
    /* Unlinked temporary file fallback if shm_open is restricted. */
    const char* tmpdir = getenv("TMPDIR");
    if (tmpdir == NULL || tmpdir[0] == '\0') {
        tmpdir = "/tmp";
    }
    char path[256];
    int n = snprintf(path, sizeof path, "%s/lume_cpushm_XXXXXX", tmpdir);
    if (n <= 0 || (size_t)n >= sizeof path) {
        return -ENAMETOOLONG;
    }
    fd = mkstemp(path);
    if (fd < 0) {
        return -errno;
    }
    (void)unlink(path);
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (ftruncate(fd, (off_t)size) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    return fd;
#endif
}

static void cpu_shm_close(void* p) {
    CpuShmDec* d = p;
    if (d == NULL) {
        return;
    }
    for (uint32_t i = 0; i < CPU_SHM_BUFS; ++i) {
        if (d->bufs[i].map != NULL) {
            munmap(d->bufs[i].map, d->size);
        }
        if (d->bufs[i].fd >= 0) {
            close(d->bufs[i].fd);
        }
    }
    pthread_cond_destroy(&d->cv);
    pthread_mutex_destroy(&d->mu);
    free(d);
}

static int cpu_shm_open(const LumeDecOpts* o, void** out) {
    if (o == NULL || out == NULL || o->width == 0 || o->height == 0 ||
        o->width > 4096u || o->height > 4096u ||
        (o->codec != LUME_CODEC_H264 && o->codec != LUME_CODEC_H265 && o->codec != LUME_CODEC_ANY)) {
        return -EINVAL;
    }
    CpuShmDec* d = calloc(1, sizeof *d);
    if (d == NULL) {
        return -ENOMEM;
    }
    for (uint32_t i = 0; i < CPU_SHM_BUFS; ++i) {
        d->bufs[i].fd = -1;
    }
    if (pthread_mutex_init(&d->mu, NULL) != 0) {
        free(d);
        return -ENOMEM;
    }
    pthread_condattr_t ca;
    int rc = pthread_condattr_init(&ca);
    if (rc == 0) {
#if !defined(__APPLE__)
        rc = pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
#endif
        if (rc == 0) {
            rc = pthread_cond_init(&d->cv, &ca);
        }
        pthread_condattr_destroy(&ca);
    }
    if (rc != 0) {
        pthread_mutex_destroy(&d->mu);
        free(d);
        return -rc;
    }

    d->opts = *o;
    if (d->opts.codec == LUME_CODEC_ANY) {
        d->opts.codec = 0;
    }
    d->stride = (o->width + 63u) & ~63u;
    d->ver_stride = (o->height + 15u) & ~15u;
    d->size = (size_t)d->stride * d->ver_stride * 3u / 2u;
    atomic_init(&d->min_render_seq, 0u);

    for (uint32_t i = 0; i < CPU_SHM_BUFS; ++i) {
        int fd = create_anon_shm_fd(d->size);
        if (fd < 0) {
            cpu_shm_close(d);
            return fd;
        }
        void* map = mmap(NULL, d->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) {
            close(fd);
            cpu_shm_close(d);
            return -ENOMEM;
        }
        d->bufs[i].fd = fd;
        d->bufs[i].map = map;
    }

    *out = d;
    return 0;
}

int lume_cpu_shm_activate(void* p) {
    CpuShmDec* d = p;
    if (d == NULL) {
        return -EINVAL;
    }
    pthread_mutex_lock(&d->mu);
    d->active = true;
    d->ref_valid = false;
    d->last_seq = 0;
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
    return 0;
}

void lume_cpu_shm_suspend(void* p) {
    CpuShmDec* d = p;
    if (d == NULL) {
        return;
    }
    pthread_mutex_lock(&d->mu);
    d->active = false;
    d->ref_valid = false;
    d->last_seq = 0;
    while (d->q_len > 0) {
        uint32_t idx = d->q[d->q_head].idx;
        d->bufs[idx].busy = false;
        d->q_head = (d->q_head + 1u) % CPU_SHM_BUFS;
        d->q_len--;
    }
    atomic_store(&d->min_render_seq, 0u);
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
}

int lume_cpu_shm_park(void* p) {
    lume_cpu_shm_suspend(p);
    return 0;
}

int lume_cpu_shm_recover(void* p, bool flush) {
    (void)flush;
    lume_cpu_shm_suspend(p);
    return lume_cpu_shm_activate(p);
}

void lume_cpu_shm_set_codec(void* p, uint32_t codec) {
    CpuShmDec* d = p;
    if (d != NULL) {
        pthread_mutex_lock(&d->mu);
        d->opts.codec = codec;
        pthread_mutex_unlock(&d->mu);
    }
}

void lume_cpu_shm_set_min_render_seq(void* p, uint64_t min_seq) {
    CpuShmDec* d = p;
    if (d != NULL) {
        atomic_store_explicit(&d->min_render_seq, min_seq, memory_order_release);
    }
}

static int cpu_shm_put_au(void* p, const uint8_t* au, size_t len, uint64_t seq) {
    CpuShmDec* d = p;
    if (d == NULL || au == NULL || len == 0) {
        return -EINVAL;
    }
    pthread_mutex_lock(&d->mu);
    if (!d->active) {
        pthread_mutex_unlock(&d->mu);
        return -EAGAIN;
    }
    bool is_key = lume_annexb_is_key(au, len, d->opts.codec);
    if (is_key) {
        d->ref_valid = true;
    } else if (!d->ref_valid) {
        pthread_mutex_unlock(&d->mu);
        return -EIO;
    }
    d->last_seq = seq;

    /* Non-output fast-forward catch-up: update reference state without rendering. */
    uint64_t min_seq = atomic_load_explicit(&d->min_render_seq, memory_order_acquire);
    if (min_seq != 0u && seq < min_seq) {
        pthread_mutex_unlock(&d->mu);
        return 0;
    }

    int free_idx = -1;
    for (uint32_t i = 0; i < CPU_SHM_BUFS; ++i) {
        if (!d->bufs[i].busy) {
            free_idx = (int)i;
            break;
        }
    }
    if (free_idx < 0 || d->q_len >= CPU_SHM_BUFS) {
        pthread_mutex_unlock(&d->mu);
        return -EAGAIN;
    }
    /* Clear min_render_seq only after confirming a free output slot was acquired. */
    if (min_seq != 0u && seq >= min_seq) {
        atomic_store_explicit(&d->min_render_seq, 0u, memory_order_release);
    }

    CpuShmBuf* b = &d->bufs[free_idx];
    b->busy = true;
    uint32_t header[4] = {CPU_SHM_FRAME_MAGIC, d->opts.width, d->opts.height, is_key ? 1u : 0u};
    memcpy(b->map, &seq, sizeof seq);
    if (d->size >= sizeof seq + sizeof header) {
        memcpy(b->map + sizeof seq, header, sizeof header);
    }

    CpuShmQueueItem* q = &d->q[(d->q_head + d->q_len) % CPU_SHM_BUFS];
    q->seq = seq;
    q->idx = (uint32_t)free_idx;
    d->q_len++;
    pthread_cond_signal(&d->cv);
    pthread_mutex_unlock(&d->mu);
    return 0;
}

static int cpu_shm_get_frame(void* p, LumeDecFrame* out, int timeout_ms) {
    CpuShmDec* d = p;
    uint64_t deadline = mono_us() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000u;
    pthread_mutex_lock(&d->mu);
    while (d->q_len == 0) {
        if (!d->active || mono_us() >= deadline) {
            pthread_mutex_unlock(&d->mu);
            return 0;
        }
        struct timespec ts = cv_deadline(deadline);
        pthread_cond_timedwait(&d->cv, &d->mu, &ts);
    }
    CpuShmQueueItem item = d->q[d->q_head];
    d->q_head = (d->q_head + 1u) % CPU_SHM_BUFS;
    d->q_len--;
    pthread_mutex_unlock(&d->mu);

    memset(out, 0, sizeof *out);
    out->seq = item.seq;
    out->fd = d->bufs[item.idx].fd;
    out->native_handle = d->bufs[item.idx].fd;
    out->width = d->opts.width;
    out->height = d->opts.height;
    out->stride[0] = out->stride[1] = d->stride;
    out->offset[0] = 0;
    out->offset[1] = d->stride * d->ver_stride;
    out->modifier = 0;
    out->format = LUME_FMT_NV12;
    out->handle_kind = LUME_HANDLE_CPU_SHM;
    out->priv = (void*)(uintptr_t)(item.idx + 1u);
    return 1;
}

static void cpu_shm_release(void* p, void* priv) {
    CpuShmDec* d = p;
    uintptr_t idx = (uintptr_t)priv - 1u;
    if (d == NULL || idx >= CPU_SHM_BUFS) {
        return;
    }
    pthread_mutex_lock(&d->mu);
    d->bufs[idx].busy = false;
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
}

const LumeDecBackend lume_backend_cpu_shm = {
    "cpu_shm", cpu_shm_open, cpu_shm_put_au, cpu_shm_get_frame, cpu_shm_release, cpu_shm_close,
};
