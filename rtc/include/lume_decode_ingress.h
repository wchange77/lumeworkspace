/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * In-process decode ingress: Annex-B access units in, Contract 1 frames out.
 *
 * The Android box path (ADR-001 rev 4): the MiniRTC export shim pushes each
 * AU here; a hardware decoder ("mediacodec": AMediaCodec -> AImageReader)
 * produces AHardwareBuffer frames, which go to the tile's LumeFramePool
 * (<= 3 in flight) as LUME_HANDLE_AHARDWAREBUFFER descriptors. A per-tile
 * QoS controller (lume_tile_qos.h) applies Contract 3 visibility: no decode
 * work while hidden, the pool paused, an immediate IDR request on resume, and
 * nothing shown until a clean IRAP has been decoded.
 *
 * Handle lifetime (Contract 1): native_handle is an AHardwareBuffer* with one
 * reference owned by the ingress from submit until release_cb, which drops it
 * (AHardwareBuffer_release) and returns the image to the decoder. The renderer
 * must not release it itself. vkAllocateMemory with
 * VkImportAndroidHardwareBufferInfoANDROID takes its own reference, and the
 * buffer layout comes from vkGetAndroidHardwareBufferPropertiesANDROID
 * (external format); stride/offset in the descriptor are informational.
 * Buffers cycle through a small fixed set, so cache Vulkan imports per buffer
 * (AHardwareBuffer_getId on API 31+).
 *
 * Threads: push_au from one thread (the RTC decode thread; it may wait up to
 * ~4 ms for a decoder input buffer, so never the network or render thread);
 * set_visibility from one control thread; frames are submitted from the
 * ingress's own output thread. A visibility change and a frame submit never
 * interleave, so no frame decoded before a hide can enter the pool after the
 * following resume. release_cb is safe from any thread and does not block.
 */

#ifndef LUME_DECODE_INGRESS_H
#define LUME_DECODE_INGRESS_H

#include <stddef.h>
#include <stdint.h>

#include "lume_frame_ingress.h"
#include "lume_gop_shadow.h"
#include "lume_tile_qos.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bounded seq -> (capture_ts_us, media_pts_us) correlation ring size. */
#define LUME_DECODE_INGRESS_PTS_RING_SIZE 32u

typedef struct LumeDecodeIngress LumeDecodeIngress;

/* Called when the tile needs a key frame; the RTC layer turns it into RTCP
 * FIR/PLI. Never called with an ingress lock held. Must not block or call back
 * into the ingress. reason is LumeQosIdrReason, attempt is 1-based. */
typedef void (*LumeIdrRequestFn)(void* ctx, uint32_t tile_id, uint32_t reason, uint32_t attempt);

typedef struct LumeDecodeIngressConfig {
    const char* backend;         /* "mediacodec" (Android/fake NDK) or "cpu_shm" (headless host E2E) */
    uint32_t tile_id;
    uint32_t codec;              /* LUME_CODEC_H264 = 1, LUME_CODEC_H265 = 2 */
    uint32_t width;              /* initial coded size; in-band changes are followed */
    uint32_t height;
    uint32_t max_width;          /* largest size the stream may switch to without a codec */
    uint32_t max_height;         /* reset; 0 = max(initial, 1920x1080), the focus tier */
    LumeTileVisibility initial;  /* Contract 3 visibility at start */
    LumeIdrRequestFn request_idr; /* required */
    void* ctx;
    bool enable_gop_shadow;       /* retain bounded 1-GOP shadow buffer (<= 4 MiB) for fast catch-up */
    uint32_t gop_shadow_max_bytes; /* 0 = LUME_GOP_SHADOW_MAX_BYTES (4 MiB) */
} LumeDecodeIngressConfig;

typedef struct LumeDecodeIngressStats {
    LumeTileQosStats qos;      /* AU verdicts, IDR requests, resume latency */
    uint64_t decoder_rejected; /* AUs the decoder did not accept (gated to an IDR) */
    uint64_t frames_submitted; /* accepted by the pool */
    uint64_t dropped_full;     /* pool full */
    uint64_t dropped_paused;   /* pool paused (hidden) */
    uint64_t dropped_invalid;  /* pool rejected the descriptor, or no free slot */
    uint32_t outstanding;      /* frames in the pool, not yet released */
    uint32_t reserved;
    /* pool submit time - capture_ts_us passed to push_au (decode + handoff) */
    uint64_t ready_p50_us;
    uint64_t ready_p99_us;
    uint64_t ready_max_us;
    uint64_t dropped_nonref_budget; /* peripheral non-ref AUs dropped by pixel/s budget */
    uint64_t shadow_catchups;       /* fast catch-up replays started on hidden -> visible */
    uint64_t shadow_catchup_frames; /* shadow GOP frames replayed through decoder */
    uint64_t shadow_overflow_drops; /* shadow GOPs discarded due to hard memory cap */
} LumeDecodeIngressStats;

/* Opens the decoder if visible and starts the output thread. pool must outlive the
 * ingress. Returns 0, -EINVAL, -ENOTSUP (backend not built in), -ENODEV (no
 * hardware decoder: there is no software fallback) or another -errno. */
int lume_decode_ingress_create(const LumeDecodeIngressConfig* cfg, LumeFramePool* pool, LumeDecodeIngress** out);

/* Largest seq push_au accepts: the backend passes seq as the presentation
 * time in microseconds, which the platform turns into int64 nanoseconds. */
#define LUME_DECODE_INGRESS_MAX_SEQ ((1ull << 53) - 1u)

/* One complete Annex-B access unit with decoupled capture_ts_us and true
 * media_pts_us. Stores seq -> (capture_ts_us, media_pts_us) in the 32-slot
 * ring so decoder presentationTimeUs never overwrites true media PTS. */
int lume_decode_ingress_push_au_pts(LumeDecodeIngress* in, uint64_t seq, uint64_t capture_ts_us,
                                    uint64_t media_pts_us, const uint8_t* au, size_t len);

/* Compatibility wrapper passing media_pts_us = capture_ts_us. */
int lume_decode_ingress_push_au(LumeDecodeIngress* in, uint64_t seq, uint64_t capture_ts_us, const uint8_t* au,
                                size_t len);

/* Applies a Contract 3 tile.qos visibility. */
void lume_decode_ingress_set_visibility(LumeDecodeIngress* in, LumeTileVisibility v);

void lume_decode_ingress_get_stats(LumeDecodeIngress* in, LumeDecodeIngressStats* out);

/* Snapshots 1-GOP shadow buffer stats if enabled; returns false if disabled or invalid. */
bool lume_decode_ingress_get_shadow_stats(LumeDecodeIngress* in, LumeGopShadowStats* out);

/* Stops output and releases the codec (idempotent). Renderer leases stay valid. */
void lume_decode_ingress_stop(LumeDecodeIngress* in);

/* Stops and frees the ingress. Returns -EBUSY with the ingress and reader intact
 * while frames are still in the pool: destroy or drain the pool first. */
int lume_decode_ingress_destroy(LumeDecodeIngress* in);

#ifdef __cplusplus
}
#endif

#endif /* LUME_DECODE_INGRESS_H */
