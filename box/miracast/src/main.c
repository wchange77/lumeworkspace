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
#include <fcntl.h>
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

/* v0.6.0: receiving a Miracast session is not enabled. run_serve_loop() only answers the
 * [MS-MICE] handshake on 127.0.0.1 and prints a source.request; no RTSP session, consent
 * decision or media egress follows, so a real Windows PC can neither reach it nor cast to
 * it. --serve therefore refuses to start. Set this to 1 only together with wiring those. */
#define LUME_MIRACAST_SERVE_ENABLED 0
#define LUME_MIRACAST_EXIT_NOT_ENABLED 3

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static void install_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);

    struct sigaction ign;
    memset(&ign, 0, sizeof(ign));
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    ign.sa_flags = 0;
    (void)sigaction(SIGPIPE, &ign, NULL);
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

static bool valid_pin_string(const char *pin) {
    if (!pin || pin[0] == '\0') return false;
    size_t len = strlen(pin);
    if (len > 64u) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)pin[i];
        if (c < 0x21u || c > 0x7Eu) return false;
    }
    return true;
}

static void print_usage(FILE *out) {
    fprintf(out,
            "Receiving a Miracast session is not enabled in v0.6.0: --serve exits with status 3.\n"
            "The protocol code is exercised by --self-test and the unit tests only.\n"
            "\n"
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

typedef struct {
    uint16_t mice_port;
    uint16_t rtsp_port;
    uint16_t rtp_port;
    uint32_t tile_id;
    LumeWfdVideoProfile profile;
    uint32_t idle_timeout_ms;
    uint32_t heartbeat_ms;
    const char *configured_pin; /* NULL or non-empty validated PIN */
    const char *media_unix;
    const char *lau1_host;
    uint16_t lau1_port;
    const char *audio_unix;
} ServeConfig;

static int run_serve_loop(const ServeConfig *cfg) {
    install_signal_handlers();

    uint64_t now = lume_mc_mono_ms();
    LumeMiracastLifecycle lc;
    if (lume_miracast_lifecycle_init(&lc, cfg->idle_timeout_ms, cfg->heartbeat_ms, now) != 0) {
        fprintf(stderr, "lume-miracast: invalid idle_timeout_ms or heartbeat_ms\n");
        return 2;
    }
    /* Honest baseline auth_strength matches adapter-manifest.json ("none") until a real
     * PIN-verified session is active; never claim "token" before PIN verification succeeds. */
    lume_miracast_lifecycle_set_auth_strength(&lc, LUME_MIRACAST_AUTH_NONE);

    /* Validate optional egress configuration upfront (starts strictly fail-closed). */
    LumeMiracastEgress *egress = NULL;
    bool has_egress = (cfg->media_unix != NULL) ||
                      (cfg->lau1_host != NULL && cfg->lau1_port != 0u) ||
                      (cfg->audio_unix != NULL);
    if (has_egress) {
        LumeMiracastEgressConfig ecfg;
        memset(&ecfg, 0, sizeof(ecfg));
        ecfg.tile_id = cfg->tile_id;
        ecfg.stream_id = 1u;
        ecfg.codec = LUME_WFD_VIDEO_CODEC_H264;
        ecfg.d2_unix_path = cfg->media_unix;
        ecfg.lau1_host = cfg->lau1_host;
        ecfg.lau1_port = cfg->lau1_port;
        ecfg.audio_unix_path = cfg->audio_unix;
        int erc = lume_miracast_egress_open(&ecfg, &egress);
        if (erc != 0) {
            fprintf(stderr, "lume-miracast: failed to open egress (%d)\n", erc);
            return 1;
        }
    }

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
        lume_miracast_egress_close(egress);
        return 1;
    }
    int one = 1;
    (void)setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    int fl = fcntl(listen_fd, F_GETFD);
    if (fl >= 0) {
        (void)fcntl(listen_fd, F_SETFD, fl | FD_CLOEXEC);
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    (void)inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    addr.sin_port = htons(cfg->mice_port);
    if (bind(listen_fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listen_fd, 4) != 0) {
        fprintf(stderr, "lume-miracast: bind/listen port %u failed: %s\n",
                (unsigned)cfg->mice_port, strerror(errno));
        close(listen_fd);
        lume_miracast_egress_close(egress);
        return 1;
    }

    /* Validate RTSP sink initialization with configured profile & RTP port. */
    LumeWfdRtspSession rtsp_template;
    if (lume_wfd_rtsp_init(&rtsp_template, cfg->profile, cfg->rtp_port) != 0) {
        fprintf(stderr, "lume-miracast: invalid RTSP profile or --rtp-port\n");
        close(listen_fd);
        lume_miracast_egress_close(egress);
        return 2;
    }

    now = lume_mc_mono_ms();
    (void)lume_miracast_lifecycle_mark_ready(&lc, now);
    lume_miracast_query_proc_metrics(&rss_mb, &open_fds);
    if (lume_miracast_build_heartbeat(&lc, now, rss_mb, open_fds, hb, sizeof(hb), NULL) == 0) {
        printf("%s\n", hb);
        fflush(stdout);
    }

    uint64_t next_req_seq = 1u;
    const int k_frame_timeout_ms = 500;

    while (!g_stop && !lc.exit_requested) {
        struct pollfd pfd;
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 200);
        if (pr > 0 && (pfd.revents & POLLIN) != 0) {
            int cfd = accept(listen_fd, NULL, NULL);
            if (cfd >= 0) {
                int cfl = fcntl(cfd, F_GETFD);
                if (cfl >= 0) {
                    (void)fcntl(cfd, F_SETFD, cfl | FD_CLOEXEC);
                }

                /* Bounded framed [MS-MICE] handshake: enforces real PIN_CHALLENGE ->
                 * PIN_RESPONSE SHA-256 verification whenever --pin is configured. */
                LumeMiceSessionResult sess;
                int hrc = lume_mice_server_handle_conn(cfd, cfg->configured_pin,
                                                       k_frame_timeout_ms, &sess);
                if (hrc == 0) {
                    char req_id[LUME_MIRACAST_REQ_ID_MAX + 1u];
                    snprintf(req_id, sizeof(req_id), "mice-req-%llu",
                             (unsigned long long)next_req_seq++);

                    /* Honest auth_strength: "token" ONLY if real PIN verification passed! */
                    LumeMiracastAuthStrength auth = sess.pin_verified
                                                        ? LUME_MIRACAST_AUTH_TOKEN
                                                        : LUME_MIRACAST_AUTH_NONE;
                    char req_json[512];
                    if (lume_miracast_build_source_request(
                            req_id, sess.peer_id, sess.friendly_name_utf8,
                            auth, req_json, sizeof(req_json), NULL) == 0) {
                        printf("%s\n", req_json);
                        fflush(stdout);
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
    lume_miracast_egress_close(egress);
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
    bool pin_required_flag = false;
    char configured_pin[65];
    memset(configured_pin, 0, sizeof(configured_pin));

    const char *name = "LumeWorkspace-Box";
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
            const char *pin_arg = argv[++i];
            if (!valid_pin_string(pin_arg)) {
                fprintf(stderr, "lume-miracast: --pin must be 1..64 printable non-space ASCII bytes\n");
                exit_code = 2;
                goto cleanup;
            }
            snprintf(configured_pin, sizeof(configured_pin), "%s", pin_arg);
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
        } else if (strcmp(argv[i], "--rtsp-port") == 0 && i + 1 < argc) {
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
        fprintf(stderr,
                "lume-miracast: receiving is not enabled in v0.6.0; do not install this service\n"
                "  file, it would advertise a display that cannot receive.\n");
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
        if (!LUME_MIRACAST_SERVE_ENABLED) {
            fprintf(stderr,
                    "lume-miracast: receiving a Miracast session is not enabled in v0.6.0.\n"
                    "  --serve would only answer the [MS-MICE] handshake on 127.0.0.1; no RTSP\n"
                    "  session, consent or video follows, so a Windows PC cannot cast to this box.\n");
            exit_code = LUME_MIRACAST_EXIT_NOT_ENABLED;
            goto cleanup;
        }
        if (pin_required_flag && configured_pin[0] == '\0') {
            fprintf(stderr, "lume-miracast: --serve requires --pin <PIN> when PIN auth is requested\n");
            exit_code = 2;
            goto cleanup;
        }
        ServeConfig scfg;
        scfg.mice_port = mice_port;
        scfg.rtsp_port = rtsp_port;
        scfg.rtp_port = rtp_port;
        scfg.tile_id = tile_id;
        scfg.profile = profile;
        scfg.idle_timeout_ms = idle_timeout_ms;
        scfg.heartbeat_ms = heartbeat_ms;
        scfg.configured_pin = (configured_pin[0] != '\0') ? configured_pin : NULL;
        scfg.media_unix = media_unix;
        scfg.lau1_host = lau1_host;
        scfg.lau1_port = lau1_port;
        scfg.audio_unix = audio_unix;
        exit_code = run_serve_loop(&scfg);
        goto cleanup;
    }

    print_usage(stderr);
    exit_code = 2;

cleanup:
    lume_mc_secure_zero(configured_pin, sizeof(configured_pin));
    return exit_code;
}
