/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * libFuzzer harness for Wi-Fi Display RTSP M1-M7/M8/M16 state machine and
 * Table 6-1 WFD video/audio capability parsers (box/miracast/src/wfd_rtsp.c, wfd_caps.c).
 */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_rtsp.h"
#include "lume_miracast_wfd_caps.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static void run_rtsp_sequence(const uint8_t *data, size_t size, LumeWfdVideoProfile profile) {
    LumeWfdRtspSession s;
    if (lume_wfd_rtsp_init(&s, profile, LUME_WFD_RTP_DEFAULT_PORT) != 0) {
        return;
    }

    char reply[2048];
    char req[2048];
    uint64_t now_us = 1000u;

    /* Split fuzzer input on ASCII Record Separator (0x1E) to drive multi-step M1..M7/M16 exchanges. */
    size_t pos = 0;
    unsigned steps = 0;
    while (pos < size && steps < 16u) {
        const uint8_t *sep = memchr(data + pos, 0x1E, size - pos);
        size_t chunk_len = sep != NULL ? (size_t)(sep - (data + pos)) : (size - pos);

        size_t reply_len = 0;
        (void)lume_wfd_rtsp_handle_incoming(&s, (const char *)(data + pos), chunk_len, now_us,
                                            reply, sizeof reply, &reply_len);
        now_us += 1000u;

        size_t req_len = 0;
        (void)lume_wfd_rtsp_build_next_request(&s, req, sizeof req, &req_len);

        if (sep == NULL) {
            break;
        }
        pos = (size_t)(sep - data) + 1u;
        steps++;
    }

    size_t td_len = 0;
    (void)lume_wfd_rtsp_build_teardown(&s, req, sizeof req, &td_len);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (data == NULL || size == 0) {
        return 0;
    }

    run_rtsp_sequence(data, size, LUME_WFD_PROFILE_1080P);
    run_rtsp_sequence(data, size, LUME_WFD_PROFILE_720P30);

    /* Direct NUL-terminated WFD capability parser checks. */
    size_t cap_len = size < 512u ? size : 512u;
    char buf[513];
    memcpy(buf, data, cap_len);
    buf[cap_len] = '\0';

    LumeWfdVideoFormatSpec spec;
    (void)lume_wfd_parse_video_formats(buf, &spec);

    LumeWfdNegotiatedVideo neg;
    (void)lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_720P30, buf, &neg);
    (void)lume_wfd_validate_negotiated_video(LUME_WFD_PROFILE_1080P, buf, &neg);

    bool lpcm = false;
    (void)lume_wfd_validate_negotiated_audio(buf, &lpcm);

    return 0;
}
