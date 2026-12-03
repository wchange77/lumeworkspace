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
#include "lume_tile_qos.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LumeDecodeIngress LumeDecodeIngress;

/* Called when the tile needs a key frame; the RTC layer turns it into RTCP
 * FIR/PLI. Never called with an ingress lock held. Must not block or call back
 * into the ingress. reason is LumeQosIdrReason, attempt is 1-based. */
typedef void (*LumeIdrRequestFn)(void* ctx, uint32_t tile_id, uint32_t reason, uint32_t attempt);

typedef struct LumeDecodeIngressConfig {
    const char* backend;         /* "mediacodec" (Android, or tests with the fake NDK) */
    uint32_t tile_id;
    uint32_t codec;              /* LUME_CODEC_H264 = 1, LUME_CODEC_H265 = 2 */
    uint32_t width;              /* initial coded size; in-band changes are followed */
    uint32_t height;
    uint32_t max_width;          /* largest size the stream may switch to without a codec */
    uint32_t max_height;         /* reset; 0 = max(initial, 1920x1080), the focus tier */
    LumeTileVisibility initial;  /* Contract 3 visibility at start */
    LumeIdrRequestFn request_idr; /* required */
    void* ctx;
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
} LumeDecodeIngressStats;

/* Opens the decoder if visible and starts the output thread. pool must outlive the
 * ingress. Returns 0, -EINVAL, -ENOTSUP (backend not built in), -ENODEV (no
 * hardware decoder: there is no software fallback) or another -errno. */
int lume_decode_ingress_create(const LumeDecodeIngressConfig* cfg, LumeFramePool* pool, LumeDecodeIngress** out);

/* Largest seq push_au accepts: the backend passes seq as the presentation
 * time in microseconds, which the platform turns into int64 nanoseconds. */
#define LUME_DECODE_INGRESS_MAX_SEQ ((1ull << 53) - 1u)

/* One complete Annex-B access unit. seq is strictly increasing per tile and
 * at most LUME_DECODE_INGRESS_MAX_SEQ; capture_ts_us uses CLOCK_MONOTONIC.
 * Returns 0 when decoded, a positive LumeQosAuVerdict when refused by policy
 * (hidden, gated, stale), -EINVAL / -ERANGE for bad arguments, or -errno when
 * the decoder rejected it (the tile then gates to the next IDR). -EAGAIN
 * includes recovery in progress, and -EIO means recovery was exhausted. */
int lume_decode_ingress_push_au(LumeDecodeIngress* in, uint64_t seq, uint64_t capture_ts_us, const uint8_t* au,
                                size_t len);

/* Applies a Contract 3 tile.qos visibility. */
void lume_decode_ingress_set_visibility(LumeDecodeIngress* in, LumeTileVisibility v);

void lume_decode_ingress_get_stats(LumeDecodeIngress* in, LumeDecodeIngressStats* out);

/* Stops output and releases the codec (idempotent). Renderer leases stay valid. */
void lume_decode_ingress_stop(LumeDecodeIngress* in);

/* Stops and frees the ingress. Returns -EBUSY with the ingress and reader intact
 * while frames are still in the pool: destroy or drain the pool first. */
int lume_decode_ingress_destroy(LumeDecodeIngress* in);

#ifdef __cplusplus
}
#endif

#endif /* LUME_DECODE_INGRESS_H */
