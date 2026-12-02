/* SPDX-License-Identifier: GPL-3.0-only */
/* Test double; see media/NdkMediaError.h. */
#ifndef LUME_FAKE_NDK_HARDWARE_BUFFER_H
#define LUME_FAKE_NDK_HARDWARE_BUFFER_H

#include <stdint.h>

typedef struct AHardwareBuffer AHardwareBuffer;

typedef struct AHardwareBuffer_Desc {
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint32_t format;
    uint64_t usage;
    uint32_t stride;
    uint32_t rfu0;
    uint64_t rfu1;
} AHardwareBuffer_Desc;

enum { AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE = 1UL << 8 };

void AHardwareBuffer_acquire(AHardwareBuffer* buffer);
void AHardwareBuffer_release(AHardwareBuffer* buffer);
void AHardwareBuffer_describe(const AHardwareBuffer* buffer, AHardwareBuffer_Desc* outDesc);

#endif
