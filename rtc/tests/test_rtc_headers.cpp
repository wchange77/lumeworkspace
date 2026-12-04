/* SPDX-License-Identifier: GPL-3.0-only */
#include "lume_gop_shadow.h"
#include "lume_local_media_transport.h"
#include "lume_rtc_android.h"
#include "lume_tile_fence.h"
#include "lume_tile_scheduler.h"

extern "C" int rtc_c_header(void);

int main() {
    LumeRtcTileConfig config{};
    return rtc_c_header() != config.initial;
}
