/* SPDX-License-Identifier: GPL-3.0-only */
/* Fake Android NDK (media + hardware buffer subset) for host tests. */

#define _POSIX_C_SOURCE 200809L
#include "fake_ndk.h"

#include <android/hardware_buffer.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lume_annexb.h"
#include "lume_rtc_wire.h"

#define FAKE_IN_BUFS 4
#define FAKE_OUT_BUFS 4
#define FAKE_IN_CAP (2u * 1024u * 1024u)
#define FAKE_READER_QUEUE 8

struct AHardwareBuffer {
    int refs;
    uint64_t seq;
    bool corrupt;
    uint32_t width, height, stride;
    struct AHardwareBuffer* next_all; /* live buffers */
};

struct ANativeWindow {
    AImageReader* reader;
};

struct AImage {
    AImageReader* reader;
    AHardwareBuffer* ahb;
    int64_t ts_ns;
    AImageCropRect crop;
};

struct AImageReader {
    int32_t max_images;
    int32_t acquired;
    ANativeWindow win;
    AImageReader_ImageListener listener;
    bool has_listener;
    AImage* queue[FAKE_READER_QUEUE];
    int qlen;
};

struct AMediaFormat {
    char mime[32];
    int32_t width, height, max_width, max_height;
    bool low_latency;
};

typedef struct FakeIn {
    bool dequeued;
    uint8_t* buf;
} FakeIn;

typedef struct FakeOut {
    bool used, dequeued, corrupt;
    uint64_t pts;
    uint64_t ready_us;
    int32_t width, height;
} FakeOut;

struct AMediaCodec {
    uint32_t codec; /* LUME_CODEC_* */
    char name[64];
    bool configured, started, format_sent, error;
    AImageReader* reader;
    int32_t width, height, max_width, max_height;
    FakeIn in[FAKE_IN_BUFS];
    FakeOut out[FAKE_OUT_BUFS];
    bool ref_valid, have_last;
    uint64_t last_pts;
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static FakeNdkStats g_st;
static char g_name[64] = "c2.example.video.decoder";
static char g_retry_name[64];
static bool g_name_used;
static bool g_reject_low_latency;
static uint32_t g_decode_us;
static int g_faults[FAKE_FAULT_COUNT];
static AHardwareBuffer* g_all;
static bool g_hold[FAKE_CALL_COUNT];
static unsigned g_held[FAKE_CALL_COUNT];
static uint32_t g_delete_delay_us;
static bool g_stride_zero;
static int32_t g_stream_w, g_stream_h; /* 0 = the configured size */

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* Waits on g_cv (g_mu held) until about deadline_us (monotonic). */
static void wait_until(uint64_t deadline_us) {
    uint64_t now = now_us();
    if (now >= deadline_us) {
        return;
    }
    uint64_t d = deadline_us - now;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(d / 1000000u);
    ts.tv_nsec += (long)(d % 1000000u) * 1000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(&g_cv, &g_mu, &ts);
}

static bool take_fault(FakeNdkFault f) {
    if (g_faults[f] > 0) {
        g_faults[f]--;
        return true;
    }
    return false;
}

static void ahb_unref_locked(AHardwareBuffer* b) {
    if (b->refs <= 0) {
        g_st.bad_calls++;
        return;
    }
    if (--b->refs == 0) {
        AHardwareBuffer** link = &g_all;
        while (*link != b) {
            link = &(*link)->next_all;
        }
        *link = b->next_all;
        g_st.ahb_live--;
        free(b);
    }
}

static void image_free_locked(AImage* img) {
    ahb_unref_locked(img->ahb);
    free(img);
}

/* ---- test controls ---------------------------------------------------------- */

void fake_ndk_reset(void) {
    pthread_mutex_lock(&g_mu);
    while (g_all != NULL) {
        AHardwareBuffer* n = g_all->next_all;
        free(g_all);
        g_all = n;
    }
    memset(&g_st, 0, sizeof g_st);
    memset(g_faults, 0, sizeof g_faults);
    strcpy(g_name, "c2.example.video.decoder");
    g_retry_name[0] = '\0';
    g_name_used = false;
    g_reject_low_latency = false;
    g_decode_us = 0;
    memset(g_hold, 0, sizeof g_hold);
    memset(g_held, 0, sizeof g_held);
    g_delete_delay_us = 0;
    g_stride_zero = false;
    g_stream_w = g_stream_h = 0;
    pthread_mutex_unlock(&g_mu);
    lume_mediacodec_reset_test_state();
}

void fake_ndk_get_stats(FakeNdkStats* out) {
    pthread_mutex_lock(&g_mu);
    *out = g_st;
    pthread_mutex_unlock(&g_mu);
}

void fake_ndk_set_codec_name(const char* name) {
    pthread_mutex_lock(&g_mu);
    strncpy(g_name, name, sizeof g_name - 1);
    g_name[sizeof g_name - 1] = '\0';
    g_retry_name[0] = '\0';
    g_name_used = false;
    pthread_mutex_unlock(&g_mu);
}

void fake_ndk_set_retry_codec_name(const char* name) {
    pthread_mutex_lock(&g_mu);
    if (name == NULL) {
        g_retry_name[0] = '\0';
    } else {
        strncpy(g_retry_name, name, sizeof g_retry_name - 1);
        g_retry_name[sizeof g_retry_name - 1] = '\0';
    }
    pthread_mutex_unlock(&g_mu);
}

void fake_ndk_set_reject_low_latency(bool on) {
    pthread_mutex_lock(&g_mu);
    g_reject_low_latency = on;
    pthread_mutex_unlock(&g_mu);
}

void fake_ndk_set_decode_us(uint32_t us) {
    pthread_mutex_lock(&g_mu);
    g_decode_us = us;
    pthread_mutex_unlock(&g_mu);
}

void fake_ndk_inject(FakeNdkFault f, int count) {
    pthread_mutex_lock(&g_mu);
    g_faults[f] += count;
    pthread_mutex_unlock(&g_mu);
}

void fake_ndk_clear_faults(void) {
    pthread_mutex_lock(&g_mu);
    memset(g_faults, 0, sizeof g_faults);
    pthread_mutex_unlock(&g_mu);
}

void fake_ndk_hold(FakeNdkCall call, bool hold) {
    pthread_mutex_lock(&g_mu);
    g_hold[call] = hold;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

bool fake_ndk_held(FakeNdkCall call) {
    pthread_mutex_lock(&g_mu);
    bool held = g_held[call] != 0;
    pthread_mutex_unlock(&g_mu);
    return held;
}

/* g_mu held. */
static void hold_call(FakeNdkCall call) {
    g_held[call]++;
    while (g_hold[call]) {
        pthread_cond_wait(&g_cv, &g_mu);
    }
    g_held[call]--;
}

void fake_ndk_set_image_delete_delay_us(uint32_t us) {
    pthread_mutex_lock(&g_mu);
    g_delete_delay_us = us;
    pthread_mutex_unlock(&g_mu);
}

void fake_ndk_set_stride_zero(bool on) {
    pthread_mutex_lock(&g_mu);
    g_stride_zero = on;
    pthread_mutex_unlock(&g_mu);
}

void fake_ndk_set_stream_size(int32_t width, int32_t height) {
    pthread_mutex_lock(&g_mu);
    g_stream_w = width;
    g_stream_h = height;
    pthread_mutex_unlock(&g_mu);
}

bool fake_ndk_ahb_info(const void* ahb, FakeAhbInfo* out) {
    bool found = false;
    pthread_mutex_lock(&g_mu);
    for (AHardwareBuffer* b = g_all; b != NULL; b = b->next_all) {
        if ((const void*)b == ahb) {
            out->refs = b->refs;
            out->seq = b->seq;
            out->corrupt = b->corrupt;
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return found;
}

/* ---- AHardwareBuffer ------------------------------------------------------- */

void AHardwareBuffer_acquire(AHardwareBuffer* b) {
    pthread_mutex_lock(&g_mu);
    g_st.ahb_acquire_calls++;
    if (b->refs <= 0) {
        g_st.bad_calls++; /* resurrecting a dead buffer */
    } else {
        b->refs++;
    }
    pthread_mutex_unlock(&g_mu);
}

void AHardwareBuffer_release(AHardwareBuffer* b) {
    pthread_mutex_lock(&g_mu);
    hold_call(FAKE_CALL_RELEASE);
    g_st.ahb_release_calls++;
    ahb_unref_locked(b);
    pthread_mutex_unlock(&g_mu);
}

void AHardwareBuffer_describe(const AHardwareBuffer* b, AHardwareBuffer_Desc* d) {
    memset(d, 0, sizeof *d);
    d->width = b->width;
    d->height = b->height;
    d->layers = 1;
    d->format = 0x22; /* implementation-defined YUV */
    d->usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    pthread_mutex_lock(&g_mu);
    d->stride = g_stride_zero ? 0 : b->stride;
    pthread_mutex_unlock(&g_mu);
}

/* ---- AMediaFormat ------------------------------------------------------------ */

AMediaFormat* AMediaFormat_new(void) {
    return calloc(1, sizeof(AMediaFormat));
}

media_status_t AMediaFormat_delete(AMediaFormat* f) {
    free(f);
    return AMEDIA_OK;
}

void AMediaFormat_setString(AMediaFormat* f, const char* name, const char* value) {
    if (strcmp(name, "mime") == 0) {
        strncpy(f->mime, value, sizeof f->mime - 1);
    }
}

void AMediaFormat_setInt32(AMediaFormat* f, const char* name, int32_t value) {
    if (strcmp(name, "width") == 0) {
        f->width = value;
    } else if (strcmp(name, "height") == 0) {
        f->height = value;
    } else if (strcmp(name, "max-width") == 0) {
        f->max_width = value;
    } else if (strcmp(name, "max-height") == 0) {
        f->max_height = value;
    } else if (strcmp(name, "low-latency") == 0) {
        f->low_latency = true;
    }
}

bool AMediaFormat_getInt32(AMediaFormat* f, const char* name, int32_t* out) {
    if (strcmp(name, "width") == 0) {
        *out = f->width;
        return true;
    }
    if (strcmp(name, "height") == 0) {
        *out = f->height;
        return true;
    }
    return false;
}

/* ---- AImageReader / AImage ---------------------------------------------------- */

media_status_t AImageReader_newWithUsage(int32_t width, int32_t height, int32_t format, uint64_t usage,
                                         int32_t maxImages, AImageReader** reader) {
    if (width <= 0 || height <= 0 || maxImages <= 0 || format != AIMAGE_FORMAT_PRIVATE ||
        (usage & AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE) == 0) {
        return AMEDIA_ERROR_INVALID_PARAMETER; /* the zero-copy configuration is part of the contract */
    }
    AImageReader* r = calloc(1, sizeof *r);
    if (r == NULL) {
        return AMEDIA_ERROR_UNKNOWN;
    }
    r->max_images = maxImages;
    r->win.reader = r;
    pthread_mutex_lock(&g_mu);
    g_st.readers_live++;
    pthread_mutex_unlock(&g_mu);
    *reader = r;
    return AMEDIA_OK;
}

void AImageReader_delete(AImageReader* r) {
    pthread_mutex_lock(&g_mu);
    if (r->acquired > 0) {
        g_st.bad_calls++; /* the real reader would invalidate images still in use */
    }
    for (int i = 0; i < r->qlen; ++i) {
        image_free_locked(r->queue[i]);
    }
    g_st.readers_live--;
    pthread_mutex_unlock(&g_mu);
    free(r);
}

media_status_t AImageReader_getWindow(AImageReader* r, ANativeWindow** window) {
    *window = &r->win;
    return AMEDIA_OK;
}

media_status_t AImageReader_setImageListener(AImageReader* r, AImageReader_ImageListener* listener) {
    pthread_mutex_lock(&g_mu);
    r->has_listener = listener != NULL;
    if (listener != NULL) {
        r->listener = *listener;
    }
    pthread_mutex_unlock(&g_mu);
    return AMEDIA_OK;
}

media_status_t AImageReader_acquireNextImage(AImageReader* r, AImage** image) {
    media_status_t st = AMEDIA_OK;
    pthread_mutex_lock(&g_mu);
    if (r->acquired >= r->max_images) {
        st = AMEDIA_IMGREADER_MAX_IMAGES_ACQUIRED;
    } else if (r->qlen == 0) {
        st = AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE;
    } else {
        *image = r->queue[0];
        memmove(r->queue, r->queue + 1, (size_t)(r->qlen - 1) * sizeof r->queue[0]);
        r->qlen--;
        r->acquired++;
        g_st.images_live++;
        if (g_st.images_live > g_st.images_max) {
            g_st.images_max = g_st.images_live;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return st;
}

void AImage_delete(AImage* img) {
    if (img == NULL) {
        return;
    }
    pthread_mutex_lock(&g_mu);
    img->reader->acquired--;
    g_st.images_live--;
    image_free_locked(img);
    uint32_t delay = g_delete_delay_us;
    pthread_mutex_unlock(&g_mu);
    if (delay != 0) {
        struct timespec ts = {(time_t)(delay / 1000000u), (long)(delay % 1000000u) * 1000L};
        nanosleep(&ts, NULL);
    }
}

media_status_t AImage_getHardwareBuffer(const AImage* img, AHardwareBuffer** buffer) {
    pthread_mutex_lock(&g_mu);
    bool fail = take_fault(FAKE_FAULT_GET_HWBUF);
    pthread_mutex_unlock(&g_mu);
    if (fail) {
        return AMEDIA_ERROR_UNKNOWN;
    }
    *buffer = img->ahb; /* owned by the image; no reference taken */
    return AMEDIA_OK;
}

media_status_t AImage_getTimestamp(const AImage* img, int64_t* ts_ns) {
    *ts_ns = img->ts_ns;
    return AMEDIA_OK;
}

media_status_t AImage_getCropRect(const AImage* img, AImageCropRect* rect) {
    *rect = img->crop;
    return AMEDIA_OK;
}

/* ---- AMediaCodec ----------------------------------------------------------------- */

AMediaCodec* AMediaCodec_createDecoderByType(const char* mime) {
    uint32_t codec = strcmp(mime, "video/avc") == 0 ? LUME_CODEC_H264 : strcmp(mime, "video/hevc") == 0 ? LUME_CODEC_H265 : 0;
    if (codec == 0) {
        return NULL;
    }
    AMediaCodec* c = calloc(1, sizeof *c);
    if (c == NULL) {
        return NULL;
    }
    c->codec = codec;
    for (int i = 0; i < FAKE_IN_BUFS; ++i) {
        c->in[i].buf = malloc(FAKE_IN_CAP);
    }
    pthread_mutex_lock(&g_mu);
    const char* nm = (g_name_used && g_retry_name[0] != '\0') ? g_retry_name : g_name;
    strncpy(c->name, nm, sizeof c->name - 1);
    c->name[sizeof c->name - 1] = '\0';
    g_name_used = true;
    g_st.codecs_live++;
    g_st.codec_creates++;
    pthread_mutex_unlock(&g_mu);
    return c;
}

media_status_t AMediaCodec_delete(AMediaCodec* c) {
    for (int i = 0; i < FAKE_IN_BUFS; ++i) {
        free(c->in[i].buf);
    }
    pthread_mutex_lock(&g_mu);
    g_st.codecs_live--;
    pthread_mutex_unlock(&g_mu);
    free(c);
    return AMEDIA_OK;
}

media_status_t AMediaCodec_getName(AMediaCodec* c, char** out_name) {
    *out_name = strdup(c->name);
    return *out_name != NULL ? AMEDIA_OK : AMEDIA_ERROR_UNKNOWN;
}

void AMediaCodec_releaseName(AMediaCodec* c, char* name) {
    (void)c;
    free(name);
}

media_status_t AMediaCodec_configure(AMediaCodec* c, const AMediaFormat* f, ANativeWindow* surface,
                                     AMediaCrypto* crypto, uint32_t flags) {
    const char* want = c->codec == LUME_CODEC_H265 ? "video/hevc" : "video/avc";
    if (f == NULL || surface == NULL || crypto != NULL || flags != 0 || strcmp(f->mime, want) != 0 ||
        f->width <= 0 || f->height <= 0) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    pthread_mutex_lock(&g_mu);
    g_st.configure_calls++;
    if (f->low_latency) {
        g_st.configure_low_latency_calls++;
    }
    if ((g_reject_low_latency && f->low_latency) || take_fault(FAKE_FAULT_CONFIGURE)) {
        pthread_mutex_unlock(&g_mu);
        return AMEDIA_ERROR_UNKNOWN;
    }
    c->reader = surface->reader;
    c->width = f->width;
    c->height = f->height;
    c->max_width = f->max_width > f->width ? f->max_width : f->width;
    c->max_height = f->max_height > f->height ? f->max_height : f->height;
    c->configured = true;
    pthread_mutex_unlock(&g_mu);
    return AMEDIA_OK;
}

static void clear_buffers_locked(AMediaCodec* c) {
    memset(c->out, 0, sizeof c->out);
    for (int i = 0; i < FAKE_IN_BUFS; ++i) {
        c->in[i].dequeued = false;
    }
    c->ref_valid = false;
    pthread_cond_broadcast(&g_cv);
}

media_status_t AMediaCodec_start(AMediaCodec* c) {
    pthread_mutex_lock(&g_mu);
    bool ok = c->configured;
    c->started = ok;
    pthread_mutex_unlock(&g_mu);
    return ok ? AMEDIA_OK : AMEDIA_ERROR_INVALID_OPERATION;
}

media_status_t AMediaCodec_stop(AMediaCodec* c) {
    pthread_mutex_lock(&g_mu);
    c->started = false;
    clear_buffers_locked(c);
    pthread_mutex_unlock(&g_mu);
    return AMEDIA_OK;
}

media_status_t AMediaCodec_flush(AMediaCodec* c) {
    pthread_mutex_lock(&g_mu);
    g_st.codec_flushes++;
    if (take_fault(FAKE_FAULT_FLUSH)) {
        pthread_mutex_unlock(&g_mu);
        return AMEDIA_ERROR_INVALID_OPERATION;
    }
    clear_buffers_locked(c);
    c->error = false;
    pthread_mutex_unlock(&g_mu);
    return AMEDIA_OK;
}

static int outputs_used(const AMediaCodec* c) {
    int n = 0;
    for (int i = 0; i < FAKE_OUT_BUFS; ++i) {
        n += c->out[i].used;
    }
    return n;
}

ssize_t AMediaCodec_dequeueInputBuffer(AMediaCodec* c, int64_t timeout_us) {
    uint64_t deadline = now_us() + (uint64_t)(timeout_us > 0 ? timeout_us : 0);
    pthread_mutex_lock(&g_mu);
    g_st.dequeue_input_calls++;
    for (;;) {
        if (!c->started) {
            pthread_mutex_unlock(&g_mu);
            return AMEDIA_ERROR_INVALID_OPERATION;
        }
        if (outputs_used(c) < FAKE_OUT_BUFS) { /* room for the frame it would decode */
            for (int i = 0; i < FAKE_IN_BUFS; ++i) {
                if (!c->in[i].dequeued) {
                    c->in[i].dequeued = true;
                    pthread_mutex_unlock(&g_mu);
                    return i;
                }
            }
        }
        if (now_us() >= deadline) {
            pthread_mutex_unlock(&g_mu);
            return AMEDIACODEC_INFO_TRY_AGAIN_LATER;
        }
        wait_until(deadline);
    }
}

uint8_t* AMediaCodec_getInputBuffer(AMediaCodec* c, size_t idx, size_t* out_size) {
    if (idx >= FAKE_IN_BUFS) {
        return NULL;
    }
    *out_size = FAKE_IN_CAP;
    return c->in[idx].buf;
}

media_status_t AMediaCodec_queueInputBuffer(AMediaCodec* c, size_t idx, off_t offset, size_t size, uint64_t time,
                                            uint32_t flags) {
    (void)flags;
    pthread_mutex_lock(&g_mu);
    hold_call(FAKE_CALL_QUEUE);
    if (idx >= FAKE_IN_BUFS || !c->in[idx].dequeued || offset < 0 || (size_t)offset + size > FAKE_IN_CAP) {
        g_st.bad_calls++;
        pthread_mutex_unlock(&g_mu);
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    c->in[idx].dequeued = false;
    if (c->error) {
        pthread_mutex_unlock(&g_mu);
        return AMEDIA_ERROR_INVALID_OPERATION;
    }
    if (take_fault(FAKE_FAULT_QUEUE_INPUT)) {
        pthread_mutex_unlock(&g_mu);
        return AMEDIA_ERROR_UNKNOWN;
    }
    if (size == 0) {
        pthread_mutex_unlock(&g_mu);
        return AMEDIA_OK;
    }
    g_st.inputs_decoded++;
    int32_t w = g_stream_w > 0 ? g_stream_w : c->width;
    int32_t h = g_stream_h > 0 ? g_stream_h : c->height;
    if (w > c->max_width || h > c->max_height) {
        c->error = true; /* no adaptive playback this large: the codec fails */
        g_st.codec_errors++;
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
        return AMEDIA_OK;
    }
    /* A frame decodes cleanly only from an IRAP or from its intact predecessor. */
    bool key = lume_annexb_is_key(c->in[idx].buf + offset, size, c->codec);
    bool valid = key || (c->ref_valid && c->have_last && time == c->last_pts + 1);
    c->ref_valid = valid;
    c->have_last = true;
    c->last_pts = time;
    for (int i = 0; i < FAKE_OUT_BUFS; ++i) {
        if (!c->out[i].used) {
            c->out[i] = (FakeOut){true, false, !valid, time, now_us() + g_decode_us, w, h};
            break;
        }
    }
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    return AMEDIA_OK;
}

ssize_t AMediaCodec_dequeueOutputBuffer(AMediaCodec* c, AMediaCodecBufferInfo* info, int64_t timeout_us) {
    uint64_t deadline = now_us() + (uint64_t)(timeout_us > 0 ? timeout_us : 0);
    pthread_mutex_lock(&g_mu);
    g_st.dequeue_output_calls++;
    if (c->error || take_fault(FAKE_FAULT_DEQUEUE_OUTPUT)) {
        pthread_mutex_unlock(&g_mu);
        return AMEDIA_ERROR_UNKNOWN;
    }
    if (c->started && !c->format_sent) {
        c->format_sent = true;
        pthread_mutex_unlock(&g_mu);
        return AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED;
    }
    for (;;) {
        uint64_t now = now_us(), wake = deadline;
        int best = -1;
        for (int i = 0; c->started && i < FAKE_OUT_BUFS; ++i) {
            const FakeOut* o = &c->out[i];
            if (!o->used || o->dequeued) {
                continue;
            }
            if (o->ready_us <= now && (best < 0 || o->pts < c->out[best].pts)) {
                best = i;
            } else if (o->ready_us > now && o->ready_us < wake) {
                wake = o->ready_us;
            }
        }
        if (best >= 0) {
            c->out[best].dequeued = true;
            *info = (AMediaCodecBufferInfo){0, 1, (int64_t)c->out[best].pts, 0};
            pthread_mutex_unlock(&g_mu);
            return best;
        }
        if (now >= deadline) {
            pthread_mutex_unlock(&g_mu);
            return AMEDIACODEC_INFO_TRY_AGAIN_LATER;
        }
        wait_until(wake);
    }
}

media_status_t AMediaCodec_releaseOutputBuffer(AMediaCodec* c, size_t idx, bool render) {
    pthread_mutex_lock(&g_mu);
    if (idx >= FAKE_OUT_BUFS || !c->out[idx].used || !c->out[idx].dequeued) {
        g_st.bad_calls++;
        pthread_mutex_unlock(&g_mu);
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    FakeOut o = c->out[idx];
    c->out[idx].used = false;
    pthread_cond_broadcast(&g_cv); /* an input buffer may be free again */
    AImageReader* r = c->reader;
    AImageReader_ImageListener l = {NULL, NULL};
    bool notify = false;
    if (render && r != NULL) {
        AHardwareBuffer* b = calloc(1, sizeof *b);
        AImage* img = calloc(1, sizeof *img);
        if (b == NULL || img == NULL) {
            free(b);
            free(img);
            pthread_mutex_unlock(&g_mu);
            return AMEDIA_ERROR_UNKNOWN;
        }
        /* Coded buffers are padded to 16 rows (1080 -> 1088); the crop is the picture. */
        *b = (AHardwareBuffer){1, o.pts, o.corrupt, (uint32_t)o.width, ((uint32_t)o.height + 15u) & ~15u,
                               ((uint32_t)o.width + 63u) & ~63u, g_all};
        g_all = b;
        g_st.ahb_live++;
        g_st.frames_rendered++;
        g_st.corrupt_rendered += o.corrupt;
        *img = (AImage){r, b, (int64_t)o.pts * 1000, {0, 0, o.width, o.height}};
        if (r->qlen == FAKE_READER_QUEUE) { /* consumer far behind: the queue drops its oldest */
            image_free_locked(r->queue[0]);
            memmove(r->queue, r->queue + 1, (size_t)(r->qlen - 1) * sizeof r->queue[0]);
            r->qlen--;
        }
        r->queue[r->qlen++] = img;
        notify = r->has_listener;
        l = r->listener;
    }
    pthread_mutex_unlock(&g_mu);
    if (notify && l.onImageAvailable != NULL) {
        l.onImageAvailable(l.context, r); /* the real reader calls back on its own thread */
    }
    return AMEDIA_OK;
}
