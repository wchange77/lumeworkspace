/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * liblume_rtc.so: the Android bring-up surface of rtc/ (ADR-001 rev 5).
 *
 * One LumeRtcTile = a Contract 1 frame pool (<= 3 frames) + the hardware
 * decode ingress (AMediaCodec -> AHardwareBuffer, lume_decode_ingress.h)
 * + optionally a video transport that feeds it and sends key-frame requests.
 *
 * Two callers:
 * - the box renderer, in-process, through this C ABI;
 * - the Java/Kotlin app shell, through JNI: class org.lumeworkspace.rtc.LumeRtc
 *   (rtc/android/java/, wrapper in src/lume_rtc_jni.c).
 *
 * Lifecycle: create -> start -> AUs (push_au, or the receiver) + set_visibility
 * + consume/release ... -> stop -> the renderer releases every frame it holds
 * -> destroy.
 *
 * Threads: create/start/stop/destroy/set_visibility on one control thread;
 * push_au on one decode thread (only without a receiver); consume/release on
 * the render thread; get_stats on any thread. Nothing may call into a tile
 * once destroy has returned 0; the JNI layer enforces that with handles.
 *
 * Key-frame requests go to the receiver (if any) and to cfg.request_idr (if
 * set). Without either, poll get_stats: ingress.qos.idr_requests counts them.
 */

#ifndef LUME_RTC_ANDROID_H
#define LUME_RTC_ANDROID_H

#include <stdint.h>

#include "lume_au_receiver.h"
#include "lume_decode_ingress.h"
#include "lume_frame_ingress.h"
#include "lume_rtc_wire.h" /* LUME_CODEC_H264 / LUME_CODEC_H265 for cfg.codec */
#include "lume_tile_fence.h"
#include "lume_tile_qos.h"
#include "lume_video_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Exported from liblume_rtc.so even when the build uses -fvisibility=hidden
 * (the version script then decides what is global). */
#if defined(__GNUC__) || defined(__clang__)
#ifndef LUME_RTC_EXPORT
#define LUME_RTC_EXPORT __attribute__((visibility("default")))
#endif
#else
#ifndef LUME_RTC_EXPORT
#define LUME_RTC_EXPORT
#endif
#endif

typedef struct LumeRtcTile LumeRtcTile;

typedef struct LumeRtcTileConfig {
    uint32_t tile_id;
    uint32_t codec;            /* LUME_CODEC_H264 = 1, LUME_CODEC_H265 = 2 */
    uint32_t width;            /* initial coded size */
    uint32_t height;
    uint32_t max_width;        /* 0 = max(initial, 1920x1080); see lume_decode_ingress.h */
    uint32_t max_height;
    LumeTileVisibility initial;
    /* Optional network receiver; LUME_AU_TRANSPORT_NONE = AUs come from push_au. */
    LumeAuTransport rx_transport;
    const char* rx_bind_addr;  /* NULL = "127.0.0.1" (loopback; with adb forward) */
    uint16_t rx_port;          /* 0 = any free port (see stats.rx_port) */
    LumeIdrRequestFn request_idr; /* optional; same rules as in lume_decode_ingress.h */
    void* ctx;
    const char* backend;             /* NULL = "mediacodec"; "cpu_shm" for headless host E2E */
    bool enable_gop_shadow;          /* retain 1-GOP shadow buffer (<= 4 MiB) for fast catch-up */
    uint32_t gop_shadow_max_bytes;   /* 0 = LUME_GOP_SHADOW_MAX_BYTES */
    bool require_bus_evict_fence;    /* true: destroy enforces BUS_EVICTED AND RENDER_FRAMES_RELEASED */
    LumeTileFenceReleaseFn fence_release_cb; /* optional callback invoked once when dual fence clears */
    void* fence_release_ctx;
} LumeRtcTileConfig;

typedef struct LumeRtcTileStats {
    LumeDecodeIngressStats ingress; /* zero before start */
    LumeFramePoolStats pool;
    LumeAuReceiverStats rx;         /* zero without a receiver */
    uint32_t started;
    uint32_t rx_port;               /* bound receiver port, 0 without one */
} LumeRtcTileStats;

/* Creates the pool and, if configured, binds the receiver; no decoder yet.
 * Returns 0, -EINVAL, -EADDRINUSE or another -errno. */
LUME_RTC_EXPORT int lume_rtc_tile_create(const LumeRtcTileConfig* cfg, LumeRtcTile** out);

/* Attach a transport adapter to the same ingress used by the built-in
 * receiver. cfg.rx_transport must be LUME_AU_TRANSPORT_NONE. */
LUME_RTC_EXPORT int lume_rtc_tile_create_with_transport(const LumeRtcTileConfig* cfg,
                                                       const LumeVideoTransport* transport, LumeRtcTile** out);

/* Opens the hardware decoder if visible, then starts the transport. Returns
 * 0, -EALREADY, -EINVAL (after stop),
 * -ENODEV (no hardware decoder; there is no software fallback) or -errno.
 * A tile is started at most once. */
LUME_RTC_EXPORT int lume_rtc_tile_start(LumeRtcTile* t);

/* One Annex-B AU (lume_decode_ingress_push_au). -EINVAL before start or after
 * stop; -EBUSY when a transport feeds the tile. */
LUME_RTC_EXPORT int lume_rtc_tile_push_au(LumeRtcTile* t, uint64_t seq, uint64_t capture_ts_us, const uint8_t* au, size_t len);

/* One Annex-B AU with decoupled capture_ts_us and true media_pts_us. */
LUME_RTC_EXPORT int lume_rtc_tile_push_au_pts(LumeRtcTile* t, uint64_t seq, uint64_t capture_ts_us,
                                              uint64_t media_pts_us, const uint8_t* au, size_t len);

/* Contract 3 tile.qos visibility; before start it sets the initial one. */
LUME_RTC_EXPORT void lume_rtc_tile_set_visibility(LumeRtcTile* t, LumeTileVisibility v);

/* Renderer: takes the newest frame. Returns 1 with *out_desc / *out_token
 * (out_desc->native_handle is the AHardwareBuffer*; see the handle rules in
 * lume_decode_ingress.h), 0 when there is none, or -EINVAL. Every frame taken
 * must be given back with lume_rtc_tile_release_frame after the GPU is done. */
LUME_RTC_EXPORT int lume_rtc_tile_consume_latest_ahb(LumeRtcTile* t, LumeFrameDescriptor* out_desc, LumeFrameToken* out_token);

/* 0, or -EINVAL for an unknown or already released token. */
LUME_RTC_EXPORT int lume_rtc_tile_release_frame(LumeRtcTile* t, LumeFrameToken token);

LUME_RTC_EXPORT void lume_rtc_tile_get_stats(LumeRtcTile* t, LumeRtcTileStats* out);

/* Built-in receiver pacing metrics. Zero for a tile using another AU source. */
LUME_RTC_EXPORT void lume_rtc_tile_get_pacing_stats(LumeRtcTile* t, LumeAuPacingStats* out);

/* Stops the transport and decoder (idempotent). Existing frames remain valid. */
LUME_RTC_EXPORT void lume_rtc_tile_stop(LumeRtcTile* t);

/* Marks LUME_TILE_FENCE_BUS_EVICTED on the tile's dual-fence reclamation guard. */
LUME_RTC_EXPORT void lume_rtc_tile_mark_bus_evicted(LumeRtcTile* t);

/* Returns current LUME_TILE_FENCE_* bitmask for the tile (0 if t == NULL). */
LUME_RTC_EXPORT uint32_t lume_rtc_tile_fence_state(const LumeRtcTile* t);

/* Enforces both LUME_TILE_FENCE_BUS_EVICTED and LUME_TILE_FENCE_RENDER_FRAMES_RELEASED
 * before freeing underlying decoder, pool, and native resources. Returns -EBUSY
 * until both fences are set. NULL is a no-op returning 0. */
LUME_RTC_EXPORT int lume_rtc_tile_destroy_fenced(LumeRtcTile* t);

/* Stops and frees the tile. When cfg.require_bus_evict_fence is true, requires
 * lume_rtc_tile_mark_bus_evicted() as well as all render frames released.
 * While a fence is pending, -EBUSY leaves the tile intact for retry.
 * NULL is a no-op. */
LUME_RTC_EXPORT int lume_rtc_tile_destroy(LumeRtcTile* t);

#ifdef __cplusplus
}
#endif

#endif /* LUME_RTC_ANDROID_H */
