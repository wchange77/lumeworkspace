// SPDX-License-Identifier: GPL-3.0-only
// Strict C++17 compile & layout check across all 6 public C headers + Android glue.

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

#include <cstddef>
#include <cstdio>

static_assert(LUME_FRAME_INGRESS_ABI_VERSION == 2u, "Contract 1 ABI version must be 2");
static_assert(sizeof(LumeFrameDescriptor) == 104, "Contract 1 LumeFrameDescriptor must be 104 bytes");
static_assert(offsetof(LumeFrameDescriptor, media_pts_us) == 96, "Contract 1 media_pts_us offset must be 96");
static_assert(LUME_HANDLE_AHARDWAREBUFFER == 5, "LUME_HANDLE_AHARDWAREBUFFER must be 5");
static_assert(LUME_AUDIO_FRAME_ABI_VERSION == 1u, "Contract 5 ABI version must be 1");
static_assert(sizeof(LumeTileLatencyReport) == 16, "Contract 5 LumeTileLatencyReport must be 16 bytes");
static_assert(LUME_BOX_ABI_VERSION == 1, "LUME_BOX_ABI_VERSION must be 1");
static_assert(LUME_BOX_PANIC == -9, "LUME_BOX_PANIC must be -9");
static_assert(sizeof(LumeMobileTouchEvent) == 40, "LumeMobileTouchEvent must be 40 bytes");

int main() {
    LumeBoxFrameSource null_rtc = lume_rtc_box_source_make(nullptr);
    LumeFrameDescriptor desc{};
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    if (null_rtc.consume_latest(null_rtc.pool, &desc, &tok) != LUME_POOL_ERR_INVALID_ARG) {
        return 1;
    }
    if (null_rtc.release_frame(null_rtc.pool, tok) != LUME_POOL_ERR_INVALID_TOKEN) {
        return 2;
    }
    std::printf("[interop-cpp17] PASS — all 6 subsystem headers + glue compile cleanly under strict C++17.\n");
    return 0;
}
