/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Controls and counters of the fake Android NDK (tests only).
 *
 * The fake decoder models what matters for the Android path: refcounted
 * AHardwareBuffers, an AImageReader that holds at most maxImages acquired
 * images, codec input/output back-pressure, and a decoder that produces a
 * corrupt frame when it is fed a frame whose reference is missing (a P frame
 * after a loss or a flush), the "green frame" the ingress must never show.
 */

#ifndef LUME_FAKE_NDK_H
#define LUME_FAKE_NDK_H

#include <stdbool.h>
#include <stdint.h>

typedef enum FakeNdkFault {
    FAKE_FAULT_QUEUE_INPUT = 0,    /* AMediaCodec_queueInputBuffer fails */
    FAKE_FAULT_DEQUEUE_OUTPUT = 1, /* AMediaCodec_dequeueOutputBuffer returns an error */
    FAKE_FAULT_GET_HWBUF = 2,      /* AImage_getHardwareBuffer fails */
    FAKE_FAULT_FLUSH,
    FAKE_FAULT_CONFIGURE,
    FAKE_FAULT_COUNT
} FakeNdkFault;

typedef enum FakeNdkCall {
    FAKE_CALL_RELEASE,
    FAKE_CALL_QUEUE,
    FAKE_CALL_COUNT
} FakeNdkCall;

typedef struct FakeNdkStats {
    int64_t ahb_live;    /* buffers that still have references */
    int64_t images_live; /* acquired AImages not yet deleted */
    int64_t images_max;  /* high-water mark of images_live */
    int64_t codecs_live;
    int64_t readers_live;
    uint64_t ahb_acquire_calls; /* AHardwareBuffer_acquire */
    uint64_t ahb_release_calls; /* AHardwareBuffer_release */
    uint64_t bad_calls;         /* use of a dead buffer, bad index, reader deleted with images out */
    uint64_t inputs_decoded;    /* non-empty AUs queued to a codec: decode work */
    uint64_t frames_rendered;
    uint64_t corrupt_rendered;     /* decoded without a valid reference */
    uint64_t dequeue_output_calls; /* AMediaCodec_dequeueOutputBuffer */
    uint64_t dequeue_input_calls;
    uint64_t codec_creates;
    uint64_t codec_flushes;
    uint64_t codec_errors;         /* codec entered its error state (e.g. size beyond max-width/height) */
    uint64_t configure_calls;
    uint64_t configure_low_latency_calls;
} FakeNdkStats;

typedef struct FakeAhbInfo {
    int refs;
    uint64_t seq; /* pts of the frame it holds */
    bool corrupt; /* decoded without a valid reference */
} FakeAhbInfo;

void fake_ndk_reset(void); /* frees every fake object; call between tests */
void fake_ndk_get_stats(FakeNdkStats* out);
void fake_ndk_set_codec_name(const char* name);
/* Codec name returned for the second and later AMediaCodec instances. */
void fake_ndk_set_retry_codec_name(const char* name);
/* Reject AMediaCodec_configure whenever the format carries "low-latency". */
void fake_ndk_set_reject_low_latency(bool on);
void fake_ndk_set_decode_us(uint32_t us);
void fake_ndk_inject(FakeNdkFault f, int count);
void fake_ndk_clear_faults(void);
/* Hold calls at the point where teardown must see them in flight. */
void fake_ndk_hold(FakeNdkCall call, bool hold);
bool fake_ndk_held(FakeNdkCall call);
/* AImage_delete returns the image to its reader at once, then sleeps this long
 * before returning: widens the window between "the reader can hand out another
 * image" and whatever the caller does after the delete. */
void fake_ndk_set_image_delete_delay_us(uint32_t us);
/* AHardwareBuffer_describe reports stride 0, like opaque (AFBC) gralloc buffers. */
void fake_ndk_set_stride_zero(bool on);
/* Picture size of frames decoded from now on (an in-band resolution change).
 * Beyond the codec's max-width/max-height (or its configured size when those
 * are unset) the codec goes into its error state, as without adaptive playback. */
void fake_ndk_set_stream_size(int32_t width, int32_t height);
/* false if ahb is not a buffer the fake made */
bool fake_ndk_ahb_info(const void* ahb, FakeAhbInfo* out);

#endif /* LUME_FAKE_NDK_H */
