/* SPDX-License-Identifier: GPL-3.0-only */
/* Test double; see NdkMediaError.h. */
#ifndef LUME_FAKE_NDK_IMAGE_READER_H
#define LUME_FAKE_NDK_IMAGE_READER_H

#include <stdint.h>

#include <media/NdkImage.h>
#include <media/NdkMediaError.h>

typedef struct ANativeWindow ANativeWindow;
typedef struct AImageReader AImageReader;

typedef void (*AImageReader_ImageCallback)(void* context, AImageReader* reader);

typedef struct AImageReader_ImageListener {
    void* context;
    AImageReader_ImageCallback onImageAvailable;
} AImageReader_ImageListener;

media_status_t AImageReader_newWithUsage(int32_t width, int32_t height, int32_t format, uint64_t usage,
                                         int32_t maxImages, AImageReader** reader);
void AImageReader_delete(AImageReader* reader);
media_status_t AImageReader_getWindow(AImageReader* reader, ANativeWindow** window);
media_status_t AImageReader_setImageListener(AImageReader* reader, AImageReader_ImageListener* listener);
media_status_t AImageReader_acquireNextImage(AImageReader* reader, AImage** image);

#endif
