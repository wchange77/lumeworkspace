/* SPDX-License-Identifier: GPL-3.0-only */
/* Test double: the subset of the Android NDK media API used by
 * src/backend_mediacodec.c, re-declared with the NDK's signatures and values
 * so the real backend runs on Linux/macOS CI against tests/fake_ndk/fake_ndk.c. */
#ifndef LUME_FAKE_NDK_MEDIA_ERROR_H
#define LUME_FAKE_NDK_MEDIA_ERROR_H

typedef enum {
    AMEDIA_OK = 0,
    AMEDIA_ERROR_BASE = -10000,
    AMEDIA_ERROR_UNKNOWN = AMEDIA_ERROR_BASE,
    AMEDIA_ERROR_INVALID_PARAMETER = AMEDIA_ERROR_BASE - 4,
    AMEDIA_ERROR_INVALID_OPERATION = AMEDIA_ERROR_BASE - 5,
    AMEDIA_IMGREADER_ERROR_BASE = -30000,
    AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE = AMEDIA_IMGREADER_ERROR_BASE - 1,
    AMEDIA_IMGREADER_MAX_IMAGES_ACQUIRED = AMEDIA_IMGREADER_ERROR_BASE - 2
} media_status_t;

#endif
