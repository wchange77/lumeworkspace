/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * macOS zero-copy IOSurfaceRef adapter for Direct-Plug mode (Contract 1
 * LUME_HANDLE_IOSURFACE = 3).
 */

#ifdef __APPLE__

#include "lume_direct_capture.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>

static bool iosurface_retain(void* ctx, int64_t native_handle)
{
    (void)ctx;
    if (native_handle == 0) {
        return false;
    }
    CFRetain((CFTypeRef)(uintptr_t)native_handle);
    return true;
}

static void iosurface_release(void* ctx, int64_t native_handle)
{
    (void)ctx;
    if (native_handle != 0) {
        CFRelease((CFTypeRef)(uintptr_t)native_handle);
    }
}

LumeDirectSurfaceHooks lume_direct_iosurface_hooks(void)
{
    LumeDirectSurfaceHooks h;
    h.ctx = NULL;
    h.retain_handle = iosurface_retain;
    h.release_handle = iosurface_release;
    return h;
}

LumeDirectStatus lume_direct_iosurface_submit(LumeDirectSession* session,
                                              uint32_t tile_id,
                                              void* iosurface_ref,
                                              uint64_t capture_ts_us,
                                              uint64_t* out_frame_seq)
{
    if (session == NULL || tile_id == 0u || iosurface_ref == NULL) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    IOSurfaceRef surf = (IOSurfaceRef)iosurface_ref;
    size_t w = IOSurfaceGetWidth(surf);
    size_t h = IOSurfaceGetHeight(surf);
    size_t stride = IOSurfaceGetBytesPerRow(surf);
    if (w == 0u || h == 0u || stride == 0u || w > UINT32_MAX || h > UINT32_MAX || stride > UINT32_MAX) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }

    LumeDirectFrameInput in;
    in.native_handle = (int64_t)(uintptr_t)surf;
    in.capture_ts_us = capture_ts_us;
    in.width = (uint32_t)w;
    in.height = (uint32_t)h;
    in.stride[0] = (uint32_t)stride;
    in.stride[1] = 0u;
    in.offset[0] = 0u;
    in.offset[1] = 0u;
    in.modifier = 0u;

    return lume_direct_submit_frame(session, tile_id, &in, out_frame_seq);
}

#endif /* __APPLE__ */
