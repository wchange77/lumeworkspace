/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Headless E2E same-host media sender: links real rtc/ local_media_transport
 * sender (Linux AF_UNIX SOCK_SEQPACKET + sealed memfd + SO_PEERCRED; macOS
 * AF_UNIX SOCK_STREAM + unlinked shm + getpeereid) to send real H.264/H.265
 * Annex-B AUs with decoupled media_pts_us.
 */

#define _POSIX_C_SOURCE 200809L

#include "lume_local_media_transport.h"
#include "lume_rtc_wire.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const uint8_t k_h264_idr[] = {
    0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28,
    0, 0, 1, 0x68, 0xEE,
    0, 0, 1, 0x65, 0x88, 0xAA, 0xBB
};
static const uint8_t k_h264_p[] = {0, 0, 0, 1, 0x41, 0x9A, 0xCC, 0xDD};
static const uint8_t k_h264_nonref[] = {0, 0, 0, 1, 0x01, 0x9A, 0xEE, 0xFF};

static const uint8_t k_h265_idr[] = {
    0, 0, 0, 1, 0x40, 0x01, 0x0C,
    0, 0, 1, 0x42, 0x01, 0x01,
    0, 0, 1, 0x44, 0x01, 0xC1,
    0, 0, 1, 0x26, 0x01, 0xAF, 0x55
};
static const uint8_t k_h265_trail_r[] = {0, 0, 0, 1, 0x02, 0x01, 0xD0, 0x66};
static const uint8_t k_h265_trail_n[] = {0, 0, 0, 1, 0x00, 0x01, 0x80, 0x11};

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    LumeLocalMediaSender* tx = NULL;

    printf("{\"ready\":true,\"pid\":%d}\n", (int)getpid());

    char line[1024];
    while (fgets(line, sizeof line, stdin) != NULL) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0) {
            continue;
        }
        if (strncmp(line, "CONNECT ", 8) == 0) {
            char sock_path[256] = {0}, codec_s[16] = {0};
            uint32_t tile_id = 0;
            if (sscanf(line + 8, "%255s %" SCNu32 " %15s", sock_path, &tile_id, codec_s) != 3) {
                printf("{\"ok\":false,\"error\":\"bad CONNECT args\"}\n");
                continue;
            }
            uint32_t codec = 0;
            if (strcmp(codec_s, "h264") == 0) {
                codec = LUME_CODEC_H264;
            } else if (strcmp(codec_s, "h265") == 0) {
                codec = LUME_CODEC_H265;
            } else {
                printf("{\"ok\":false,\"error\":\"unknown codec\"}\n");
                continue;
            }
            if (tx != NULL) {
                lume_local_media_sender_close(tx);
                tx = NULL;
            }
            LumeLocalMediaSenderConfig cfg;
            memset(&cfg, 0, sizeof cfg);
            cfg.socket_path = sock_path;
            cfg.tile_id = tile_id;
            cfg.codec = codec;
            cfg.ring_slots = LUME_LOCAL_MEDIA_MAX_SLOTS;
            cfg.slot_bytes = 64u * 1024u;
            int rc = lume_local_media_sender_connect(&cfg, &tx);
            printf("{\"ok\":%s,\"rc\":%d}\n", rc == 0 ? "true" : "false", rc);
        } else if (strncmp(line, "SEND ", 5) == 0) {
            char kind[32] = {0};
            uint64_t seq = 0, cap_ts = 0, pts_us = 0;
            if (tx == NULL || sscanf(line + 5, "%31s %" SCNu64 " %" SCNu64 " %" SCNu64,
                                     kind, &seq, &cap_ts, &pts_us) != 4) {
                printf("{\"ok\":false,\"error\":\"not connected or bad SEND args\"}\n");
                continue;
            }
            const uint8_t* au = NULL;
            size_t len = 0;
            uint32_t flags = 0;
            if (strcmp(kind, "h264_idr") == 0) {
                au = k_h264_idr;
                len = sizeof k_h264_idr;
                flags = LUME_LOCAL_MEDIA_FLAG_KEY;
            } else if (strcmp(kind, "h264_p") == 0) {
                au = k_h264_p;
                len = sizeof k_h264_p;
            } else if (strcmp(kind, "h264_nonref") == 0) {
                au = k_h264_nonref;
                len = sizeof k_h264_nonref;
            } else if (strcmp(kind, "h265_idr") == 0) {
                au = k_h265_idr;
                len = sizeof k_h265_idr;
                flags = LUME_LOCAL_MEDIA_FLAG_KEY;
            } else if (strcmp(kind, "h265_trail_r") == 0) {
                au = k_h265_trail_r;
                len = sizeof k_h265_trail_r;
            } else if (strcmp(kind, "h265_trail_n") == 0) {
                au = k_h265_trail_n;
                len = sizeof k_h265_trail_n;
            } else {
                printf("{\"ok\":false,\"error\":\"unknown au kind\"}\n");
                continue;
            }
            if (cap_ts == 0) {
                cap_ts = now_us();
            }
            int rc = lume_local_media_sender_send_au(tx, seq, cap_ts, pts_us, au, len, flags);
            printf("{\"ok\":%s,\"rc\":%d,\"seq\":%" PRIu64 ",\"capture_ts_us\":%" PRIu64 "}\n",
                   rc == 0 ? "true" : "false", rc, seq, cap_ts);
        } else if (strncmp(line, "POLL_IDR ", 9) == 0) {
            int timeout_ms = 0;
            if (tx == NULL || sscanf(line + 9, "%d", &timeout_ms) != 1) {
                printf("{\"ok\":false,\"error\":\"not connected or bad POLL_IDR\"}\n");
                continue;
            }
            LumeLocalMediaKeyRequest kr;
            memset(&kr, 0, sizeof kr);
            int rc = lume_local_media_sender_poll_key_request(tx, &kr, timeout_ms);
            printf("{\"ok\":true,\"rc\":%d,\"tile_id\":%" PRIu32 ",\"reason\":%" PRIu32
                   ",\"attempt\":%" PRIu32 "}\n",
                   rc, kr.tile_id, kr.reason, kr.attempt);
        } else if (strcmp(line, "CLOSE") == 0) {
            if (tx != NULL) {
                lume_local_media_sender_close(tx);
                tx = NULL;
            }
            printf("{\"ok\":true}\n");
        } else if (strcmp(line, "QUIT") == 0) {
            if (tx != NULL) {
                lume_local_media_sender_close(tx);
                tx = NULL;
            }
            printf("{\"ok\":true,\"quit\":true}\n");
            return 0;
        } else {
            printf("{\"ok\":false,\"error\":\"unknown command\"}\n");
        }
    }

    if (tx != NULL) {
        lume_local_media_sender_close(tx);
    }
    return 0;
}
