/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * liblume_rtc.so: the Android bring-up surface of rtc/ (ADR-001 rev 5).
 *
 * One LumeRtcTile = a Contract 1 frame pool (<= 3 frames) + the hardware
 * decode ingress (AMediaCodec -> AHardwareBuffer, lume_decode_ingress.h)
 * + optionally a network AU receiver (lume_au_receiver.h) that feeds it and
 * sends key-frame requests back to the sender.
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
#include "lume_tile_qos.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Exported from liblume_rtc.so even when the build uses -fvisibility=hidden
 * (the version script then decides what is global). */
#if defined(__GNUC__) || defined(__clang__)
#define LUME_RTC_EXPORT __attribute__((visibility("default")))
#else
#define LUME_RTC_EXPORT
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

/* Opens the hardware decoder, then starts the receiver; other threads see
 * the decoder only once both run. Returns 0, -EALREADY, -EINVAL (after stop),
 * -ENODEV (no hardware decoder; there is no software fallback) or -errno.
 * A tile is started at most once. */
LUME_RTC_EXPORT int lume_rtc_tile_start(LumeRtcTile* t);

/* One Annex-B AU (lume_decode_ingress_push_au). -EINVAL before start or after
 * stop; -EBUSY when a receiver feeds the tile. */
LUME_RTC_EXPORT int lume_rtc_tile_push_au(LumeRtcTile* t, uint64_t seq, uint64_t capture_ts_us, const uint8_t* au, size_t len);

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

/* Stops the receiver and the decoder's output thread (idempotent). */
LUME_RTC_EXPORT void lume_rtc_tile_stop(LumeRtcTile* t);

/* Stops and frees everything. -EBUSY (nothing freed) while the renderer still
 * holds a frame or is still inside lume_rtc_tile_release_frame: let it finish,
 * then call again. NULL is a no-op. */
LUME_RTC_EXPORT int lume_rtc_tile_destroy(LumeRtcTile* t);

#ifdef __cplusplus
}
#endif

#endif /* LUME_RTC_ANDROID_H */
