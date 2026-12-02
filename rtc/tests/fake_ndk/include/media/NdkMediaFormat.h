/* SPDX-License-Identifier: GPL-3.0-only */
/* Test double; see NdkMediaError.h. */
#ifndef LUME_FAKE_NDK_MEDIA_FORMAT_H
#define LUME_FAKE_NDK_MEDIA_FORMAT_H

#include <stdbool.h>
#include <stdint.h>

#include <media/NdkMediaError.h>

typedef struct AMediaFormat AMediaFormat;

AMediaFormat* AMediaFormat_new(void);
media_status_t AMediaFormat_delete(AMediaFormat*);
void AMediaFormat_setString(AMediaFormat*, const char* name, const char* value);
void AMediaFormat_setInt32(AMediaFormat*, const char* name, int32_t value);
bool AMediaFormat_getInt32(AMediaFormat*, const char* name, int32_t* out);

#endif
