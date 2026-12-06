/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume-dlna-dmr: Lightweight GPL-3.0-compatible separate-process DLNA DMR receiver.
 * Serves UPnP MediaRenderer:1 description + AVTransport/RenderingControl SOAP,
 * enforces Contract 3 fail-closed consent (protocol:"dlna", auth_strength:"none"),
 * and honors Contract 6 idle timeout / clean teardown.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_stream_dlna.h"
#include "lume_stream_lifecycle.h"
#include "stream_internal.h"

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_dlna_stop = 0;

static void on_dlna_signal(int sig) {
    (void)sig;
    g_dlna_stop = 1;
}

typedef struct DlnaDaemonCtx {
    int bus_fd;
} DlnaDaemonCtx;

static int dlna_emit_bus(void *ctx, const char *line, size_t len) {
    DlnaDaemonCtx *d = (DlnaDaemonCtx *)ctx;
    if (!d || d->bus_fd < 0) return 0;
    return lume_stream_bus_send_line(d->bus_fd, line, len);
}

static bool parse_u32_cli(const char *s, uint32_t min_v, uint32_t max_v, uint32_t *out) {
    if (!s || s[0] < '0' || s[0] > '9') return false;
    errno = 0;
    char *endp = NULL;
    unsigned long v = strtoul(s, &endp, 10);
    if (errno != 0 || !endp || *endp != '\0') return false;
    if (v < (unsigned long)min_v || v > (unsigned long)max_v) return false;
    *out = (uint32_t)v;
    return true;
}

static void print_usage(void) {
    fprintf(stderr,
            "DLNA casting is not enabled in v0.6.0: no media pipeline is attached, so every\n"
            "SetAVTransportURI / Play is answered with UPnP error 501 and nothing is shown.\n"
            "The receiver is not announced on the network (no SSDP socket), but it still\n"
            "serves its UPnP description over HTTP to a control point that knows the address.\n"
            "\n"
            "Usage: lume-dlna-dmr [options]\n"
            "  --manifest PATH           Load Contract 6 adapter-manifest.json\n"
            "  --name NAME               Friendly device name (default: LumeWorkspace Box)\n"
            "  --udn UUID                UPnP UDN (default: uuid:lume-dlna-dmr-0001)\n"
            "  --bind ADDR               HTTP bind address (default: 0.0.0.0)\n"
            "  --port PORT               HTTP SOAP/description port (default: 49152)\n"
            "  --tile-id ID              Target tile_id > 0 (default: 1)\n"
            "  --bus-unix PATH           Connect to hub/ TileControlBus Unix socket\n"
            "  --idle-timeout-ms MS      Contract 6 idle timeout (default: 30000)\n"
            "  --help                    Show this message\n");
}

int main(int argc, char **argv) {
    LumeDlnaDeviceConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.friendly_name, sizeof(cfg.friendly_name), "%s", "LumeWorkspace Box");
    snprintf(cfg.udn, sizeof(cfg.udn), "%s", "uuid:lume-dlna-dmr-0001");
    snprintf(cfg.advertise_host, sizeof(cfg.advertise_host), "%s", "127.0.0.1");
    cfg.http_port = 49152u;
    cfg.tile_id = 1u;
    cfg.url_flags = LUME_URL_FLAG_DENY_LOOPBACK | LUME_URL_FLAG_DENY_METADATA;

    const char *manifest_path = NULL;
    const char *bind_addr = "0.0.0.0";
    const char *bus_unix = NULL;
    uint32_t idle_timeout_ms = 0u;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc) {
            manifest_path = argv[++i];
        } else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            snprintf(cfg.friendly_name, sizeof(cfg.friendly_name), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--udn") == 0 && i + 1 < argc) {
            snprintf(cfg.udn, sizeof(cfg.udn), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
            bind_addr = argv[++i];
            snprintf(cfg.advertise_host, sizeof(cfg.advertise_host), "%s", bind_addr);
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            uint32_t p = 0u;
            if (!parse_u32_cli(argv[++i], 1u, 65535u, &p)) {
                fprintf(stderr, "lume-dlna-dmr: invalid --port\n");
                return 2;
            }
            cfg.http_port = (uint16_t)p;
        } else if (strcmp(argv[i], "--tile-id") == 0 && i + 1 < argc) {
            if (!parse_u32_cli(argv[++i], 1u, UINT32_MAX, &cfg.tile_id)) {
                fprintf(stderr, "lume-dlna-dmr: invalid --tile-id\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--bus-unix") == 0 && i + 1 < argc) {
            bus_unix = argv[++i];
        } else if (strcmp(argv[i], "--idle-timeout-ms") == 0 && i + 1 < argc) {
            if (!parse_u32_cli(argv[++i], LUME_STREAM_IDLE_MIN_MS, LUME_STREAM_IDLE_MAX_MS,
                               &idle_timeout_ms)) {
                fprintf(stderr, "lume-dlna-dmr: --idle-timeout-ms out of Contract 6 bounds\n");
                return 2;
            }
        } else {
            fprintf(stderr, "lume-dlna-dmr: unknown option '%s'\n", argv[i]);
            print_usage();
            return 2;
        }
    }

    signal(SIGINT, on_dlna_signal);
    signal(SIGTERM, on_dlna_signal);
    signal(SIGPIPE, SIG_IGN);

    LumeAdapterManifest manifest;
    if (manifest_path) {
        if (lume_stream_manifest_load_file(manifest_path, &manifest) != 0) {
            fprintf(stderr, "lume-dlna-dmr: invalid manifest %s\n", manifest_path);
            return 1;
        }
    } else {
        lume_stream_manifest_init_default(&manifest);
    }
    if (idle_timeout_ms > 0u) {
        manifest.idle_timeout_ms = idle_timeout_ms;
    }

    LumeStreamLifecycle lc;
    (void)lume_stream_lifecycle_init(&lc, &manifest, lume_stream_mono_ms());

    DlnaDaemonCtx dctx;
    dctx.bus_fd = -1;
    if (bus_unix) {
        dctx.bus_fd = lume_stream_bus_connect_unix(bus_unix);
        if (dctx.bus_fd < 0) {
            fprintf(stderr, "lume-dlna-dmr: failed to connect bus %s (%d)\n", bus_unix, dctx.bus_fd);
            return 1;
        }
    }

    LumeDlnaCallbacks cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.ctx = &dctx;
    cbs.emit_bus_json = dlna_emit_bus;
    /* v0.6.0: DLNA casting is not enabled. Nothing here can fetch or show the cast URL,
     * so no playback callbacks are registered and the DMR answers SetAVTransportURI / Play
     * with UPnP error 501 before it would ask the user for consent. */
    fprintf(stderr,
            "lume-dlna-dmr: DLNA casting is not enabled in v0.6.0; SetAVTransportURI and Play "
            "are answered with UPnP error 501 and nothing is shown\n");

    LumeDlnaDmr dmr;
    if (lume_dlna_dmr_init(&dmr, &cfg, &cbs) != 0 ||
        lume_dlna_dmr_bind_http(&dmr, bind_addr, cfg.http_port) != 0) {
        fprintf(stderr, "lume-dlna-dmr: failed to bind HTTP on %s:%u\n",
                bind_addr, (unsigned)cfg.http_port);
        if (dctx.bus_fd >= 0) close(dctx.bus_fd);
        return 1;
    }

    char *bus_line = (char *)malloc(LUME_STREAM_BUS_LINE_MAX + 2u);
    if (!bus_line) {
        lume_dlna_dmr_close(&dmr);
        if (dctx.bus_fd >= 0) close(dctx.bus_fd);
        return 1;
    }

    (void)lume_stream_lifecycle_mark_ready(&lc, lume_stream_mono_ms());

    while (lc.state != LUME_ADAPTER_STATE_DRAINING && lc.state != LUME_ADAPTER_STATE_STOPPED) {
        if (g_dlna_stop) {
            lume_stream_lifecycle_request_drain(&lc, LUME_STOP_SHUTDOWN_REQUEST);
            break;
        }
        (void)lume_dlna_dmr_poll_http_once(&dmr, 100);

        if (dctx.bus_fd >= 0) {
            for (;;) {
                ssize_t n = lume_stream_bus_recv_line(dctx.bus_fd, bus_line,
                                                      LUME_STREAM_BUS_LINE_MAX + 2u, 0);
                if (n == 0) break;
                if (n == -ECONNRESET) {
                    /* Fail-closed: bus disconnect revokes DLNA playback immediately. */
                    LumeBusEvent ev;
                    memset(&ev, 0, sizeof(ev));
                    ev.type = LUME_BUS_EVENT_SOURCE_EVICT;
                    ev.tile_id = dmr.cfg.tile_id;
                    ev.evict_reason = LUME_EVICT_REVOKED;
                    (void)lume_dlna_dmr_on_bus_event(&dmr, &ev);
                    lume_stream_lifecycle_request_drain(&lc, LUME_STOP_SHUTDOWN_REQUEST);
                    break;
                }
                if (n < 0) break;
                LumeBusEvent ev;
                if (lume_stream_bus_parse_event(bus_line, (size_t)n, &ev) == 0) {
                    (void)lume_dlna_dmr_on_bus_event(&dmr, &ev);
                }
            }
        }

        uint32_t rss = 0u, fds = 0u;
        (void)lume_stream_sample_resources(&rss, &fds);
        bool emit = false;
        LumeStreamHeartbeat hb;
        (void)lume_stream_lifecycle_tick(&lc, lume_stream_mono_ms(), rss, fds, &emit, &hb);
        if (emit && dctx.bus_fd >= 0) {
            char line[512];
            size_t len = 0u;
            if (lume_stream_format_heartbeat_json(&hb, line, sizeof(line), &len) == 0) {
                (void)lume_stream_bus_send_line(dctx.bus_fd, line, len);
            }
        }
    }

    free(bus_line);
    lume_dlna_dmr_close(&dmr);
    lume_stream_lifecycle_mark_stopped(&lc);

    if (dctx.bus_fd >= 0) {
        uint32_t rss = 0u, fds = 0u;
        (void)lume_stream_sample_resources(&rss, &fds);
        LumeStreamHeartbeat final_hb;
        memset(&final_hb, 0, sizeof(final_hb));
        snprintf(final_hb.adapter, sizeof(final_hb.adapter), "%s", lc.manifest.adapter);
        final_hb.state = LUME_ADAPTER_STATE_STOPPED;
        snprintf(final_hb.auth_strength, sizeof(final_hb.auth_strength), "%s", lc.manifest.auth_strength);
        final_hb.rss_mb = rss;
        final_hb.open_fds = fds;
        final_hb.active_tiles = 0u;
        char line[512];
        size_t len = 0u;
        if (lume_stream_format_heartbeat_json(&final_hb, line, sizeof(line), &len) == 0) {
            (void)lume_stream_bus_send_line(dctx.bus_fd, line, len);
        }
        close(dctx.bus_fd);
    }
    return 0;
}
