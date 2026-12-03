/* SPDX-License-Identifier: GPL-3.0-only */
/* Test double; see NdkMediaError.h. */
#ifndef LUME_FAKE_NDK_MEDIA_CODEC_H
#define LUME_FAKE_NDK_MEDIA_CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <media/NdkMediaError.h>
#include <media/NdkMediaFormat.h>

#define LUME_RTC_FAKE_NDK 1
/* Test-only hook in backend_mediacodec.c: resets process-global capability cache. */
void lume_mediacodec_reset_test_state(void);

typedef struct ANativeWindow ANativeWindow;
typedef struct AMediaCodec AMediaCodec;
typedef struct AMediaCrypto AMediaCrypto;

struct AMediaCodecBufferInfo {
    int32_t offset;
    int32_t size;
    int64_t presentationTimeUs;
    uint32_t flags;
};
typedef struct AMediaCodecBufferInfo AMediaCodecBufferInfo;

enum {
    AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG = 2,
    AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM = 4,
    AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED = -3,
    AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED = -2,
    AMEDIACODEC_INFO_TRY_AGAIN_LATER = -1
};

AMediaCodec* AMediaCodec_createDecoderByType(const char* mime_type);
media_status_t AMediaCodec_delete(AMediaCodec*);
media_status_t AMediaCodec_configure(AMediaCodec*, const AMediaFormat* format, ANativeWindow* surface,
                                     AMediaCrypto* crypto, uint32_t flags);
media_status_t AMediaCodec_start(AMediaCodec*);
media_status_t AMediaCodec_stop(AMediaCodec*);
media_status_t AMediaCodec_flush(AMediaCodec*);
ssize_t AMediaCodec_dequeueInputBuffer(AMediaCodec*, int64_t timeoutUs);
uint8_t* AMediaCodec_getInputBuffer(AMediaCodec*, size_t idx, size_t* out_size);
media_status_t AMediaCodec_queueInputBuffer(AMediaCodec*, size_t idx, off_t offset, size_t size, uint64_t time,
                                            uint32_t flags);
ssize_t AMediaCodec_dequeueOutputBuffer(AMediaCodec*, AMediaCodecBufferInfo* info, int64_t timeoutUs);
media_status_t AMediaCodec_releaseOutputBuffer(AMediaCodec*, size_t idx, bool render);
media_status_t AMediaCodec_getName(AMediaCodec*, char** out_name);
void AMediaCodec_releaseName(AMediaCodec*, char* name);

#endif
