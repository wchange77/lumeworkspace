/* SPDX-License-Identifier: GPL-3.0-only */
#include "lume_gop_shadow.h"
#include "lume_local_media_transport.h"
#include "lume_rtc_android.h"
#include "lume_tile_fence.h"
#include "lume_tile_scheduler.h"

int rtc_c_header(void) {
    LumeRtcTileConfig config = {0};
    config.codec = LUME_CODEC_H265; /* exported by lume_rtc_android.h */
    return config.initial;
}
