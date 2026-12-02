/* SPDX-License-Identifier: GPL-3.0-only */
/* Test double; see NdkMediaError.h. */
#ifndef LUME_FAKE_NDK_IMAGE_H
#define LUME_FAKE_NDK_IMAGE_H

#include <stdint.h>

#include <android/hardware_buffer.h>
#include <media/NdkMediaError.h>

typedef struct AImage AImage;

enum { AIMAGE_FORMAT_PRIVATE = 0x22, AIMAGE_FORMAT_YUV_420_888 = 0x23 };

typedef struct AImageCropRect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
} AImageCropRect;

void AImage_delete(AImage* image);
media_status_t AImage_getHardwareBuffer(const AImage* image, AHardwareBuffer** buffer);
media_status_t AImage_getTimestamp(const AImage* image, int64_t* timestampNs);
media_status_t AImage_getCropRect(const AImage* image, AImageCropRect* rect);

#endif
