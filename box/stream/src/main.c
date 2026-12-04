/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume-stream: Isolated on-demand Contract 6 streaming ingress adapter daemon.
 * Manages optional MediaMTX gateway subprocess, AirPlay stream.handoff Unix socket,
 * FFmpeg HW demux/pull -> D2 SOCK_SEQPACKET+memfd (or LAU1 TCP) & Contract 5 audio,
 * and emits periodic Contract 6 adapter.heartbeat frames to hub/ TileControlBus.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_stream_audio_egress.h"
#include "lume_stream_discovery.h"
#include "lume_stream_ffmpeg.h"
#include "lume_stream_handoff.h"
#include "lume_stream_lifecycle.h"
#include "lume_stream_mediamtx.h"
#include "lume_stream_url.h"
#include "lume_stream_video_egress.h"
#include "stream_internal.h"

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop_requested = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop_requested = 1;
}

static void print_usage(void) {
    fprintf(stderr,
            "Usage: lume-stream [options]\n"
            "  --manifest PATH           Load Contract 6 adapter-manifest.json\n"
            "  --bus-unix PATH           Connect to hub/ TileControlBus Unix socket\n"
            "  --handoff-unix PATH       Listen for AirPlay stream.handoff NDJSON\n"
            "  --mediamtx-bin PATH       Spawn pinned MediaMTX binary (optional)\n"
            "  --mediamtx-config PATH    MediaMTX YAML config path (generated if --write-mediamtx-yaml)\n"
            "  --write-mediamtx-yaml     Generate MediaMTX YAML to stdout and exit\n"
            "  --idle-timeout-ms MS      Override idle timeout (1000..300000)\n"
            "  --print-heartbeat         Print one Contract 6 adapter.heartbeat JSON and exit\n"
            "  --help                    Show this message\n");
}

typedef struct StreamDaemonCtx {
    LumeStreamLifecycle *lc;
    LumeHandoffReceiver *handoff;
} StreamDaemonCtx;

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

static uint32_t count_active_handoff_tiles(const LumeHandoffReceiver *rx,
                                           const LumeHandoffTileState *pending) {
    uint32_t count = 0u;
    bool seen_pending = false;
    for (size_t i = 0u; i < LUME_HANDOFF_MAX_TILES; i++) {
        if (!rx->tiles[i].in_use) continue;
        if (pending && rx->tiles[i].tile_id == pending->tile_id) {
            seen_pending = true;
            if (pending->playing) count++;
        } else if (rx->tiles[i].playing) {
            count++;
        }
    }
    if (pending && !seen_pending && pending->playing) {
        count++;
    }
    if (count > LUME_STREAM_MAX_TILES) count = LUME_STREAM_MAX_TILES;
    return count;
}

static int handoff_dispatch_cb(void *ctx,
                               LumeHandoffPipelineOp op,
                               const LumeHandoffTileState *st) {
    (void)op;
    StreamDaemonCtx *d = (StreamDaemonCtx *)ctx;
    if (!d || !d->lc || !d->handoff || !st) return 0;
    uint32_t tiles = count_active_handoff_tiles(d->handoff, st);
    (void)lume_stream_lifecycle_set_active_tiles(d->lc, tiles, lume_stream_mono_ms());
    return 0;
}

int main(int argc, char **argv) {
    const char *manifest_path = NULL;
    const char *bus_unix = NULL;
    const char *handoff_unix = NULL;
    const char *mediamtx_bin = NULL;
    const char *mediamtx_cfg_path = NULL;
    bool write_mtx_yaml = false;
    bool print_hb_only = false;
    uint32_t idle_override_ms = 0u;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(argv[i], "--write-mediamtx-yaml") == 0) {
            write_mtx_yaml = true;
        } else if (strcmp(argv[i], "--print-heartbeat") == 0) {
            print_hb_only = true;
        } else if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc) {
            manifest_path = argv[++i];
        } else if (strcmp(argv[i], "--bus-unix") == 0 && i + 1 < argc) {
            bus_unix = argv[++i];
        } else if (strcmp(argv[i], "--handoff-unix") == 0 && i + 1 < argc) {
            handoff_unix = argv[++i];
        } else if (strcmp(argv[i], "--mediamtx-bin") == 0 && i + 1 < argc) {
            mediamtx_bin = argv[++i];
        } else if (strcmp(argv[i], "--mediamtx-config") == 0 && i + 1 < argc) {
            mediamtx_cfg_path = argv[++i];
        } else if (strcmp(argv[i], "--idle-timeout-ms") == 0 && i + 1 < argc) {
            if (!parse_u32_cli(argv[++i], LUME_STREAM_IDLE_MIN_MS, LUME_STREAM_IDLE_MAX_MS,
                               &idle_override_ms)) {
                fprintf(stderr, "lume-stream: --idle-timeout-ms out of Contract 6 bounds\n");
                return 2;
            }
        } else {
            fprintf(stderr, "lume-stream: unknown option '%s'\n", argv[i]);
            print_usage();
            return 2;
        }
    }

    if (write_mtx_yaml) {
        LumeMediaMtxConfig mcfg;
        lume_mediamtx_config_init_default(&mcfg);
        char yaml[4096];
        size_t ylen = 0u;
        if (lume_mediamtx_generate_yaml(&mcfg, yaml, sizeof(yaml), &ylen) != 0) {
            fprintf(stderr, "lume-stream: failed to generate MediaMTX YAML\n");
            return 1;
        }
        fwrite(yaml, 1u, ylen, stdout);
        return 0;
    }

    LumeAdapterManifest manifest;
    if (manifest_path) {
        if (lume_stream_manifest_load_file(manifest_path, &manifest) != 0) {
            fprintf(stderr, "lume-stream: invalid manifest %s\n", manifest_path);
            return 1;
        }
    } else {
        lume_stream_manifest_init_default(&manifest);
    }
    if (idle_override_ms > 0u) {
        manifest.idle_timeout_ms = idle_override_ms;
    }

    LumeStreamLifecycle lc;
    uint64_t now_ms = lume_stream_mono_ms();
    if (lume_stream_lifecycle_init(&lc, &manifest, now_ms) != 0) {
        fprintf(stderr, "lume-stream: failed to initialize lifecycle\n");
        return 1;
    }

    if (print_hb_only) {
        (void)lume_stream_lifecycle_mark_ready(&lc, now_ms);
        uint32_t rss = 0u, fds = 0u;
        (void)lume_stream_sample_resources(&rss, &fds);
        bool emit = false;
        LumeStreamHeartbeat hb;
        (void)lume_stream_lifecycle_tick(&lc, now_ms, rss, fds, &emit, &hb);
        char line[512];
        size_t len = 0u;
        if (lume_stream_format_heartbeat_json(&hb, line, sizeof(line), &len) != 0) return 1;
        printf("%s\n", line);
        return 0;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    int bus_fd = -1;
    if (bus_unix) {
        bus_fd = lume_stream_bus_connect_unix(bus_unix);
        if (bus_fd < 0) {
            fprintf(stderr, "lume-stream: failed to connect bus %s (%d)\n", bus_unix, bus_fd);
            return 1;
        }
    }

    LumeMediaMtxProc mtx;
    memset(&mtx, 0, sizeof(mtx));
    mtx.pid = -1;
    if (mediamtx_bin && mediamtx_cfg_path) {
        int rc = lume_mediamtx_start(&mtx, mediamtx_bin, mediamtx_cfg_path);
        if (rc != 0) {
            fprintf(stderr, "lume-stream: failed to spawn MediaMTX (%d)\n", rc);
            if (bus_fd >= 0) close(bus_fd);
            return 1;
        }
    }

    LumeHandoffReceiver handoff;
    StreamDaemonCtx dctx = { &lc, &handoff };
    lume_handoff_receiver_init(&handoff,
                               LUME_URL_FLAG_DENY_LOOPBACK | LUME_URL_FLAG_DENY_METADATA,
                               handoff_dispatch_cb,
                               &dctx);
    if (handoff_unix) {
        int rc = lume_handoff_receiver_bind(&handoff, handoff_unix);
        if (rc != 0) {
            fprintf(stderr, "lume-stream: failed to bind handoff socket %s (%d)\n", handoff_unix, rc);
            (void)lume_mediamtx_stop(&mtx, 1000u);
            if (bus_fd >= 0) close(bus_fd);
            return 1;
        }
    }

    char *bus_line = (char *)malloc(LUME_STREAM_BUS_LINE_MAX + 2u);
    if (!bus_line) {
        lume_handoff_receiver_close(&handoff);
        (void)lume_mediamtx_stop(&mtx, 1000u);
        if (bus_fd >= 0) close(bus_fd);
        return 1;
    }

    (void)lume_stream_lifecycle_mark_ready(&lc, lume_stream_mono_ms());

    while (lc.state != LUME_ADAPTER_STATE_DRAINING && lc.state != LUME_ADAPTER_STATE_STOPPED) {
        if (g_stop_requested) {
            lume_stream_lifecycle_request_drain(&lc, LUME_STOP_SHUTDOWN_REQUEST);
            break;
        }
        if (handoff.listen_fd >= 0) {
            (void)lume_handoff_receiver_poll_once(&handoff, 100);
        } else {
            lume_stream_sleep_ms(100u);
        }

        if (bus_fd >= 0) {
            for (;;) {
                ssize_t n = lume_stream_bus_recv_line(bus_fd, bus_line,
                                                      LUME_STREAM_BUS_LINE_MAX + 2u, 0);
                if (n == 0) break;
                if (n == -ECONNRESET) {
                    lume_stream_lifecycle_request_drain(&lc, LUME_STOP_SHUTDOWN_REQUEST);
                    break;
                }
                if (n < 0) break;
                LumeBusEvent ev;
                if (lume_stream_bus_parse_event(bus_line, (size_t)n, &ev) == 0 &&
                    ev.type == LUME_BUS_EVENT_SOURCE_EVICT) {
                    LumeHandoffCommand stop_cmd;
                    memset(&stop_cmd, 0, sizeof(stop_cmd));
                    stop_cmd.action = LUME_HANDOFF_ACTION_STOP;
                    stop_cmd.tile_id = ev.tile_id;
                    stop_cmd.epoch = UINT64_MAX;
                    (void)lume_handoff_receiver_apply(&handoff, &stop_cmd, NULL);
                }
            }
        }

        uint32_t rss = 0u, fds = 0u;
        (void)lume_stream_sample_resources(&rss, &fds);
        bool emit = false;
        LumeStreamHeartbeat hb;
        (void)lume_stream_lifecycle_tick(&lc, lume_stream_mono_ms(), rss, fds, &emit, &hb);
        if (emit && bus_fd >= 0) {
            char line[512];
            size_t len = 0u;
            if (lume_stream_format_heartbeat_json(&hb, line, sizeof(line), &len) == 0) {
                (void)lume_stream_bus_send_line(bus_fd, line, len);
            }
        }
    }

    free(bus_line);

    /* Clean zero-residual teardown (draining -> stopped). */
    lume_handoff_receiver_close(&handoff);
    (void)lume_mediamtx_stop(&mtx, 1000u);
    lume_stream_lifecycle_mark_stopped(&lc);

    if (bus_fd >= 0) {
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
            (void)lume_stream_bus_send_line(bus_fd, line, len);
        }
        close(bus_fd);
    }

    return 0;
}
