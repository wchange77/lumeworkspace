/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_direct_capture.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#endif

typedef struct MockHandleTracker {
    _Atomic int retained;
    _Atomic int released;
} MockHandleTracker;

static bool mock_retain(void* ctx, int64_t handle)
{
    MockHandleTracker* t = (MockHandleTracker*)ctx;
    if (handle <= 0) {
        return false;
    }
    atomic_fetch_add(&t->retained, 1);
    return true;
}

static void mock_release(void* ctx, int64_t handle)
{
    (void)handle;
    MockHandleTracker* t = (MockHandleTracker*)ctx;
    atomic_fetch_add(&t->released, 1);
}

static void test_six_tile_limit_and_zero_leak_lifecycle(void)
{
    LumeDirectSession* s = NULL;
    assert(lume_direct_session_create(&s) == LUME_DIRECT_OK);

    MockHandleTracker tracker = {0};
    LumeDirectSurfaceHooks hooks = {
        .ctx = &tracker,
        .retain_handle = mock_retain,
        .release_handle = mock_release,
    };

    for (uint32_t id = 1u; id <= LUME_DIRECT_MAX_TILES; ++id) {
        LumeDirectTileConfig cfg = {
            .tile_id = id,
            .width = 1920u,
            .height = 1080u,
            .format = LUME_FMT_BGRA8,
            .handle_kind = LUME_HANDLE_DXGI_SHARED,
            .pool_capacity = 3u,
            .label = "Local Display",
            .single_window = (id == 6u),
            .hooks = hooks,
        };
        assert(lume_direct_tile_attach(s, &cfg) == LUME_DIRECT_OK);
    }

    /* 7th tile exceeds LUME_DIRECT_MAX_TILES (6). */
    LumeDirectTileConfig overflow = {
        .tile_id = 7u,
        .width = 1920u,
        .height = 1080u,
        .format = LUME_FMT_BGRA8,
        .handle_kind = LUME_HANDLE_DXGI_SHARED,
        .pool_capacity = 3u,
        .label = "Too Many",
        .single_window = false,
        .hooks = hooks,
    };
    assert(lume_direct_tile_attach(s, &overflow) == LUME_DIRECT_ERR_MAX_TILES);

    /* Burst 5 frames into tile 1: frames 1..4 superseded, frame 5 stays pending. */
    LumeDirectFrameInput in = {
        .native_handle = 1001,
        .capture_ts_us = 1000u,
        .width = 1920u,
        .height = 1080u,
        .stride = {1920u * 4u, 0u},
        .offset = {0u, 0u},
        .modifier = 0u,
    };
    uint64_t seq = 0;
    for (int i = 0; i < 5; ++i) {
        in.native_handle = 1001 + i;
        in.capture_ts_us = (uint64_t)(i + 1) * 16667u;
        assert(lume_direct_submit_frame(s, 1u, &in, &seq) == LUME_DIRECT_OK);
        assert(seq == (uint64_t)(i + 1));
    }
    assert(atomic_load(&tracker.retained) == 5);
    assert(atomic_load(&tracker.released) == 4);

    /* Consume 3 frames without releasing -> 4th submit hits FULL without leaking handle! */
    LumeFrameDescriptor desc;
    LumeFrameToken tok[3];
    assert(lume_direct_consume_latest(s, 1u, &desc, &tok[0]) == LUME_DIRECT_OK);
    assert(desc.frame_seq == 5u);
    assert(desc.handle_kind == LUME_HANDLE_DXGI_SHARED);
    assert(desc.decode_done_ts_us == desc.capture_ts_us);

    in.native_handle = 2001;
    assert(lume_direct_submit_frame(s, 1u, &in, &seq) == LUME_DIRECT_OK);
    assert(lume_direct_consume_latest(s, 1u, &desc, &tok[1]) == LUME_DIRECT_OK);

    in.native_handle = 2002;
    assert(lume_direct_submit_frame(s, 1u, &in, &seq) == LUME_DIRECT_OK);
    assert(lume_direct_consume_latest(s, 1u, &desc, &tok[2]) == LUME_DIRECT_OK);

    in.native_handle = 2003;
    assert(lume_direct_submit_frame(s, 1u, &in, &seq) == LUME_DIRECT_ERR_FULL);
    /* Rejected frame retained + immediately released -> no leak. */
    assert(atomic_load(&tracker.retained) - atomic_load(&tracker.released) == 3);

    /* Visibility hidden pauses tile; submit returns PAUSED without retaining. */
    assert(lume_direct_tile_set_visibility(s, 1u, LUME_DIRECT_VIS_HIDDEN) == LUME_DIRECT_OK);
    assert(lume_direct_submit_frame(s, 1u, &in, &seq) == LUME_DIRECT_ERR_PAUSED);

    assert(lume_direct_release_frame(s, 1u, tok[0]) == LUME_DIRECT_OK);
    assert(lume_direct_release_frame(s, 1u, tok[1]) == LUME_DIRECT_OK);
    assert(lume_direct_release_frame(s, 1u, tok[2]) == LUME_DIRECT_OK);

    /* Resume + reconfigure drains cleanly. */
    assert(lume_direct_tile_set_visibility(s, 1u, LUME_DIRECT_VIS_FOCUS) == LUME_DIRECT_OK);
    in.native_handle = 2004;
    assert(lume_direct_submit_frame(s, 1u, &in, &seq) == LUME_DIRECT_OK);
    assert(lume_direct_tile_reconfigure(s, 1u, 2560u, 1440u, false) == LUME_DIRECT_OK);

    /* Session destroy retires everything -> exact 1:1 retain == release. */
    lume_direct_session_destroy(s);
    assert(atomic_load(&tracker.retained) == atomic_load(&tracker.released));
}

static void test_contract3_local_upsert_json(void)
{
    LumeDirectSession* s = NULL;
    assert(lume_direct_session_create(&s) == LUME_DIRECT_OK);

    LumeDirectTileConfig cfg = {
        .tile_id = 3u,
        .width = 2560u,
        .height = 1440u,
        .format = LUME_FMT_BGRA8,
        .handle_kind = LUME_HANDLE_CPU_SHM,
        .pool_capacity = 2u,
        .label = "IDE \"Main\"\\1",
        .single_window = true,
        .hooks = {0},
    };
    assert(lume_direct_tile_attach(s, &cfg) == LUME_DIRECT_OK);

    char buf[512];
    size_t n = 0;
    assert(lume_direct_format_tile_upsert_ndjson(s, 3u, true, buf, sizeof(buf), &n) == LUME_DIRECT_OK);
    const char* expected =
        "{\"v\":1,\"type\":\"tile.upsert\",\"tile_id\":3,\"kind\":\"local\","
        "\"label\":\"IDE \\\"Main\\\"\\\\1\",\"width\":2560,\"height\":1440,"
        "\"online\":true,\"audio_active\":false,\"single_window\":true}";
    assert(strcmp(buf, expected) == 0);
    assert(n == strlen(expected));

    lume_direct_session_destroy(s);
}

#ifdef __APPLE__
static void test_macos_real_iosurface_zero_copy(void)
{
    int width = 1920;
    int height = 1080;
    int bpe = 4;
    int bpr = width * bpe;
    int alloc_size = bpr * height;
    int pix_fmt = 0x42475241; /* kCVPixelFormatType_32BGRA ('BGRA') */

    CFStringRef keys[6] = {
        kIOSurfaceWidth,
        kIOSurfaceHeight,
        kIOSurfaceBytesPerElement,
        kIOSurfaceBytesPerRow,
        kIOSurfaceAllocSize,
        kIOSurfacePixelFormat,
    };
    CFNumberRef vals[6] = {
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &width),
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &height),
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bpe),
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bpr),
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &alloc_size),
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &pix_fmt),
    };
    CFDictionaryRef props = CFDictionaryCreate(
        kCFAllocatorDefault,
        (const void**)keys,
        (const void**)vals,
        6,
        &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks);
    for (int i = 0; i < 6; ++i) {
        CFRelease(vals[i]);
    }
    IOSurfaceRef surf = IOSurfaceCreate(props);
    CFRelease(props);
    assert(surf != NULL);
    CFIndex base_rc = CFGetRetainCount(surf);
    assert(base_rc >= 1);

    LumeDirectSession* s = NULL;
    assert(lume_direct_session_create(&s) == LUME_DIRECT_OK);
    LumeDirectTileConfig cfg = {
        .tile_id = 1u,
        .width = 1920u,
        .height = 1080u,
        .format = LUME_FMT_BGRA8,
        .handle_kind = LUME_HANDLE_IOSURFACE,
        .pool_capacity = 3u,
        .label = "Mac Built-in Display",
        .single_window = false,
        .hooks = lume_direct_iosurface_hooks(),
    };
    assert(lume_direct_tile_attach(s, &cfg) == LUME_DIRECT_OK);

    uint64_t seq = 0;
    assert(lume_direct_iosurface_submit(s, 1u, surf, 5000u, &seq) == LUME_DIRECT_OK);
    assert(CFGetRetainCount(surf) == base_rc + 1);

    /* Supersede with second submission of same surface: retain count stays base_rc + 1. */
    assert(lume_direct_iosurface_submit(s, 1u, surf, 21667u, &seq) == LUME_DIRECT_OK);
    assert(CFGetRetainCount(surf) == base_rc + 1);

    LumeFrameDescriptor desc;
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    assert(lume_direct_consume_latest(s, 1u, &desc, &tok) == LUME_DIRECT_OK);
    assert(desc.handle_kind == LUME_HANDLE_IOSURFACE);
    assert(desc.width == 1920u && desc.height == 1080u);
    assert(desc.native_handle == (int64_t)(uintptr_t)surf);

    assert(lume_direct_release_frame(s, 1u, tok) == LUME_DIRECT_OK);
    assert(CFGetRetainCount(surf) == base_rc);

    lume_direct_session_destroy(s);
    assert(CFGetRetainCount(surf) == base_rc);
    CFRelease(surf);
    printf("  [PASS] macOS real IOSurfaceRef zero-copy 1920x1080 1:1 retain/release verified\n");
}
#endif

int main(void)
{
    test_six_tile_limit_and_zero_leak_lifecycle();
    test_contract3_local_upsert_json();
#ifdef __APPLE__
    test_macos_real_iosurface_zero_copy();
#endif
    printf("[direct] ALL direct-plug local capture tests passed.\n");
    return 0;
}
