/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Android hardware decode backend: AMediaCodec -> AImageReader -> AHardwareBuffer
 * (ADR-001 rev 4, Android path).
 *
 * Public NDK APIs only (libmediandk, libnativewindow; API 28+). The vendor
 * codec component runs inside the platform's media codec service process, so
 * no vendor code is linked into, or loaded by, this process.
 *
 * Zero copy: the decoder renders into an AImageReader surface created with
 * AIMAGE_FORMAT_PRIVATE and AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, so the
 * decoder picks the layout and the GPU samples the same buffer (Vulkan:
 * VK_ANDROID_external_memory_android_hardware_buffer + an external-format
 * VkSamplerYcbcrConversion). Each frame handed out holds one AImage and one
 * explicit AHardwareBuffer reference; release() drops both, exactly once.
 *
 * Only hardware codecs: AOSP software decoders are refused at open, so there is
 * no silent CPU fallback. Sync mode: put_au feeds input buffers, get_frame
 * moves decoded buffers to the image reader and returns the next image.
 */

#define _POSIX_C_SOURCE 200809L
#include "decode_backend.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <android/hardware_buffer.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include "lume_frame_ingress.h"
#include "lume_rtc_wire.h"

#if defined(__ANDROID__) && __ANDROID_API__ < 28
#error "backend_mediacodec needs Android API 28 (AMediaCodec_getName)"
#endif

/* Pool capacity + the frame between acquire and pool submit: the image
 * reader can never hold more decoder buffers than the pipeline can use. */
#define MC_MAX_IMAGES ((int32_t)LUME_FRAME_POOL_MAX_IN_FLIGHT + 1)
#define MC_INPUT_TIMEOUT_US 4000 /* put_au waits at most this long for an input buffer */

/* Whether the decoder accepts the "low-latency" key, per codec type (h264, h265). */
static atomic_int g_low_latency[2];

#ifdef LUME_RTC_FAKE_NDK
void lume_mediacodec_reset_test_state(void) {
    atomic_store(&g_low_latency[0], 0);
    atomic_store(&g_low_latency[1], 0);
}
#endif
#define MC_OUTPUT_SLICE_US 5000  /* one dequeueOutputBuffer wait inside get_frame */
#define MC_MAX_INPUT_BYTES (2 * 1024 * 1024)
/* Default adaptive-playback ceiling: the focus tier (ADR-001 A3). Lets a tile
 * promoted from peripheral (720p) to focus switch size without a codec reset. */
#define MC_DEFAULT_MAX_WIDTH 1920u
#define MC_DEFAULT_MAX_HEIGHT 1080u

typedef struct McImage {
    AImage* img;
    AHardwareBuffer* ahb;
    bool used;
} McImage;

typedef struct McDec {
    LumeDecOpts opts;
    AMediaCodec* codec;
    bool started;
    AImageReader* reader;
    ANativeWindow* window;
    AImageReader_ImageListener listener; /* must outlive the reader */
    pthread_mutex_t mu;                  /* guards everything below */
    pthread_cond_t cv;                   /* CLOCK_MONOTONIC where supported */
    /* Set by the listener, cleared before each render. A flag rather than a
     * counter, so asynchronous callbacks cannot accumulate and make the wait
     * for a later frame return early. */
    bool image_notified;
    _Atomic uint64_t min_render_seq;
    McImage images[MC_MAX_IMAGES];
} McDec;

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* AOSP software decoders. Anything else is a vendor component.
 * shortcut: name-based, because the NDK has no "is hardware" query before
 * API 36; switch to AMediaCodecInfo_getKind()/isVendor() once the box image
 * is API 36+. */
static bool is_software_codec(const char* name) {
    static const char* const k_sw[] = {"c2.android.", "OMX.google.", "c2.google."};
    for (size_t i = 0; i < sizeof k_sw / sizeof k_sw[0]; ++i) {
        if (strncmp(name, k_sw[i], strlen(k_sw[i])) == 0) {
            return true;
        }
    }
    return false;
}

/* Runs on the image reader's thread. */
static void on_image(void* ctx, AImageReader* reader) {
    (void)reader;
    McDec* d = ctx;
    pthread_mutex_lock(&d->mu);
    d->image_notified = true;
    pthread_cond_signal(&d->cv);
    pthread_mutex_unlock(&d->mu);
}

static void drain_reader(McDec* d) {
    for (int i = 0; d->reader != NULL && i < MC_MAX_IMAGES; ++i) {
        AImage* image = NULL;
        if (AImageReader_acquireNextImage(d->reader, &image) != AMEDIA_OK || image == NULL) {
            break;
        }
        AImage_delete(image);
    }
    pthread_mutex_lock(&d->mu);
    d->image_notified = false;
    pthread_mutex_unlock(&d->mu);
}

/* Only called with both codec input and output quiesced. The image reader
 * stays alive for AImages that the renderer still owns. */
void lume_mediacodec_suspend(void* p) {
    McDec* d = p;
    if (d->codec != NULL) {
        if (d->started) {
            AMediaCodec_stop(d->codec);
        }
        AMediaCodec_delete(d->codec);
        d->codec = NULL;
        d->started = false;
    }
    atomic_store_explicit(&d->min_render_seq, 0u, memory_order_release);
    drain_reader(d);
}

int lume_mediacodec_park(void* p) {
    McDec* d = p;
    atomic_store_explicit(&d->min_render_seq, 0u, memory_order_release);
    if (d->codec == NULL || !d->started) {
        drain_reader(d);
        return -EINVAL;
    }
    if (AMediaCodec_flush(d->codec) != AMEDIA_OK) {
        lume_mediacodec_suspend(d);
        return -EIO;
    }
    drain_reader(d);
    return 0;
}

static void mc_close(void* p) {
    McDec* d = p;
    lume_mediacodec_suspend(d);
    if (d->reader != NULL) {
        AImageReader_delete(d->reader);
    }
    pthread_cond_destroy(&d->cv);
    pthread_mutex_destroy(&d->mu);
    free(d);
}

static int open_reader(McDec* d) {
    const LumeDecOpts* o = &d->opts;
    AImageReader* reader = NULL;
    if (AImageReader_newWithUsage((int32_t)o->width, (int32_t)o->height, AIMAGE_FORMAT_PRIVATE,
                                 AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, MC_MAX_IMAGES, &reader) != AMEDIA_OK) {
        return -ENODEV;
    }
    if (AImageReader_setImageListener(reader, &d->listener) != AMEDIA_OK ||
        AImageReader_getWindow(reader, &d->window) != AMEDIA_OK) {
        AImageReader_delete(reader);
        return -ENODEV;
    }
    d->reader = reader;
    return 0;
}

static int create_hw_decoder(const char* mime, AMediaCodec** out) {
    AMediaCodec* codec = AMediaCodec_createDecoderByType(mime);
    if (codec == NULL) {
        return -ENODEV;
    }
    char* name = NULL;
    if (AMediaCodec_getName(codec, &name) != AMEDIA_OK || name == NULL) {
        AMediaCodec_delete(codec);
        return -ENODEV;
    }
    bool software = is_software_codec(name);
    if (software) {
        fprintf(stderr, "lume-decode: mediacodec: %s is a software decoder; refusing (hardware only)\n", name);
    }
    AMediaCodec_releaseName(codec, name);
    if (software) {
        AMediaCodec_delete(codec);
        return -ENODEV;
    }
    *out = codec;
    return 0;
}

int lume_mediacodec_activate(void* p) {
    McDec* d = p;
    const LumeDecOpts* o = &d->opts;
    if (d->codec != NULL) {
        return 0;
    }
    if (o->codec != LUME_CODEC_H264 && o->codec != LUME_CODEC_H265) {
        return -EINVAL;
    }
    if (d->reader == NULL && open_reader(d) != 0) {
        return -ENODEV;
    }
    int rc = -ENODEV;
    const char* mime = o->codec == LUME_CODEC_H265 ? "video/hevc" : "video/avc";

    /* Some vendor OMX decoders (RK3566, Android 11: OMX.rk.video_decoder.avc)
     * reject the low-latency config index, and ACodec then fails configure for
     * any value of the key. Until one configure has succeeded, a failure with
     * the key is retried once on a fresh codec without it; the answer is then
     * remembered per codec type for the rest of the process, so later
     * configure failures surface as before. */
    int ll_slot = o->codec == LUME_CODEC_H265 ? 1 : 0;
    int ll_known = atomic_load(&g_low_latency[ll_slot]); /* 0 unknown, 1 supported, -1 unsupported */
    media_status_t st = AMEDIA_ERROR_UNKNOWN;
    for (int low_latency = ll_known >= 0; low_latency >= 0 && st != AMEDIA_OK; low_latency--) {
        if (d->codec == NULL && (rc = create_hw_decoder(mime, &d->codec)) != 0) {
            goto fail;
        }
        AMediaFormat* fmt = AMediaFormat_new();
        if (fmt == NULL) {
            rc = -ENOMEM;
            goto fail;
        }
        AMediaFormat_setString(fmt, "mime", mime);
        AMediaFormat_setInt32(fmt, "width", (int32_t)o->width);
        AMediaFormat_setInt32(fmt, "height", (int32_t)o->height);
        AMediaFormat_setInt32(fmt, "max-input-size", MC_MAX_INPUT_BYTES);
        /* Adaptive playback: in-band size changes up to this ceiling need no reset. */
        uint32_t max_w = o->max_width != 0 ? o->max_width : MC_DEFAULT_MAX_WIDTH;
        uint32_t max_h = o->max_height != 0 ? o->max_height : MC_DEFAULT_MAX_HEIGHT;
        AMediaFormat_setInt32(fmt, "max-width", (int32_t)(max_w > o->width ? max_w : o->width));
        AMediaFormat_setInt32(fmt, "max-height", (int32_t)(max_h > o->height ? max_h : o->height));
        if (low_latency) {
            AMediaFormat_setInt32(fmt, "low-latency", 1); /* API 30+; ignored before */
        }
        AMediaFormat_setInt32(fmt, "priority", 0); /* realtime */
        st = AMediaCodec_configure(d->codec, fmt, d->window, NULL, 0);
        AMediaFormat_delete(fmt);
        if (st != AMEDIA_OK && low_latency && ll_known == 0) {
            fprintf(stderr, "lume-decode: mediacodec: configure with low-latency failed (%d); retrying without\n",
                    (int)st);
            AMediaCodec_delete(d->codec);
            d->codec = NULL;
        } else if (st != AMEDIA_OK) {
            break;
        } else if (ll_known == 0) {
            atomic_store(&g_low_latency[ll_slot], low_latency ? 1 : -1);
        }
    }
    if (st != AMEDIA_OK || AMediaCodec_start(d->codec) != AMEDIA_OK) {
        rc = -EIO;
        goto fail;
    }
    d->started = true;
    return 0;

fail:
    lume_mediacodec_suspend(d);
    return rc;
}

void lume_mediacodec_set_codec(void* p, uint32_t codec) {
    McDec* d = p;
    d->opts.codec = codec;
}

void lume_mediacodec_set_min_render_seq(void* p, uint64_t min_seq) {
    McDec* d = p;
    if (d != NULL) {
        atomic_store_explicit(&d->min_render_seq, min_seq, memory_order_release);
    }
}

int lume_mediacodec_recover(void* p, bool flush) {
    McDec* d = p;
    atomic_store_explicit(&d->min_render_seq, 0u, memory_order_release);
    if (flush && d->codec != NULL) {
        return AMediaCodec_flush(d->codec) == AMEDIA_OK ? 0 : -EIO;
    }
    lume_mediacodec_suspend(d); /* no codec to flush: reopen it */
    return lume_mediacodec_activate(d);
}

static int mc_open(const LumeDecOpts* o, void** out) {
    if (o->width == 0 || o->height == 0 || o->width > INT32_MAX || o->height > INT32_MAX ||
        o->max_width > INT32_MAX || o->max_height > INT32_MAX ||
        (o->codec != LUME_CODEC_H264 && o->codec != LUME_CODEC_H265 && o->codec != LUME_CODEC_ANY)) {
        return -EINVAL;
    }
    McDec* d = calloc(1, sizeof *d);
    if (d == NULL) {
        return -ENOMEM;
    }
    int rc = pthread_mutex_init(&d->mu, NULL);
    if (rc != 0) {
        free(d);
        return -rc;
    }
    pthread_condattr_t ca;
    rc = pthread_condattr_init(&ca);
    if (rc == 0) {
#if !defined(__APPLE__) /* macOS host tests have no pthread_condattr_setclock */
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
    atomic_init(&d->min_render_seq, 0u);
    d->listener = (AImageReader_ImageListener){d, on_image};
    *out = d;
    return 0;
}

static int mc_put_au(void* p, const uint8_t* au, size_t len, uint64_t seq) {
    McDec* d = p;
    ssize_t idx = AMediaCodec_dequeueInputBuffer(d->codec, MC_INPUT_TIMEOUT_US);
    if (idx < 0) {
        return idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER ? -EAGAIN : -EIO;
    }
    size_t cap = 0;
    uint8_t* buf = AMediaCodec_getInputBuffer(d->codec, (size_t)idx, &cap);
    if (buf == NULL || len > cap) {
        media_status_t st = AMediaCodec_queueInputBuffer(d->codec, (size_t)idx, 0, 0, seq, 0);
        return st == AMEDIA_OK && buf != NULL ? -EMSGSIZE : -EIO;
    }
    memcpy(buf, au, len);
    /* pts = seq: the surface timestamp (ns) carries it back to the frame. */
    return AMediaCodec_queueInputBuffer(d->codec, (size_t)idx, 0, len, seq, 0) == AMEDIA_OK ? 0 : -EIO;
}

/* Absolute timeout for d->cv from a CLOCK_MONOTONIC deadline. */
static struct timespec cv_deadline(uint64_t deadline_us) {
    struct timespec ts;
#if defined(__APPLE__)
    /* Host tests only: the condvar runs on CLOCK_REALTIME here. */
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

/* Waits until the listener reports an image or the deadline passes. */
static void wait_image(McDec* d, uint64_t deadline_us) {
    struct timespec ts = cv_deadline(deadline_us);
    pthread_mutex_lock(&d->mu);
    while (!d->image_notified && mono_us() < deadline_us) {
        pthread_cond_timedwait(&d->cv, &d->mu, &ts);
    }
    pthread_mutex_unlock(&d->mu);
}

/* Takes ownership of img: hands it out as a frame, or deletes it. */
static int image_to_frame(McDec* d, AImage* img, LumeDecFrame* out) {
    AHardwareBuffer* ahb = NULL;
    int64_t ts_ns = 0;
    if (AImage_getHardwareBuffer(img, &ahb) != AMEDIA_OK || ahb == NULL ||
        AImage_getTimestamp(img, &ts_ns) != AMEDIA_OK || ts_ns < 0) {
        AImage_delete(img);
        return -EIO;
    }
    AHardwareBuffer_Desc desc;
    memset(&desc, 0, sizeof desc);
    AHardwareBuffer_describe(ahb, &desc);
    /* The visible area: coded buffers are padded (1080 -> 1088 rows). */
    AImageCropRect crop = {0, 0, (int32_t)desc.width, (int32_t)desc.height};
    if (AImage_getCropRect(img, &crop) != AMEDIA_OK || crop.right <= crop.left || crop.bottom <= crop.top) {
        crop = (AImageCropRect){0, 0, (int32_t)desc.width, (int32_t)desc.height};
    }

    McImage* slot = NULL;
    pthread_mutex_lock(&d->mu);
    for (int i = 0; i < MC_MAX_IMAGES && slot == NULL; ++i) {
        if (!d->images[i].used) {
            slot = &d->images[i];
            slot->used = true;
        }
    }
    pthread_mutex_unlock(&d->mu);
    if (slot == NULL || crop.right <= crop.left || crop.bottom <= crop.top) {
        if (slot != NULL) {
            pthread_mutex_lock(&d->mu);
            slot->used = false;
            pthread_mutex_unlock(&d->mu);
        }
        AImage_delete(img); /* cannot happen with maxImages == MC_MAX_IMAGES; stay leak-free anyway */
        return -EIO;
    }
    AHardwareBuffer_acquire(ahb); /* the frame's own reference, dropped in mc_release */
    slot->img = img;
    slot->ahb = ahb;

    memset(out, 0, sizeof *out);
    out->seq = (uint64_t)ts_ns / 1000u;
    out->fd = -1;
    out->native_handle = (int64_t)(uintptr_t)ahb;
    out->width = (uint32_t)(crop.right - crop.left);
    out->height = (uint32_t)(crop.bottom - crop.top);
    /* Informational: a PRIVATE buffer's real layout comes from
     * vkGetAndroidHardwareBufferPropertiesANDROID, not from these fields.
     * Opaque (e.g. AFBC) buffers may report stride 0; Contract 1 consumers
     * require a non-zero stride, so fall back to the width. */
    out->stride[0] = out->stride[1] = desc.stride != 0 ? desc.stride : out->width;
    out->modifier = 0;
    out->format = LUME_FMT_NV12; /* 8-bit 4:2:0 box profile (ADR-001 A2) */
    out->handle_kind = LUME_HANDLE_AHARDWAREBUFFER;
    out->priv = slot;
    return 1;
}

static int mc_get_frame(void* p, LumeDecFrame* out, int timeout_ms) {
    McDec* d = p;
    uint64_t deadline = mono_us() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000u;
    for (;;) {
        AImage* img = NULL;
        media_status_t st = AImageReader_acquireNextImage(d->reader, &img);
        if (st == AMEDIA_OK && img != NULL) {
            return image_to_frame(d, img, out);
        }
        uint64_t now = mono_us();
        if (st == AMEDIA_IMGREADER_MAX_IMAGES_ACQUIRED) {
            /* Every image is held downstream (pool full); try again shortly. */
            struct timespec nap = {0, 1000000L};
            nanosleep(&nap, NULL);
            return 0;
        }
        if (st != AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE) {
            return -EIO;
        }
        if (now >= deadline) {
            return 0;
        }
        /* Nothing queued yet: move the next decoded buffer to the reader. */
        AMediaCodecBufferInfo info;
        uint64_t slice = deadline - now < MC_OUTPUT_SLICE_US ? deadline - now : MC_OUTPUT_SLICE_US;
        ssize_t idx = AMediaCodec_dequeueOutputBuffer(d->codec, &info, (int64_t)slice);
        if (idx >= 0) {
            bool render = (info.flags & (AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM |
                                         AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG)) == 0;
            if (render) {
                uint64_t min_seq = atomic_load_explicit(&d->min_render_seq, memory_order_acquire);
                if (min_seq != 0u && info.presentationTimeUs >= 0) {
                    if ((uint64_t)info.presentationTimeUs < min_seq) {
                        render = false; /* Non-output fast-forward catch-up */
                    } else {
                        atomic_store_explicit(&d->min_render_seq, 0u, memory_order_release);
                    }
                }
            }
            pthread_mutex_lock(&d->mu);
            d->image_notified = false; /* reset before the render whose image we wait for */
            pthread_mutex_unlock(&d->mu);
            if (AMediaCodec_releaseOutputBuffer(d->codec, (size_t)idx, render) != AMEDIA_OK) {
                return -EIO;
            }
            if (render) {
                wait_image(d, deadline); /* the reader gets it asynchronously */
            }
            continue;
        }
        if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER || idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED ||
            idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
            continue; /* size changes arrive with the image itself */
        }
        return -EIO;
    }
}

static void mc_release(void* p, void* priv) {
    McDec* d = p;
    McImage* m = priv;
    /* Free the slot before the image goes back to the reader: once
     * AImage_delete returns it, the output thread can acquire the next image
     * at once, and it must find a free slot (else a spurious -EIO and IDR). */
    pthread_mutex_lock(&d->mu);
    AImage* img = m->img;
    AHardwareBuffer* ahb = m->ahb;
    m->img = NULL;
    m->ahb = NULL;
    m->used = false;
    pthread_mutex_unlock(&d->mu);
    AHardwareBuffer_release(ahb);
    AImage_delete(img); /* returns the buffer to the decoder */
}

const LumeDecBackend lume_backend_mediacodec = {
    "mediacodec", mc_open, mc_put_au, mc_get_frame, mc_release, mc_close,
};
