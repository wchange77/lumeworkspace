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

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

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

static void print_usage(FILE *out) {
    fprintf(out,
            "Usage (Tier 2 experimental separate-process Miracast / [MS-MICE] adapter):\n"
            "  lume-miracast --self-test\n"
            "  lume-miracast --print-wfd-caps [--profile 720p30|1080p]\n"
            "  lume-miracast --print-mdns-avahi --name NAME [--port 7250] [--rtsp-port 7236] [--pin-required]\n"
            "  lume-miracast --check-netmode-json FILE --transport ms-mice|wfd-p2p\n"
            "  lume-miracast --serve [--listen-port 7250] [--rtsp-port 7236] [--rtp-port 15550]\n"
            "                [--profile 720p30|1080p] [--pin PIN] [--tile-id N]\n"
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

static int run_serve_loop(uint16_t mice_port,
                          uint32_t idle_timeout_ms,
                          uint32_t heartbeat_ms,
                          bool pin_required) {
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    uint64_t now = lume_mc_mono_ms();
    LumeMiracastLifecycle lc;
    if (lume_miracast_lifecycle_init(&lc, idle_timeout_ms, heartbeat_ms, now) != 0) {
        fprintf(stderr, "lume-miracast: invalid idle_timeout_ms or heartbeat_ms\n");
        return 2;
    }
    lume_miracast_lifecycle_set_auth_strength(
        &lc, pin_required ? LUME_MIRACAST_AUTH_TOKEN : LUME_MIRACAST_AUTH_NONE);

    char hb[512];
    uint32_t rss_mb = 0u, open_fds = 0u;
    lume_miracast_query_proc_metrics(&rss_mb, &open_fds);
    if (lume_miracast_build_heartbeat(&lc, now, rss_mb, open_fds, hb, sizeof(hb), NULL) == 0) {
        printf("%s\n", hb);
        fflush(stdout);
    }

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        fprintf(stderr, "lume-miracast: socket failed: %s\n", strerror(errno));
        return 1;
    }
    int one = 1;
    (void)setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    (void)inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    addr.sin_port = htons(mice_port);
    if (bind(listen_fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listen_fd, 4) != 0) {
        fprintf(stderr, "lume-miracast: bind/listen port %u failed: %s\n",
                (unsigned)mice_port, strerror(errno));
        close(listen_fd);
        return 1;
    }

    now = lume_mc_mono_ms();
    (void)lume_miracast_lifecycle_mark_ready(&lc, now);
    lume_miracast_query_proc_metrics(&rss_mb, &open_fds);
    if (lume_miracast_build_heartbeat(&lc, now, rss_mb, open_fds, hb, sizeof(hb), NULL) == 0) {
        printf("%s\n", hb);
        fflush(stdout);
    }

    while (!g_stop && !lc.exit_requested) {
        struct pollfd pfd;
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 200);
        if (pr > 0 && (pfd.revents & POLLIN) != 0) {
            int cfd = accept(listen_fd, NULL, NULL);
            if (cfd >= 0) {
                /* Fail-closed: read first [MS-MICE] frame, emit Contract 3 source.request,
                 * and close cleanly if no external orchestrator approves. */
                uint8_t buf[LUME_MICE_MAX_MSG_SIZE];
                ssize_t n = recv(cfd, buf, sizeof(buf), 0);
                if (n >= (ssize_t)LUME_MICE_HEADER_SIZE) {
                    LumeMiceMessage msg;
                    if (lume_mice_parse_message(buf, (size_t)n, &msg) == 0 &&
                        msg.command == LUME_MICE_CMD_SOURCE_READY) {
                        char peer_id[136] = "mice-peer";
                        if (msg.has_source_id) {
                            (void)lume_mice_format_peer_id(msg.source_id, msg.source_id_len,
                                                           peer_id, sizeof(peer_id));
                        }
                        const char *label = msg.has_friendly_name ? msg.friendly_name_utf8 : "Miracast Source";
                        char req_json[512];
                        if (lume_miracast_build_source_request(
                                "mice-req-1", peer_id, label,
                                pin_required ? LUME_MIRACAST_AUTH_TOKEN : LUME_MIRACAST_AUTH_NONE,
                                req_json, sizeof(req_json), NULL) == 0) {
                            printf("%s\n", req_json);
                            fflush(stdout);
                        }
                    }
                }
                close(cfd);
            }
        }

        now = lume_mc_mono_ms();
        bool hb_due = false;
        (void)lume_miracast_lifecycle_tick(&lc, now, &hb_due);
        if (hb_due) {
            lume_miracast_query_proc_metrics(&rss_mb, &open_fds);
            if (lume_miracast_build_heartbeat(&lc, now, rss_mb, open_fds, hb, sizeof(hb), NULL) == 0) {
                printf("%s\n", hb);
                fflush(stdout);
            }
        }
    }

    close(listen_fd);
    lume_miracast_lifecycle_begin_drain(&lc);
    lume_miracast_lifecycle_mark_stopped(&lc);
    now = lume_mc_mono_ms();
    lume_miracast_query_proc_metrics(&rss_mb, &open_fds);
    if (lume_miracast_build_heartbeat(&lc, now, rss_mb, open_fds, hb, sizeof(hb), NULL) == 0) {
        printf("%s\n", hb);
        fflush(stdout);
    }
    return 0;
}

int main(int argc, char **argv) {
    bool do_self_test = false;
    bool do_print_caps = false;
    bool do_print_mdns = false;
    bool do_serve = false;
    bool pin_required = false;
    const char *name = "LumeWorkspace-Box";
    const char *netmode_file = NULL;
    const char *transport_str = NULL;
    LumeWfdVideoProfile profile = LUME_WFD_PROFILE_720P30;
    uint16_t mice_port = LUME_MICE_DEFAULT_PORT;
    uint16_t rtsp_port = LUME_WFD_RTSP_DEFAULT_PORT;
    uint32_t idle_timeout_ms = LUME_MIRACAST_DEFAULT_IDLE_MS;
    uint32_t heartbeat_ms = LUME_MIRACAST_DEFAULT_HEARTBEAT_MS;

    if (argc <= 1) {
        print_usage(stderr);
        return 2;
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(argv[i], "--self-test") == 0) {
            do_self_test = true;
        } else if (strcmp(argv[i], "--print-wfd-caps") == 0) {
            do_print_caps = true;
        } else if (strcmp(argv[i], "--print-mdns-avahi") == 0) {
            do_print_mdns = true;
        } else if (strcmp(argv[i], "--serve") == 0) {
            do_serve = true;
        } else if (strcmp(argv[i], "--pin-required") == 0) {
            pin_required = true;
        } else if (strcmp(argv[i], "--pin") == 0 && i + 1 < argc) {
            pin_required = true;
            i++;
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
                return 2;
            }
        } else if ((strcmp(argv[i], "--port") == 0 || strcmp(argv[i], "--listen-port") == 0) &&
                   i + 1 < argc) {
            if (parse_u16(argv[++i], &mice_port) != 0) {
                fprintf(stderr, "lume-miracast: invalid port\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--rtsp-port") == 0 && i + 1 < argc) {
            if (parse_u16(argv[++i], &rtsp_port) != 0) {
                fprintf(stderr, "lume-miracast: invalid --rtsp-port\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--idle-timeout-ms") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &idle_timeout_ms) != 0) {
                fprintf(stderr, "lume-miracast: invalid --idle-timeout-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--heartbeat-ms") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &heartbeat_ms) != 0) {
                fprintf(stderr, "lume-miracast: invalid --heartbeat-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--check-netmode-json") == 0 && i + 1 < argc) {
            netmode_file = argv[++i];
        } else if (strcmp(argv[i], "--transport") == 0 && i + 1 < argc) {
            transport_str = argv[++i];
        } else {
            fprintf(stderr, "lume-miracast: unknown argument: %s\n", argv[i]);
            print_usage(stderr);
            return 2;
        }
    }

    if (do_self_test) {
        return run_self_test();
    }
    if (do_print_caps) {
        char vcaps[160], acaps[128];
        if (lume_wfd_format_video_caps(profile, vcaps, sizeof(vcaps), NULL) != 0 ||
            lume_wfd_format_audio_caps(acaps, sizeof(acaps), NULL) != 0) {
            return 1;
        }
        printf("wfd_video_formats: %s\nwfd_audio_codecs: %s\n", vcaps, acaps);
        return 0;
    }
    if (do_print_mdns) {
        LumeMiceMdnsDescriptor d;
        memset(&d, 0, sizeof(d));
        snprintf(d.instance_name, sizeof(d.instance_name), "%s", name);
        snprintf(d.container_id, sizeof(d.container_id),
                 "{00000000-0000-4000-8000-000000000001}");
        d.mice_port = mice_port;
        d.rtsp_port = rtsp_port;
        d.pin_required = pin_required;
        char xml[2048];
        size_t xlen = 0u;
        if (lume_mice_mdns_render_avahi_xml(&d, xml, sizeof(xml), &xlen) != 0) {
            fprintf(stderr, "lume-miracast: failed to render Avahi service XML\n");
            return 1;
        }
        fwrite(xml, 1u, xlen, stdout);
        return 0;
    }
    if (netmode_file) {
        return cmd_check_netmode(netmode_file, transport_str);
    }
    if (do_serve) {
        return run_serve_loop(mice_port, idle_timeout_ms, heartbeat_ms, pin_required);
    }

    print_usage(stderr);
    return 2;
}
