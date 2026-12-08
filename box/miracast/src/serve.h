/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_MIRACAST_SERVE_H
#define LUME_MIRACAST_SERVE_H

#include "lume_miracast_wfd_caps.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct LumeMiracastServeConfig {
    const char *listen_address;
    uint16_t mice_port;
    uint16_t rtsp_port;
    uint16_t rtp_port;
    uint32_t tile_id;
    LumeWfdVideoProfile profile;
    uint32_t idle_timeout_ms;
    uint32_t heartbeat_ms;
    bool pin_required;
    const char *configured_pin;
    const char *media_unix;
    const char *lau1_host;
    uint16_t lau1_port;
    const char *audio_unix;
} LumeMiracastServeConfig;

int lume_miracast_serve(const LumeMiracastServeConfig *cfg);

#endif
