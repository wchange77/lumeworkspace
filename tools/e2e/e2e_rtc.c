/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Headless E2E RTC process: links real rtc/ local_media_transport, cpu_shm
 * decode_ingress, 1-GOP shadow buffer, pixel/sec tile_scheduler, tile_fence,
 * and frame_pool. Driven via line-oriented stdin commands; emits NDJSON replies.
 */

#define _POSIX_C_SOURCE 200809L

#include "lume_decode_ingress.h"
#include "lume_frame_ingress.h"
#include "lume_gop_shadow.h"
#include "lume_local_media_transport.h"
#include "lume_rtc_android.h"
#include "lume_rtc_wire.h"
#include "lume_tile_fence.h"
#include "lume_tile_scheduler.h"

#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define MAX_E2E_TILES 12u
#define MAX_HELD_TOKENS 8u

typedef struct TileSlot {
    bool in_use;
    uint32_t tile_id;
    LumeRtcTile* tile;
    LumeLocalMediaReceiver* rx;
    char sock_path[256];
    LumeFrameToken held[MAX_HELD_TOKENS];
    size_t held_count;
    atomic_uint fence_releases;
} TileSlot;

static TileSlot g_slots[MAX_E2E_TILES];
static LumeTileScheduler* g_sched = NULL;

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static void sleep_us(uint64_t us) {
    struct timespec ts = {(time_t)(us / 1000000ull), (long)(us % 1000000ull) * 1000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static void on_fence_release(void* ctx, uint32_t tile_id) {
    (void)tile_id;
    TileSlot* sl = (TileSlot*)ctx;
    if (sl != NULL) {
        atomic_fetch_add_explicit(&sl->fence_releases, 1u, memory_order_acq_rel);
    }
}

static TileSlot* find_slot(uint32_t tile_id) {
    for (size_t i = 0; i < MAX_E2E_TILES; ++i) {
        if (g_slots[i].in_use && g_slots[i].tile_id == tile_id) {
            return &g_slots[i];
        }
    }
    return NULL;
}

static TileSlot* alloc_slot(void) {
    for (size_t i = 0; i < MAX_E2E_TILES; ++i) {
        if (!g_slots[i].in_use) {
            return &g_slots[i];
        }
    }
    return NULL;
}

static bool parse_codec(const char* s, uint32_t* out) {
    if (strcmp(s, "h264") == 0) {
        *out = LUME_CODEC_H264;
        return true;
    }
    if (strcmp(s, "h265") == 0) {
        *out = LUME_CODEC_H265;
        return true;
    }
    return false;
}

static bool parse_vis(const char* s, LumeTileVisibility* out) {
    if (strcmp(s, "focus") == 0) {
        *out = LUME_TILE_FOCUS;
        return true;
    }
    if (strcmp(s, "peripheral") == 0) {
        *out = LUME_TILE_PERIPHERAL;
        return true;
    }
    if (strcmp(s, "hidden") == 0) {
        *out = LUME_TILE_HIDDEN;
        return true;
    }
    return false;
}

static void cleanup_all(void) {
    for (size_t i = 0; i < MAX_E2E_TILES; ++i) {
        TileSlot* sl = &g_slots[i];
        if (!sl->in_use) {
            continue;
        }
        if (sl->tile != NULL) {
            for (size_t j = 0; j < sl->held_count; ++j) {
                (void)lume_rtc_tile_release_frame(sl->tile, sl->held[j]);
            }
            sl->held_count = 0;
            lume_rtc_tile_mark_bus_evicted(sl->tile);
            int drc = lume_rtc_tile_destroy_fenced(sl->tile);
            if (drc != 0) {
                fprintf(stderr, "lume-e2e-rtc: cleanup destroy tile %" PRIu32 " returned rc=%d\n",
                        sl->tile_id, drc);
            }
            sl->tile = NULL;
        }
        if (sl->rx != NULL) {
            lume_local_media_receiver_destroy(sl->rx);
            sl->rx = NULL;
        }
        if (sl->sock_path[0] != '\0') {
            (void)unlink(sl->sock_path);
            sl->sock_path[0] = '\0';
        }
        sl->in_use = false;
    }
    if (g_sched != NULL) {
        int src = lume_tile_scheduler_destroy(g_sched);
        if (src != 0) {
            fprintf(stderr, "lume-e2e-rtc: cleanup scheduler destroy returned rc=%d\n", src);
        }
        g_sched = NULL;
    }
}

static void cmd_create(char* args) {
    uint32_t tile_id = 0, w = 0, h = 0;
    int shadow = 0, fwd_hidden = 0, req_fence = 0;
    char codec_s[16] = {0}, vis_s[24] = {0}, sock_path[256] = {0};

    if (sscanf(args, "%" SCNu32 " %15s %" SCNu32 " %" SCNu32 " %23s %d %d %d %255s",
               &tile_id, codec_s, &w, &h, vis_s, &shadow, &fwd_hidden, &req_fence, sock_path) != 9) {
        printf("{\"ok\":false,\"error\":\"bad CREATE args\"}\n");
        return;
    }
    uint32_t codec = 0;
    LumeTileVisibility vis = LUME_TILE_HIDDEN;
    if (!parse_codec(codec_s, &codec) || !parse_vis(vis_s, &vis) || find_slot(tile_id) != NULL) {
        printf("{\"ok\":false,\"error\":\"invalid codec/visibility or duplicate tile_id\"}\n");
        return;
    }
    TileSlot* sl = alloc_slot();
    if (sl == NULL) {
        printf("{\"ok\":false,\"error\":\"max tiles reached\"}\n");
        return;
    }
    memset(sl, 0, sizeof *sl);
    atomic_init(&sl->fence_releases, 0u);
    snprintf(sl->sock_path, sizeof sl->sock_path, "%s", sock_path);
    (void)unlink(sl->sock_path);

    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof rcfg);
    rcfg.socket_path = sl->sock_path;
    rcfg.tile_id = tile_id;
    rcfg.codec = codec;
    rcfg.ring_slots = LUME_LOCAL_MEDIA_MAX_SLOTS;
    rcfg.max_au_bytes = 256u * 1024u;
    rcfg.forward_while_hidden = (fwd_hidden != 0);

    int rc = lume_local_media_receiver_create(&rcfg, &sl->rx);
    if (rc != 0) {
        printf("{\"ok\":false,\"error\":\"receiver_create\",\"rc\":%d}\n", rc);
        return;
    }

    LumeVideoTransport vt;
    memset(&vt, 0, sizeof vt);
    rc = lume_local_media_receiver_as_transport(sl->rx, &vt);
    if (rc != 0) {
        lume_local_media_receiver_destroy(sl->rx);
        sl->rx = NULL;
        printf("{\"ok\":false,\"error\":\"as_transport\",\"rc\":%d}\n", rc);
        return;
    }

    LumeRtcTileConfig tcfg;
    memset(&tcfg, 0, sizeof tcfg);
    tcfg.tile_id = tile_id;
    tcfg.codec = codec;
    tcfg.width = w;
    tcfg.height = h;
    tcfg.initial = vis;
    tcfg.rx_transport = LUME_AU_TRANSPORT_NONE;
    tcfg.backend = "cpu_shm";
    tcfg.enable_gop_shadow = (shadow != 0);
    tcfg.require_bus_evict_fence = (req_fence != 0);
    tcfg.fence_release_cb = on_fence_release;
    tcfg.fence_release_ctx = sl;

    rc = lume_rtc_tile_create_with_transport(&tcfg, &vt, &sl->tile);
    if (rc != 0) {
        lume_local_media_receiver_destroy(sl->rx);
        sl->rx = NULL;
        printf("{\"ok\":false,\"error\":\"tile_create\",\"rc\":%d}\n", rc);
        return;
    }

    rc = lume_tile_scheduler_attach(g_sched, sl->tile);
    if (rc != 0) {
        lume_rtc_tile_mark_bus_evicted(sl->tile);
        (void)lume_rtc_tile_destroy_fenced(sl->tile);
        lume_local_media_receiver_destroy(sl->rx);
        sl->tile = NULL;
        sl->rx = NULL;
        printf("{\"ok\":false,\"error\":\"scheduler_attach\",\"rc\":%d}\n", rc);
        return;
    }

    rc = lume_rtc_tile_start(sl->tile);
    if (rc != 0) {
        lume_rtc_tile_mark_bus_evicted(sl->tile);
        (void)lume_rtc_tile_destroy_fenced(sl->tile);
        lume_local_media_receiver_destroy(sl->rx);
        sl->tile = NULL;
        sl->rx = NULL;
        printf("{\"ok\":false,\"error\":\"tile_start\",\"rc\":%d}\n", rc);
        return;
    }

    sl->in_use = true;
    sl->tile_id = tile_id;
    printf("{\"ok\":true,\"tile_id\":%" PRIu32 ",\"pid\":%d}\n", tile_id, (int)getpid());
}

static bool parse_net_transport(const char* s, LumeAuTransport* out) {
    if (strcmp(s, "tcp") == 0) {
        *out = LUME_AU_TRANSPORT_TCP;
        return true;
    }
    if (strcmp(s, "udp") == 0) {
        *out = LUME_AU_TRANSPORT_UDP;
        return true;
    }
    return false;
}

static void cmd_create_net(char* args) {
    uint32_t tile_id = 0, w = 0, h = 0, port = 0;
    int shadow = 0, req_fence = 0;
    char codec_s[16] = {0}, vis_s[24] = {0}, transport_s[16] = {0}, bind_addr[128] = {0};

    if (sscanf(args, "%" SCNu32 " %15s %" SCNu32 " %" SCNu32 " %23s %d %d %15s %127s %" SCNu32,
               &tile_id, codec_s, &w, &h, vis_s, &shadow, &req_fence, transport_s, bind_addr, &port) != 10) {
        printf("{\"ok\":false,\"error\":\"bad CREATE_NET args\"}\n");
        return;
    }
    uint32_t codec = 0;
    LumeTileVisibility vis = LUME_TILE_HIDDEN;
    LumeAuTransport transport = LUME_AU_TRANSPORT_NONE;
    if (!parse_codec(codec_s, &codec) || !parse_vis(vis_s, &vis) || !parse_net_transport(transport_s, &transport) ||
        port > 65535u || find_slot(tile_id) != NULL) {
        printf("{\"ok\":false,\"error\":\"invalid codec/visibility/transport/port or duplicate tile_id\"}\n");
        return;
    }
    TileSlot* sl = alloc_slot();
    if (sl == NULL) {
        printf("{\"ok\":false,\"error\":\"max tiles reached\"}\n");
        return;
    }
    memset(sl, 0, sizeof *sl);
    atomic_init(&sl->fence_releases, 0u);

    LumeRtcTileConfig tcfg;
    memset(&tcfg, 0, sizeof tcfg);
    tcfg.tile_id = tile_id;
    tcfg.codec = codec;
    tcfg.width = w;
    tcfg.height = h;
    tcfg.initial = vis;
    tcfg.rx_transport = transport;
    tcfg.rx_bind_addr = bind_addr;
    tcfg.rx_port = (uint16_t)port;
    tcfg.backend = "cpu_shm";
    tcfg.enable_gop_shadow = (shadow != 0);
    tcfg.require_bus_evict_fence = (req_fence != 0);
    tcfg.fence_release_cb = on_fence_release;
    tcfg.fence_release_ctx = sl;

    int rc = lume_rtc_tile_create(&tcfg, &sl->tile);
    if (rc != 0) {
        printf("{\"ok\":false,\"error\":\"tile_create\",\"rc\":%d}\n", rc);
        return;
    }

    rc = lume_tile_scheduler_attach(g_sched, sl->tile);
    if (rc != 0) {
        lume_rtc_tile_mark_bus_evicted(sl->tile);
        (void)lume_rtc_tile_destroy_fenced(sl->tile);
        sl->tile = NULL;
        printf("{\"ok\":false,\"error\":\"scheduler_attach\",\"rc\":%d}\n", rc);
        return;
    }

    rc = lume_rtc_tile_start(sl->tile);
    if (rc != 0) {
        lume_rtc_tile_mark_bus_evicted(sl->tile);
        (void)lume_rtc_tile_destroy_fenced(sl->tile);
        sl->tile = NULL;
        printf("{\"ok\":false,\"error\":\"tile_start\",\"rc\":%d}\n", rc);
        return;
    }

    LumeRtcTileStats tst;
    lume_rtc_tile_get_stats(sl->tile, &tst);
    sl->in_use = true;
    sl->tile_id = tile_id;
    printf("{\"ok\":true,\"tile_id\":%" PRIu32 ",\"rx_port\":%" PRIu32 ",\"transport\":\"%s\",\"pid\":%d}\n",
           tile_id, tst.rx_port, transport_s, (int)getpid());
}

static void cmd_visibility(char* args) {
    uint32_t tile_id = 0;
    char vis_s[24] = {0};
    if (sscanf(args, "%" SCNu32 " %23s", &tile_id, vis_s) != 2) {
        printf("{\"ok\":false,\"error\":\"bad VISIBILITY args\"}\n");
        return;
    }
    LumeTileVisibility vis = LUME_TILE_HIDDEN;
    TileSlot* sl = find_slot(tile_id);
    if (sl == NULL || sl->tile == NULL || !parse_vis(vis_s, &vis)) {
        printf("{\"ok\":false,\"error\":\"tile not found or bad visibility\"}\n");
        return;
    }
    uint64_t t0 = now_us();
    int rc = lume_tile_scheduler_set_visibility(g_sched, sl->tile, vis);
    uint64_t t1 = now_us();
    printf("{\"ok\":%s,\"rc\":%d,\"t0_us\":%" PRIu64 ",\"t1_us\":%" PRIu64 "}\n",
           rc == 0 ? "true" : "false", rc, t0, t1);
}

static void cmd_consume(char* args) {
    uint32_t tile_id = 0;
    uint32_t timeout_ms = 0;
    if (sscanf(args, "%" SCNu32 " %" SCNu32, &tile_id, &timeout_ms) != 2) {
        printf("{\"ok\":false,\"error\":\"bad CONSUME args\"}\n");
        return;
    }
    TileSlot* sl = find_slot(tile_id);
    if (sl == NULL || sl->tile == NULL) {
        printf("{\"ok\":false,\"error\":\"tile not found\"}\n");
        return;
    }

    uint64_t deadline = now_us() + (uint64_t)timeout_ms * 1000ull;
    LumeFrameDescriptor desc;
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    int got = 0;
    for (;;) {
        got = lume_rtc_tile_consume_latest_ahb(sl->tile, &desc, &tok);
        if (got == 1 || got < 0 || now_us() >= deadline) {
            break;
        }
        sleep_us(500u);
    }
    uint64_t ts = now_us();
    if (got != 1) {
        printf("{\"ok\":true,\"got\":false,\"rc\":%d,\"ts_us\":%" PRIu64 "}\n", got, ts);
        return;
    }

    if (sl->held_count < MAX_HELD_TOKENS) {
        sl->held[sl->held_count++] = tok;
    }

    uint64_t stamped_seq = 0;
    uint32_t magic = 0;
    if (desc.handle_kind == LUME_HANDLE_CPU_SHM && desc.native_handle >= 0) {
        uint8_t* map = mmap(NULL, 64u, PROT_READ, MAP_SHARED, (int)desc.native_handle, 0);
        if (map != MAP_FAILED) {
            memcpy(&stamped_seq, map, sizeof stamped_seq);
            memcpy(&magic, map + sizeof stamped_seq, sizeof magic);
            munmap(map, 64u);
        }
    }

    printf("{\"ok\":true,\"got\":true,\"token\":%" PRIu64 ",\"tile_id\":%" PRIu32
           ",\"frame_seq\":%" PRIu64 ",\"capture_ts_us\":%" PRIu64
           ",\"decode_done_ts_us\":%" PRIu64 ",\"media_pts_us\":%" PRIu64
           ",\"handle_kind\":%u,\"width\":%" PRIu32 ",\"height\":%" PRIu32
           ",\"stamped_seq\":%" PRIu64 ",\"magic\":%" PRIu32 ",\"ts_us\":%" PRIu64 "}\n",
           (uint64_t)tok, desc.tile_id, desc.frame_seq, desc.capture_ts_us,
           desc.decode_done_ts_us, desc.media_pts_us, (unsigned)desc.handle_kind,
           desc.width, desc.height, stamped_seq, magic, ts);
}

static void cmd_release(char* args) {
    uint32_t tile_id = 0;
    uint64_t tok_val = 0;
    if (sscanf(args, "%" SCNu32 " %" SCNu64, &tile_id, &tok_val) != 2) {
        printf("{\"ok\":false,\"error\":\"bad RELEASE args\"}\n");
        return;
    }
    TileSlot* sl = find_slot(tile_id);
    if (sl == NULL || sl->tile == NULL) {
        printf("{\"ok\":false,\"error\":\"tile not found\"}\n");
        return;
    }
    int rc = lume_rtc_tile_release_frame(sl->tile, (LumeFrameToken)tok_val);
    if (rc == 0) {
        for (size_t i = 0; i < sl->held_count; ++i) {
            if (sl->held[i] == (LumeFrameToken)tok_val) {
                sl->held[i] = sl->held[sl->held_count - 1u];
                sl->held_count--;
                break;
            }
        }
    }
    printf("{\"ok\":%s,\"rc\":%d,\"held_count\":%zu}\n",
           rc == 0 ? "true" : "false", rc, sl->held_count);
}

static void cmd_mark_bus_evicted(char* args) {
    uint32_t tile_id = 0;
    if (sscanf(args, "%" SCNu32, &tile_id) != 1) {
        printf("{\"ok\":false,\"error\":\"bad MARK_BUS_EVICTED args\"}\n");
        return;
    }
    TileSlot* sl = find_slot(tile_id);
    if (sl == NULL || sl->tile == NULL) {
        printf("{\"ok\":false,\"error\":\"tile not found\"}\n");
        return;
    }
    lume_rtc_tile_mark_bus_evicted(sl->tile);
    uint32_t mask = lume_rtc_tile_fence_state(sl->tile);
    printf("{\"ok\":true,\"tile_id\":%" PRIu32 ",\"fence_mask\":%" PRIu32 "}\n", tile_id, mask);
}

static void cmd_try_destroy(char* args) {
    uint32_t tile_id = 0;
    if (sscanf(args, "%" SCNu32, &tile_id) != 1) {
        printf("{\"ok\":false,\"error\":\"bad TRY_DESTROY args\"}\n");
        return;
    }
    TileSlot* sl = find_slot(tile_id);
    if (sl == NULL || sl->tile == NULL) {
        printf("{\"ok\":false,\"error\":\"tile not found\"}\n");
        return;
    }
    int rc = lume_rtc_tile_destroy_fenced(sl->tile);
    unsigned rel_count = atomic_load_explicit(&sl->fence_releases, memory_order_acquire);
    if (rc == 0) {
        sl->tile = NULL;
        if (sl->rx != NULL) {
            lume_local_media_receiver_destroy(sl->rx);
            sl->rx = NULL;
        }
        if (sl->sock_path[0] != '\0') {
            (void)unlink(sl->sock_path);
            sl->sock_path[0] = '\0';
        }
        sl->in_use = false;
        printf("{\"ok\":true,\"rc\":0,\"err\":\"OK\",\"destroyed\":true,\"fence_release_count\":%u}\n",
               rel_count);
    } else {
        const char* err_name = (rc == -EBUSY) ? "EBUSY" : (rc == -EALREADY) ? "EALREADY" : "ERR";
        printf("{\"ok\":true,\"rc\":%d,\"err\":\"%s\",\"destroyed\":false,\"fence_release_count\":%u}\n",
               rc, err_name, rel_count);
    }
}

static void cmd_stats(char* args) {
    uint32_t tile_id = 0;
    if (sscanf(args, "%" SCNu32, &tile_id) != 1) {
        printf("{\"ok\":false,\"error\":\"bad STATS args\"}\n");
        return;
    }
    TileSlot* sl = find_slot(tile_id);
    if (sl == NULL || sl->tile == NULL) {
        printf("{\"ok\":false,\"error\":\"tile not found\"}\n");
        return;
    }
    LumeRtcTileStats tst;
    lume_rtc_tile_get_stats(sl->tile, &tst);
    LumeAuPacingStats pst;
    lume_rtc_tile_get_pacing_stats(sl->tile, &pst);
    LumeLocalMediaReceiverStats rst;
    memset(&rst, 0, sizeof rst);
    if (sl->rx != NULL) {
        lume_local_media_receiver_get_stats(sl->rx, &rst);
    }
    uint32_t mask = lume_rtc_tile_fence_state(sl->tile);
    unsigned rel_count = atomic_load_explicit(&sl->fence_releases, memory_order_acquire);
    printf("{\"ok\":true,\"tile_id\":%" PRIu32
           ",\"frames_submitted\":%" PRIu64 ",\"ready_p50_us\":%" PRIu64
           ",\"dropped_nonref_budget\":%" PRIu64 ",\"shadow_catchups\":%" PRIu64
           ",\"shadow_catchup_frames\":%" PRIu64 ",\"outstanding\":%" PRIu32
           ",\"aus_decoded\":%" PRIu64 ",\"aus_hidden\":%" PRIu64
           ",\"frames_shown\":%" PRIu64 ",\"rx_connections\":%" PRIu64
           ",\"rx_auth_rejected\":%" PRIu64 ",\"rx_aus_received\":%" PRIu64
           ",\"rx_aus_delivered\":%" PRIu64 ",\"pool_consumed\":%" PRIu32
           ",\"fence_mask\":%" PRIu32 ",\"fence_release_count\":%u"
           ",\"rx_port\":%" PRIu32 ",\"net_packets\":%" PRIu64
           ",\"net_aus_delivered\":%" PRIu64 ",\"net_aus_incomplete\":%" PRIu64
           ",\"net_late_packets\":%" PRIu64 ",\"net_streams\":%" PRIu64
           ",\"net_connections\":%" PRIu64 ",\"net_key_requests_sent\":%" PRIu64
           ",\"net_reordered_aus\":%" PRIu64 ",\"net_expired_gaps\":%" PRIu64 "}\n",
           tile_id, tst.ingress.frames_submitted, tst.ingress.ready_p50_us,
           tst.ingress.dropped_nonref_budget, tst.ingress.shadow_catchups,
           tst.ingress.shadow_catchup_frames, tst.ingress.outstanding,
           tst.ingress.qos.aus_decoded, tst.ingress.qos.aus_hidden,
           tst.ingress.qos.frames_shown, rst.connections_accepted,
           rst.auth_rejected, rst.aus_received, rst.aus_delivered,
           tst.pool.consumed, mask, rel_count,
           tst.rx_port, tst.rx.packets, tst.rx.aus_delivered,
           tst.rx.aus_incomplete, tst.rx.late_packets, tst.rx.streams,
           tst.rx.connections, tst.rx.key_requests_sent,
           pst.reordered_aus, pst.expired_gaps);
}

static void cmd_sched_stats(void) {
    LumeTileSchedulerStats sst;
    lume_tile_scheduler_get_stats(g_sched, &sst);
    printf("{\"ok\":true,\"max_pixels_per_sec\":%" PRIu64
           ",\"focus_pixels_per_sec\":%" PRIu64
           ",\"peripheral_budget_px_s\":%" PRIu64
           ",\"dropped_nonref_budget\":%" PRIu64
           ",\"active_focus\":%" PRIu32
           ",\"active_peripheral\":%" PRIu32
           ",\"active_hidden\":%" PRIu32 "}\n",
           sst.max_pixels_per_sec, sst.focus_pixels_per_sec,
           sst.peripheral_budget_px_s, sst.dropped_nonref_budget,
           sst.active_focus, sst.active_peripheral, sst.active_hidden);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (lume_tile_scheduler_create(&g_sched) != 0 || g_sched == NULL) {
        fprintf(stderr, "lume-e2e-rtc: failed to create tile scheduler\n");
        return 1;
    }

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
        if (strncmp(line, "CREATE ", 7) == 0) {
            cmd_create(line + 7);
        } else if (strncmp(line, "CREATE_NET ", 11) == 0) {
            cmd_create_net(line + 11);
        } else if (strncmp(line, "VISIBILITY ", 11) == 0) {
            cmd_visibility(line + 11);
        } else if (strncmp(line, "CONSUME ", 8) == 0) {
            cmd_consume(line + 8);
        } else if (strncmp(line, "RELEASE ", 8) == 0) {
            cmd_release(line + 8);
        } else if (strncmp(line, "MARK_BUS_EVICTED ", 17) == 0) {
            cmd_mark_bus_evicted(line + 17);
        } else if (strncmp(line, "TRY_DESTROY ", 12) == 0) {
            cmd_try_destroy(line + 12);
        } else if (strncmp(line, "STATS ", 6) == 0) {
            cmd_stats(line + 6);
        } else if (strcmp(line, "SCHED_STATS") == 0) {
            cmd_sched_stats();
        } else if (strcmp(line, "QUIT") == 0) {
            cleanup_all();
            printf("{\"ok\":true,\"quit\":true}\n");
            return 0;
        } else {
            printf("{\"ok\":false,\"error\":\"unknown command\"}\n");
        }
    }

    cleanup_all();
    return 0;
}
