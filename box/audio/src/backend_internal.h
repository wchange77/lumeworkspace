/* SPDX-License-Identifier: GPL-3.0-only */
/* Internal backend vtable and shared helpers for box/audio. */

#ifndef LUME_AUDIO_BACKEND_INTERNAL_H
#define LUME_AUDIO_BACKEND_INTERNAL_H

#include "lume_audio_backend.h"

#include <stdlib.h>
#include <string.h>

typedef struct LumeAudioBackendVtable {
    int (*start)(LumeAudioBackend *backend);
    int (*stop)(LumeAudioBackend *backend);
    int (*restart)(LumeAudioBackend *backend);
    void (*destroy)(LumeAudioBackend *backend);
    void (*get_info)(const LumeAudioBackend *backend, LumeAudioBackendInfo *out);
    void (*get_stats)(const LumeAudioBackend *backend, LumeAudioBackendStats *out);
    bool (*needs_restart)(const LumeAudioBackend *backend);
    int (*null_render_f32)(LumeAudioBackend *backend, float *out_interleaved, size_t frames);
    int (*null_render_s16)(LumeAudioBackend *backend, int16_t *out_interleaved, size_t frames);
} LumeAudioBackendVtable;

struct LumeAudioBackend {
    LumeAudioBackendKind kind;
    const LumeAudioBackendVtable *vtable;
    LumeAudioBus *bus;
    void *impl;
};

static inline char *lume_audio_strdup(const char *s) {
    if (s == NULL) {
        return NULL;
    }
    size_t len = strlen(s);
    char *copy = (char *)malloc(len + 1u);
    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, s, len + 1u);
    return copy;
}

int lume_audio_backend_create_aaudio(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                                     LumeAudioBackend **out);
int lume_audio_backend_create_pipewire(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                                       LumeAudioBackend **out);
int lume_audio_backend_create_alsa(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                                   LumeAudioBackend **out);
int lume_audio_backend_create_null(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                                   LumeAudioBackend **out);

#endif /* LUME_AUDIO_BACKEND_INTERNAL_H */
