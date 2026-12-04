/* SPDX-License-Identifier: GPL-3.0-only */
/* Decoder backends. Linked by the Linux lume-decode-worker (one process per
 * tile) and by the in-process decode ingress (lume_decode_ingress.h, Android). */

#ifndef LUME_DECODE_BACKEND_H
#define LUME_DECODE_BACKEND_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct LumeDecOpts {
    uint32_t codec;     /* LumeCodec */
    uint32_t width;     /* null: output geometry; mediacodec: initial coded size */
    uint32_t height;
    uint32_t decode_us; /* null backend only: simulated decode time */
    uint32_t max_width; /* mediacodec: adaptive-playback ceiling (0 = default) */
    uint32_t max_height;
} LumeDecOpts;

typedef struct LumeDecFrame {
    uint64_t seq; /* seq passed to put_au for the AU this frame came from */
    int fd;       /* fd handle kinds: owned by the backend until release(); else -1 */
    int64_t native_handle; /* LUME_HANDLE_AHARDWAREBUFFER: AHardwareBuffer*, one reference held until release() */
    uint32_t width;
    uint32_t height;
    uint32_t stride[2];
    uint32_t offset[2];
    uint64_t modifier;
    uint32_t format;      /* LumePixelFormat */
    uint32_t handle_kind; /* LumeHandleKind */
    void* priv;           /* non-NULL backend handle for release() */
} LumeDecFrame;

/* put_au, get_frame and release run concurrently on different threads (input,
 * output, and whichever thread retires the frame). */
typedef struct LumeDecBackend {
    const char* name;
    int (*open)(const LumeDecOpts* opts, void** out);
    /* 0 = accepted, < 0 = decoder rejected the AU */
    int (*put_au)(void* dec, const uint8_t* au, size_t len, uint64_t seq);
    /* 1 = frame, 0 = nothing within ~timeout_ms, < 0 = corrupt frame (already dropped) */
    int (*get_frame)(void* dec, LumeDecFrame* out, int timeout_ms);
    void (*release)(void* dec, void* priv);
    void (*close)(void* dec);
} LumeDecBackend;

extern const LumeDecBackend lume_backend_null; /* tests only: CPU_SHM frames, no decoding */
#ifdef LUME_HAVE_CPU_SHM
extern const LumeDecBackend lume_backend_cpu_shm; /* portable headless E2E CPU_SHM backend */
int lume_cpu_shm_activate(void* dec);
void lume_cpu_shm_set_codec(void* dec, uint32_t codec);
int lume_cpu_shm_park(void* dec);
void lume_cpu_shm_suspend(void* dec);
int lume_cpu_shm_recover(void* dec, bool flush);
void lume_cpu_shm_set_min_render_seq(void* dec, uint64_t min_seq);
#endif
#ifdef LUME_HAVE_RKMPP
extern const LumeDecBackend lume_backend_rkmpp;
#endif
#ifdef LUME_HAVE_MEDIACODEC
extern const LumeDecBackend lume_backend_mediacodec; /* Android: AMediaCodec -> AHardwareBuffer */
/* Called with input and output quiesced. Renderer releases remain legal. */
int lume_mediacodec_activate(void* dec);
/* Update codec while suspended and quiesced (used by LUME_CODEC_ANY tiles). */
void lume_mediacodec_set_codec(void* dec, uint32_t codec);
/* Flush a running codec and drop queued reader images so it stays configured
 * without holding pre-hidden frames. Falls back to suspend() on error. */
int lume_mediacodec_park(void* dec);
void lume_mediacodec_suspend(void* dec);
int lume_mediacodec_recover(void* dec, bool flush);
/* Suppresses surface rendering for seq < min_seq during shadow GOP fast catch-up. */
void lume_mediacodec_set_min_render_seq(void* dec, uint64_t min_seq);
#endif

#endif /* LUME_DECODE_BACKEND_H */
