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
    LumeStreamLifecycle *lc;
} DlnaDaemonCtx;

static int dlna_emit_bus(void *ctx, const char *line, size_t len) {
    DlnaDaemonCtx *d = (DlnaDaemonCtx *)ctx;
    if (!d || d->bus_fd < 0) return 0;
    return lume_stream_bus_send_line(d->bus_fd, line, len);
}

static int dlna_on_start(void *ctx, uint32_t tile_id, const char *url, const char *title) {
    (void)tile_id;
    (void)url;
    (void)title;
    DlnaDaemonCtx *d = (DlnaDaemonCtx *)ctx;
    if (d && d->lc) {
        (void)lume_stream_lifecycle_set_active_tiles(d->lc, 1u, lume_stream_mono_ms());
    }
    return 0;
}

static int dlna_on_stop(void *ctx, uint32_t tile_id) {
    (void)tile_id;
    DlnaDaemonCtx *d = (DlnaDaemonCtx *)ctx;
    if (d && d->lc) {
        (void)lume_stream_lifecycle_set_active_tiles(d->lc, 0u, lume_stream_mono_ms());
    }
    return 0;
}

static void print_usage(void) {
    fprintf(stderr,
            "Usage: lume-dlna-dmr [options]\n"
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
    cfg.url_flags = LUME_URL_FLAG_DENY_METADATA;

    const char *bind_addr = "0.0.0.0";
    const char *bus_unix = NULL;
    uint32_t idle_timeout_ms = LUME_STREAM_IDLE_DEFAULT_MS;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            snprintf(cfg.friendly_name, sizeof(cfg.friendly_name), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--udn") == 0 && i + 1 < argc) {
            snprintf(cfg.udn, sizeof(cfg.udn), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
            bind_addr = argv[++i];
            snprintf(cfg.advertise_host, sizeof(cfg.advertise_host), "%s", bind_addr);
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            unsigned long p = strtoul(argv[++i], NULL, 10);
            if (p == 0ul || p > 65535ul) {
                fprintf(stderr, "lume-dlna-dmr: invalid --port\n");
                return 2;
            }
            cfg.http_port = (uint16_t)p;
        } else if (strcmp(argv[i], "--tile-id") == 0 && i + 1 < argc) {
            unsigned long tid = strtoul(argv[++i], NULL, 10);
            if (tid == 0ul || tid > UINT32_MAX) {
                fprintf(stderr, "lume-dlna-dmr: invalid --tile-id\n");
                return 2;
            }
            cfg.tile_id = (uint32_t)tid;
        } else if (strcmp(argv[i], "--bus-unix") == 0 && i + 1 < argc) {
            bus_unix = argv[++i];
        } else if (strcmp(argv[i], "--idle-timeout-ms") == 0 && i + 1 < argc) {
            unsigned long ms = strtoul(argv[++i], NULL, 10);
            if (ms < LUME_STREAM_IDLE_MIN_MS || ms > LUME_STREAM_IDLE_MAX_MS) {
                fprintf(stderr, "lume-dlna-dmr: --idle-timeout-ms out of Contract 6 bounds\n");
                return 2;
            }
            idle_timeout_ms = (uint32_t)ms;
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
    lume_stream_manifest_init_default(&manifest);
    manifest.idle_timeout_ms = idle_timeout_ms;

    LumeStreamLifecycle lc;
    (void)lume_stream_lifecycle_init(&lc, &manifest, lume_stream_mono_ms());

    DlnaDaemonCtx dctx;
    dctx.bus_fd = -1;
    dctx.lc = &lc;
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
    cbs.start_playback = dlna_on_start;
    cbs.stop_playback = dlna_on_stop;

    LumeDlnaDmr dmr;
    if (lume_dlna_dmr_init(&dmr, &cfg, &cbs) != 0 ||
        lume_dlna_dmr_bind_http(&dmr, bind_addr, cfg.http_port) != 0) {
        fprintf(stderr, "lume-dlna-dmr: failed to bind HTTP on %s:%u\n",
                bind_addr, (unsigned)cfg.http_port);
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
            char line[4096];
            ssize_t n = lume_stream_bus_recv_line(dctx.bus_fd, line, sizeof(line), 0);
            if (n > 0) {
                LumeBusEvent ev;
                if (lume_stream_bus_parse_event(line, (size_t)n, &ev) == 0) {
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

    lume_dlna_dmr_close(&dmr);
    lume_stream_lifecycle_mark_stopped(&lc);
    if (dctx.bus_fd >= 0) {
        close(dctx.bus_fd);
    }
    return 0;
}
