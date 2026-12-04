/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Cross-subsystem C11 ABI interoperability & dataflow test.
 * Includes all 6 public C headers together in one strict C11 translation unit,
 * verifies ABI layout invariants, and runs real LumeRtcTile (fake_ndk MediaCodec)
 * and LumeDirectSession pipelines through LumeBoxFrameSource glue.
 */

#define _POSIX_C_SOURCE 200809L

#include "lume_android_glue.h"
#include "lume_audio_bus.h"
#include "lume_box_android.h"
#include "lume_direct_capture.h"
#include "lume_ehid_bridge.h"
#include "lume_ehid_frame.h"
#include "lume_frame_ingress.h"
#include "lume_mobile_touch.h"
#include "lume_rtc_android.h"
#include "lume_tile_scheduler.h"
#include "lume_video_transport.h"
#include "fake_ndk.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

_Static_assert(LUME_FRAME_INGRESS_ABI_VERSION == 2u, "Contract 1 ABI version must be 2");
_Static_assert(sizeof(LumeFrameDescriptor) == 104, "Contract 1 LumeFrameDescriptor must be 104 bytes on 64-bit");
_Static_assert(offsetof(LumeFrameDescriptor, media_pts_us) == 96, "Contract 1 media_pts_us offset must be 96 on 64-bit");
_Static_assert(LUME_HANDLE_IOSURFACE == 3, "Contract 1 LUME_HANDLE_IOSURFACE == 3");
_Static_assert(LUME_HANDLE_AHARDWAREBUFFER == 5, "Contract 1 LUME_HANDLE_AHARDWAREBUFFER == 5");
_Static_assert(LUME_AUDIO_FRAME_ABI_VERSION == 1u, "Contract 5 LUME_AUDIO_FRAME_ABI_VERSION == 1");
_Static_assert(LUME_AUDIO_CODEC_PCM_F32 == 1 && LUME_AUDIO_CODEC_PCM_S16 == 2 && LUME_AUDIO_CODEC_OPUS == 3,
               "Contract 5 LumeAudioCodec enum values frozen");
_Static_assert(sizeof(LumeTileLatencyReport) == 16, "Contract 5 LumeTileLatencyReport must be 16 bytes");
_Static_assert(LUME_BOX_ABI_VERSION == 1, "Box Android C ABI version == 1");
_Static_assert(LUME_BOX_PANIC == -9, "Box Android C ABI panic code == -9");
_Static_assert(sizeof(LumeBoxImuSample) == 32, "LumeBoxImuSample C layout must be 32 bytes");
_Static_assert(sizeof(LumeMobileTouchEvent) == 40, "Mobile touch wire struct must be 40 bytes");
_Static_assert(LUME_EHID_CMD_RELEASE_ALL == 0x11u, "ESP-HID RELEASE_ALL opcode == 0x11");

static void sleep_ms(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void test_rtc_tile_to_box_frame_source(void) {
    fake_ndk_reset();

    LumeRtcTileConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.tile_id = 7u;
    cfg.codec = LUME_CODEC_H264;
    cfg.width = 1280u;
    cfg.height = 720u;
    cfg.initial = LUME_TILE_FOCUS;
    cfg.rx_transport = LUME_AU_TRANSPORT_NONE;

    LumeRtcTile* tile = NULL;
    assert(lume_rtc_tile_create(&cfg, &tile) == 0);
    assert(tile != NULL);
    assert(lume_rtc_tile_start(tile) == 0);

    LumeBoxFrameSource src = lume_rtc_box_source_make(tile);

    /* Empty before first decoded frame: adapter must translate rtc 0 -> LUME_POOL_EMPTY (1). */
    LumeFrameDescriptor desc;
    LumeFrameToken tok = 0u;
    assert(src.consume_latest(src.pool, &desc, &tok) == LUME_POOL_EMPTY);

    /* Push a real Annex-B SPS + PPS + IDR AU through fake MediaCodec -> AHardwareBuffer. */
    static const uint8_t kIdrAu[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1E,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x38, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x01, 0x22, 0x33
    };
    assert(lume_rtc_tile_push_au(tile, 1u, 123456u, kIdrAu, sizeof kIdrAu) == 0);

    LumePoolStatus st = LUME_POOL_EMPTY;
    for (int i = 0; i < 100; ++i) {
        st = src.consume_latest(src.pool, &desc, &tok);
        if (st == LUME_POOL_OK) {
            break;
        }
        sleep_ms(5);
    }
    assert(st == LUME_POOL_OK);
    assert(tok != LUME_FRAME_TOKEN_INVALID);
    assert(desc.tile_id == 7u);
    assert(desc.handle_kind == LUME_HANDLE_AHARDWAREBUFFER);
    assert(desc.native_handle != 0);
    assert(desc.width == 1280u && desc.height == 720u);

    /* Second consume without a new AU must yield LUME_POOL_EMPTY (1). */
    LumeFrameDescriptor desc2;
    LumeFrameToken tok2 = 0u;
    assert(src.consume_latest(src.pool, &desc2, &tok2) == LUME_POOL_EMPTY);

    /* Release via LumeBoxFrameSource returns LUME_POOL_OK (0); double-release returns INVALID_TOKEN. */
    assert(src.release_frame(src.pool, tok) == LUME_POOL_OK);
    assert(src.release_frame(src.pool, tok) == LUME_POOL_ERR_INVALID_TOKEN);

    /* Null/invalid guard checks. */
    assert(src.consume_latest(NULL, &desc, &tok) == LUME_POOL_ERR_INVALID_ARG);
    assert(src.release_frame(src.pool, LUME_FRAME_TOKEN_INVALID) == LUME_POOL_ERR_INVALID_TOKEN);

    assert(lume_rtc_tile_destroy(tile) == 0);
    FakeNdkStats ndk;
    fake_ndk_get_stats(&ndk);
    assert(ndk.ahb_live == 0u && ndk.images_live == 0u && ndk.codecs_live == 0u && ndk.readers_live == 0u);
    assert(ndk.bad_calls == 0u);
}

typedef struct TestHookCounts {
    int retains;
    int releases;
} TestHookCounts;

static bool test_retain(void* ctx, int64_t handle) {
    TestHookCounts* c = (TestHookCounts*)ctx;
    if (handle == 0) {
        return false;
    }
    c->retains++;
    return true;
}

static void test_release(void* ctx, int64_t handle) {
    TestHookCounts* c = (TestHookCounts*)ctx;
    if (handle != 0) {
        c->releases++;
    }
}

static void test_direct_session_to_box_frame_source(void) {
    LumeDirectSession* session = NULL;
    assert(lume_direct_session_create(&session) == LUME_DIRECT_OK);

    TestHookCounts counts = {0, 0};
    LumeDirectTileConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.tile_id = 3u;
    cfg.width = 1920u;
    cfg.height = 1080u;
    cfg.format = LUME_FMT_BGRA8;
    cfg.handle_kind = LUME_HANDLE_CPU_SHM;
    cfg.pool_capacity = 3u;
    cfg.label = "Local Monitor 1";
    cfg.hooks.ctx = &counts;
    cfg.hooks.retain_handle = test_retain;
    cfg.hooks.release_handle = test_release;
    assert(lume_direct_tile_attach(session, &cfg) == LUME_DIRECT_OK);

    LumeDirectBoxBinding binding = {session, 3u};
    LumeBoxFrameSource src = lume_direct_box_source_make(&binding);

    LumeFrameDescriptor desc;
    LumeFrameToken tok = 0u;
    assert(src.consume_latest(src.pool, &desc, &tok) == LUME_POOL_EMPTY);

    LumeDirectFrameInput in;
    memset(&in, 0, sizeof in);
    in.native_handle = 0x123456;
    in.capture_ts_us = 999000u;
    in.width = 1920u;
    in.height = 1080u;
    in.stride[0] = 1920u * 4u;
    uint64_t seq = 0u;
    assert(lume_direct_submit_frame(session, 3u, &in, &seq) == LUME_DIRECT_OK);
    assert(seq == 1u && counts.retains == 1 && counts.releases == 0);

    assert(src.consume_latest(src.pool, &desc, &tok) == LUME_POOL_OK);
    assert(desc.tile_id == 3u && desc.native_handle == 0x123456 && desc.width == 1920u);
    assert(src.release_frame(src.pool, tok) == LUME_POOL_OK);
    assert(counts.releases == 1);
    assert(src.release_frame(src.pool, tok) == LUME_POOL_ERR_INVALID_TOKEN);

    lume_direct_session_destroy(session);
}

int main(void) {
    test_rtc_tile_to_box_frame_source();
    test_direct_session_to_box_frame_source();
    printf("[interop-c11] PASS — all 6 subsystem C headers + RTC/Direct -> LumeBoxFrameSource glue verified.\n");
    return 0;
}
