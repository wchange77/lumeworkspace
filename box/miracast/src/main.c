/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_egress.h"
#include "lume_miracast_lifecycle.h"
#include "lume_miracast_mice.h"
#include "lume_miracast_mpegts.h"
#include "lume_miracast_netmode.h"
#include "lume_miracast_rtsp.h"
#include "lume_miracast_wfd_caps.h"
#include "miracast_internal.h"
#include "serve.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int parse_u16(const char *s, uint16_t *out) {
    if (!s || s[0] == '\0' || !out) return -EINVAL;
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v == 0ul || v > 65535ul) return -EINVAL;
    *out = (uint16_t)v;
    return 0;
}

static int parse_u32(const char *s, uint32_t *out) {
    if (!s || s[0] == '\0' || !out) return -EINVAL;
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v > UINT32_MAX) return -EINVAL;
    *out = (uint32_t)v;
    return 0;
}

static bool valid_pin_string(const char *pin) {
    return strlen(pin) == 8u && strspn(pin, "0123456789") == 8u;
}

static void print_usage(FILE *out) {
    fprintf(out,
            "Usage (Tier 2 experimental separate-process Miracast / [MS-MICE] adapter):\n"
            "  lume-miracast --self-test\n"
            "  lume-miracast --print-wfd-caps [--profile 720p30|1080p]\n"
            "  lume-miracast --print-mdns-avahi --name NAME [--port 7250] [--rtsp-port 7236] [--pin-required]\n"
            "  lume-miracast --check-netmode-json FILE --transport ms-mice|wfd-p2p\n"
            "  lume-miracast --serve [--listen-address 127.0.0.1] [--listen-port 7250]\n"
            "                [--rtsp-port PORT] [--rtp-port 15550]\n"
            "                [--profile 720p30|1080p] [--pin-required | --pin 8-DIGIT-PIN] [--tile-id N]\n"
            "                [--media-unix PATH] [--lau1-host HOST --lau1-port PORT]\n"
            "                [--audio-unix PATH] [--idle-timeout-ms 30000] [--heartbeat-ms 2000]\n"
            "  lume-miracast --help\n");
}

static int run_self_test(void) {
    char caps720[160], caps1080[160], acaps[128];
    if (lume_wfd_format_video_caps(LUME_WFD_PROFILE_720P30, caps720, sizeof(caps720), NULL) != 0 ||
        lume_wfd_format_video_caps(LUME_WFD_PROFILE_1080P, caps1080, sizeof(caps1080), NULL) != 0 ||
        lume_wfd_format_audio_caps(acaps, sizeof(acaps), NULL) != 0) {
        fprintf(stderr, "self-test: wfd caps format failed\n");
        return 1;
    }

    LumeMiceMessage m;
    memset(&m, 0, sizeof(m));
    m.version = LUME_MICE_VERSION_1;
    m.command = LUME_MICE_CMD_SOURCE_READY;
    m.has_friendly_name = true;
    snprintf(m.friendly_name_utf8, sizeof(m.friendly_name_utf8), "LumeSelfTest");
    m.has_rtsp_port = true;
    m.rtsp_port = LUME_WFD_RTSP_DEFAULT_PORT;

    uint8_t wire[256];
    size_t wlen = 0u;
    LumeMiceMessage parsed;
    if (lume_mice_build_message(&m, wire, sizeof(wire), &wlen) != 0 ||
        lume_mice_parse_message(wire, wlen, &parsed) != 0 ||
        strcmp(parsed.friendly_name_utf8, "LumeSelfTest") != 0 ||
        parsed.rtsp_port != LUME_WFD_RTSP_DEFAULT_PORT) {
        fprintf(stderr, "self-test: [MS-MICE] roundtrip failed\n");
        return 1;
    }

    LumeMiracastLifecycle lc;
    uint64_t t0 = lume_mc_mono_ms();
    char hb[256];
    if (lume_miracast_lifecycle_init(&lc, 30000u, 2000u, t0) != 0 ||
        lume_miracast_lifecycle_mark_ready(&lc, t0) != 0 ||
        lume_miracast_build_heartbeat(&lc, t0, 8u, 6u, hb, sizeof(hb), NULL) != 0) {
        fprintf(stderr, "self-test: lifecycle heartbeat failed\n");
        return 1;
    }

    printf("{\"ok\":true,\"adapter\":\"miracast\",\"wfd_720p30\":\"%s\",\"wfd_1080p\":\"%s\"}\n",
           caps720, caps1080);
    return 0;
}

static int cmd_check_netmode(const char *path, const char *transport_str) {
    if (!path || !transport_str) {
        fprintf(stderr, "lume-miracast: --check-netmode-json requires FILE and --transport\n");
        return 2;
    }
    LumeMiracastTransportMode tm;
    if (strcmp(transport_str, "ms-mice") == 0) {
        tm = LUME_MIRACAST_TRANSPORT_MS_MICE_LAN;
    } else if (strcmp(transport_str, "wfd-p2p") == 0) {
        tm = LUME_MIRACAST_TRANSPORT_WFD_P2P;
    } else {
        fprintf(stderr, "lume-miracast: invalid --transport %s\n", transport_str);
        return 2;
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "lume-miracast: failed to open %s: %s\n", path, strerror(errno));
        return 1;
    }
    char buf[16384];
    size_t n = fread(buf, 1u, sizeof(buf) - 1u, f);
    fclose(f);
    buf[n] = '\0';

    LumeNetModeStatus st;
    int rc = lume_netmode_parse_status_json(buf, n, &st);
    if (rc != 0) {
        fprintf(stderr, "lume-miracast: invalid netmode Status JSON (%d)\n", rc);
        return 1;
    }
    LumeNetModeDecision dec;
    rc = lume_netmode_evaluate_transport(&st, tm, &dec);
    printf("{\"allowed\":%s,\"err_code\":%d,\"iface\":\"%s\",\"reason\":\"%s\"}\n",
           dec.allowed ? "true" : "false", dec.err_code, dec.selected_iface, dec.reason);
    return (rc == 0 && dec.allowed) ? 0 : 1;
}

int main(int argc, char **argv) {
    bool do_self_test = false;
    bool do_print_caps = false;
    bool do_print_mdns = false;
    bool do_serve = false;
    bool pin_required_flag = false;
    char configured_pin[9];
    memset(configured_pin, 0, sizeof(configured_pin));

    const char *name = "LumeWorkspace-Box";
    const char *listen_address = "127.0.0.1";
    bool limit_rtsp_port = false;
    const char *netmode_file = NULL;
    const char *transport_str = NULL;
    LumeWfdVideoProfile profile = LUME_WFD_PROFILE_720P30;
    uint16_t mice_port = LUME_MICE_DEFAULT_PORT;
    uint16_t rtsp_port = LUME_WFD_RTSP_DEFAULT_PORT;
    uint16_t rtp_port = LUME_WFD_RTP_DEFAULT_PORT;
    uint32_t tile_id = 1u;
    const char *media_unix = NULL;
    const char *lau1_host = NULL;
    uint16_t lau1_port = 0u;
    const char *audio_unix = NULL;
    uint32_t idle_timeout_ms = LUME_MIRACAST_DEFAULT_IDLE_MS;
    uint32_t heartbeat_ms = LUME_MIRACAST_DEFAULT_HEARTBEAT_MS;

    int exit_code = 0;

    if (argc <= 1) {
        print_usage(stderr);
        exit_code = 2;
        goto cleanup;
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(stdout);
            exit_code = 0;
            goto cleanup;
        } else if (strcmp(argv[i], "--self-test") == 0) {
            do_self_test = true;
        } else if (strcmp(argv[i], "--print-wfd-caps") == 0) {
            do_print_caps = true;
        } else if (strcmp(argv[i], "--print-mdns-avahi") == 0) {
            do_print_mdns = true;
        } else if (strcmp(argv[i], "--serve") == 0) {
            do_serve = true;
        } else if (strcmp(argv[i], "--pin-required") == 0) {
            pin_required_flag = true;
        } else if (strcmp(argv[i], "--pin") == 0 && i + 1 < argc) {
            char *pin_arg = argv[++i];
            if (!valid_pin_string(pin_arg)) {
                fprintf(stderr, "lume-miracast: --pin must be exactly 8 ASCII digits\n");
                exit_code = 2;
                goto cleanup;
            }
            memcpy(configured_pin, pin_arg, sizeof(configured_pin));
            lume_mc_secure_zero(pin_arg, 8u);
            pin_required_flag = true;
        } else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            name = argv[++i];
        } else if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
            const char *p = argv[++i];
            if (strcmp(p, "720p30") == 0) {
                profile = LUME_WFD_PROFILE_720P30;
            } else if (strcmp(p, "1080p") == 0) {
                profile = LUME_WFD_PROFILE_1080P;
            } else {
                fprintf(stderr, "lume-miracast: unsupported --profile %s\n", p);
                exit_code = 2;
                goto cleanup;
            }
        } else if ((strcmp(argv[i], "--port") == 0 || strcmp(argv[i], "--listen-port") == 0) &&
                   i + 1 < argc) {
            if (parse_u16(argv[++i], &mice_port) != 0) {
                fprintf(stderr, "lume-miracast: invalid port\n");
                exit_code = 2;
                goto cleanup;
            }
        } else if (strcmp(argv[i], "--listen-address") == 0 && i + 1 < argc) {
            listen_address = argv[++i];
        } else if (strcmp(argv[i], "--rtsp-port") == 0 && i + 1 < argc) {
            limit_rtsp_port = true;
            if (parse_u16(argv[++i], &rtsp_port) != 0) {
                fprintf(stderr, "lume-miracast: invalid --rtsp-port\n");
                exit_code = 2;
                goto cleanup;
            }
        } else if (strcmp(argv[i], "--rtp-port") == 0 && i + 1 < argc) {
            if (parse_u16(argv[++i], &rtp_port) != 0) {
                fprintf(stderr, "lume-miracast: invalid --rtp-port\n");
                exit_code = 2;
                goto cleanup;
            }
        } else if (strcmp(argv[i], "--tile-id") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &tile_id) != 0 || tile_id == 0u) {
                fprintf(stderr, "lume-miracast: --tile-id must be > 0\n");
                exit_code = 2;
                goto cleanup;
            }
        } else if (strcmp(argv[i], "--media-unix") == 0 && i + 1 < argc) {
            media_unix = argv[++i];
        } else if (strcmp(argv[i], "--lau1-host") == 0 && i + 1 < argc) {
            lau1_host = argv[++i];
        } else if (strcmp(argv[i], "--lau1-port") == 0 && i + 1 < argc) {
            if (parse_u16(argv[++i], &lau1_port) != 0) {
                fprintf(stderr, "lume-miracast: invalid --lau1-port\n");
                exit_code = 2;
                goto cleanup;
            }
        } else if (strcmp(argv[i], "--audio-unix") == 0 && i + 1 < argc) {
            audio_unix = argv[++i];
        } else if (strcmp(argv[i], "--idle-timeout-ms") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &idle_timeout_ms) != 0) {
                fprintf(stderr, "lume-miracast: invalid --idle-timeout-ms\n");
                exit_code = 2;
                goto cleanup;
            }
        } else if (strcmp(argv[i], "--heartbeat-ms") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &heartbeat_ms) != 0) {
                fprintf(stderr, "lume-miracast: invalid --heartbeat-ms\n");
                exit_code = 2;
                goto cleanup;
            }
        } else if (strcmp(argv[i], "--check-netmode-json") == 0 && i + 1 < argc) {
            netmode_file = argv[++i];
        } else if (strcmp(argv[i], "--transport") == 0 && i + 1 < argc) {
            transport_str = argv[++i];
        } else {
            fprintf(stderr, "lume-miracast: unknown or incomplete argument: %s\n", argv[i]);
            print_usage(stderr);
            exit_code = 2;
            goto cleanup;
        }
    }

    if ((lau1_host != NULL) != (lau1_port != 0u)) {
        fprintf(stderr, "lume-miracast: --lau1-host and --lau1-port must be specified together\n");
        exit_code = 2;
        goto cleanup;
    }

    if (do_self_test) {
        exit_code = run_self_test();
        goto cleanup;
    }
    if (do_print_caps) {
        char vcaps[160], acaps[128];
        if (lume_wfd_format_video_caps(profile, vcaps, sizeof(vcaps), NULL) != 0 ||
            lume_wfd_format_audio_caps(acaps, sizeof(acaps), NULL) != 0) {
            exit_code = 1;
            goto cleanup;
        }
        printf("wfd_video_formats: %s\nwfd_audio_codecs: %s\n", vcaps, acaps);
        exit_code = 0;
        goto cleanup;
    }
    if (do_print_mdns) {
        LumeMiceMdnsDescriptor d;
        memset(&d, 0, sizeof(d));
        snprintf(d.instance_name, sizeof(d.instance_name), "%s", name);
        snprintf(d.container_id, sizeof(d.container_id),
                 "{00000000-0000-4000-8000-000000000001}");
        d.mice_port = mice_port;
        d.rtsp_port = rtsp_port;
        d.pin_required = pin_required_flag;
        char xml[2048];
        size_t xlen = 0u;
        if (lume_mice_mdns_render_avahi_xml(&d, xml, sizeof(xml), &xlen) != 0) {
            fprintf(stderr, "lume-miracast: failed to render Avahi service XML\n");
            exit_code = 1;
            goto cleanup;
        }
        fwrite(xml, 1u, xlen, stdout);
        exit_code = 0;
        goto cleanup;
    }
    if (netmode_file) {
        exit_code = cmd_check_netmode(netmode_file, transport_str);
        goto cleanup;
    }
    if (do_serve) {
        LumeMiracastServeConfig scfg;
        scfg.listen_address = listen_address;
        scfg.mice_port = mice_port;
        scfg.rtsp_port = limit_rtsp_port ? rtsp_port : 0u;
        scfg.rtp_port = rtp_port;
        scfg.tile_id = tile_id;
        scfg.profile = profile;
        scfg.idle_timeout_ms = idle_timeout_ms;
        scfg.heartbeat_ms = heartbeat_ms;
        scfg.pin_required = pin_required_flag;
        scfg.configured_pin = (configured_pin[0] != '\0') ? configured_pin : NULL;
        scfg.media_unix = media_unix;
        scfg.lau1_host = lau1_host;
        scfg.lau1_port = lau1_port;
        scfg.audio_unix = audio_unix;
        exit_code = lume_miracast_serve(&scfg);
        goto cleanup;
    }

    print_usage(stderr);
    exit_code = 2;

cleanup:
    lume_mc_secure_zero(configured_pin, sizeof(configured_pin));
    return exit_code;
}
