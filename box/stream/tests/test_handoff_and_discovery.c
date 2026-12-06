/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_stream_discovery.h"
#include "lume_stream_handoff.h"
#include "stream_internal.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(expr)                                                               \
    do {                                                                          \
        if (!(expr)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            g_failures++;                                                         \
        }                                                                         \
    } while (0)

typedef struct HandoffLog {
    LumeHandoffPipelineOp ops[16];
    double pos[16];
    double rate[16];
    size_t count;
} HandoffLog;

static int on_handoff_dispatch(void *ctx,
                               LumeHandoffPipelineOp op,
                               const LumeHandoffTileState *st) {
    HandoffLog *log = (HandoffLog *)ctx;
    if (log->count < 16u) {
        log->ops[log->count] = op;
        log->pos[log->count] = st->pos_sec;
        log->rate[log->count] = st->rate;
    }
    log->count++;
    return 0;
}

typedef struct HandoffServerArg {
    LumeHandoffReceiver *rx;
    int expected_reqs;
} HandoffServerArg;

static void *handoff_server_thread(void *arg) {
    HandoffServerArg *a = (HandoffServerArg *)arg;
    for (int i = 0; i < a->expected_reqs; i++) {
        (void)lume_handoff_receiver_poll_once(a->rx, 2000);
    }
    return NULL;
}

static void test_airplay_handoff_unix_socket(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || tmp[0] == '\0' || strlen(tmp) > 48u) tmp = "/tmp";
    char sock_path[96];
    snprintf(sock_path, sizeof(sock_path), "%s/lume_ho_%u.sock", tmp, (unsigned)(getpid() & 0xFFFFu));

    HandoffLog log;
    memset(&log, 0, sizeof(log));
    LumeHandoffReceiver rx;
    lume_handoff_receiver_init(&rx, LUME_URL_FLAG_DENY_METADATA, on_handoff_dispatch, &log);
    CHECK(lume_handoff_receiver_bind(&rx, sock_path) == 0);

    HandoffServerArg sarg = { &rx, 6 };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, handoff_server_thread, &sarg) == 0);

    char ack[256];
    /* 1. Valid play command */
    const char *play_msg =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"play\","
        "\"url\":\"https://media.example/video.m3u8?k=1&v=2\",\"pos\":12.5,\"rate\":1.0,\"tile_id\":9001,\"epoch\":2}";
    CHECK(lume_handoff_send_line(sock_path, play_msg, ack, sizeof(ack)) == 0);
    CHECK(strstr(ack, "\"ok\":true") != NULL);

    /* 2. Valid scrub command */
    const char *scrub_msg =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"scrub\","
        "\"pos\":45.0,\"tile_id\":9001,\"epoch\":3}";
    CHECK(lume_handoff_send_line(sock_path, scrub_msg, ack, sizeof(ack)) == 0);
    CHECK(strstr(ack, "\"ok\":true") != NULL);

    /* 3. Valid rate=0 (pause) */
    const char *pause_msg =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"rate\","
        "\"rate\":0.0,\"tile_id\":9001,\"epoch\":4}";
    CHECK(lume_handoff_send_line(sock_path, pause_msg, ack, sizeof(ack)) == 0);
    CHECK(strstr(ack, "\"ok\":true") != NULL);

    /* 4. Stale epoch rejected */
    const char *stale_msg =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"rate\","
        "\"rate\":1.0,\"tile_id\":9001,\"epoch\":1}";
    CHECK(lume_handoff_send_line(sock_path, stale_msg, ack, sizeof(ack)) == 0);
    CHECK(strstr(ack, "\"ok\":false") != NULL);
    CHECK(strstr(ack, "stale_epoch") != NULL);

    /* 5. Invalid file:// URL rejected */
    const char *bad_url_msg =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"play\","
        "\"url\":\"file:///etc/passwd\",\"pos\":0.0,\"rate\":1.0,\"tile_id\":9001,\"epoch\":5}";
    CHECK(lume_handoff_send_line(sock_path, bad_url_msg, ack, sizeof(ack)) == 0);
    CHECK(strstr(ack, "\"ok\":false") != NULL);

    /* 6. Valid stop command */
    const char *stop_msg =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"stop\","
        "\"tile_id\":9001,\"epoch\":6}";
    CHECK(lume_handoff_send_line(sock_path, stop_msg, ack, sizeof(ack)) == 0);
    CHECK(strstr(ack, "\"ok\":true") != NULL);

    pthread_join(th, NULL);
    lume_handoff_receiver_close(&rx);

    CHECK(log.count == 4u);
    CHECK(log.ops[0] == LUME_HANDOFF_OP_START_PULL);
    CHECK(fabs(log.pos[0] - 12.5) < 0.01);
    CHECK(log.ops[1] == LUME_HANDOFF_OP_SEEK_PULL);
    CHECK(fabs(log.pos[1] - 45.0) < 0.01);
    CHECK(log.ops[2] == LUME_HANDOFF_OP_PAUSE);
    CHECK(log.ops[3] == LUME_HANDOFF_OP_STOP);
    CHECK(rx.accepted_cmds == 4u);
    CHECK(rx.rejected_cmds == 2u);

    /* P2 #11: Non-zero rate < 0.25 rejected; failed dispatch does NOT commit tile state. */
    LumeHandoffCommand bad_rate;
    const char *tiny_rate =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"rate\","
        "\"rate\":0.1,\"tile_id\":9001,\"epoch\":7}";
    CHECK(lume_handoff_parse_json(tiny_rate, strlen(tiny_rate), 0u, &bad_rate) == -EINVAL);

    /* Persistent multi-command AF_UNIX client (matches box/airplay airplay_video_url.c):
     * PLAY + SCRUB + RATE + STOP sent back-to-back over ONE socket must all arrive in order! */
    char psock_path[96];
    snprintf(psock_path, sizeof(psock_path), "%s/lume_ho_p_%u.sock", tmp, (unsigned)(getpid() & 0xFFFFu));
    HandoffLog plog;
    memset(&plog, 0, sizeof(plog));
    LumeHandoffReceiver prx;
    lume_handoff_receiver_init(&prx, LUME_URL_FLAG_DENY_LOOPBACK | LUME_URL_FLAG_DENY_METADATA,
                               on_handoff_dispatch, &plog);
    CHECK(lume_handoff_receiver_bind(&prx, psock_path) == 0);

    HandoffServerArg psarg = { &prx, 4 };
    pthread_t pth;
    CHECK(pthread_create(&pth, NULL, handoff_server_thread, &psarg) == 0);

    int pfd = lume_stream_bus_connect_unix(psock_path);
    CHECK(pfd >= 0);
    if (pfd >= 0) {
        const char *batch =
            "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"play\","
            "\"url\":\"http://198.51.100.1:18888/live/cam1/index.m3u8\",\"pos\":0.0,\"rate\":1.0,\"tile_id\":9002,\"epoch\":1}\n"
            "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"scrub\","
            "\"url\":\"\",\"pos\":18.5,\"rate\":1.0,\"tile_id\":9002,\"epoch\":1}\n"
            "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"rate\","
            "\"url\":\"\",\"pos\":18.5,\"rate\":0.0,\"tile_id\":9002,\"epoch\":1}\n"
            "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"stop\","
            "\"url\":\"\",\"pos\":0.0,\"rate\":0.0,\"tile_id\":9002,\"epoch\":1}\n";
        CHECK(lume_stream_write_all(pfd, batch, strlen(batch)) == 0);
        for (int i = 0; i < 4; i++) {
            char pack[256];
            ssize_t an = lume_stream_bus_recv_line(pfd, pack, sizeof(pack), 2000);
            CHECK(an > 0 && strstr(pack, "\"ok\":true") != NULL);
        }
        close(pfd);
    }
    pthread_join(pth, NULL);
    lume_handoff_receiver_close(&prx);

    CHECK(plog.count == 4u);
    CHECK(plog.ops[0] == LUME_HANDOFF_OP_START_PULL);
    CHECK(plog.ops[1] == LUME_HANDOFF_OP_SEEK_PULL);
    CHECK(fabs(plog.pos[1] - 18.5) < 0.01);
    CHECK(plog.ops[2] == LUME_HANDOFF_OP_PAUSE);
    CHECK(plog.ops[3] == LUME_HANDOFF_OP_STOP);
    CHECK(prx.accepted_cmds == 4u && prx.rejected_cmds == 0u);

    /* Fire-and-forget burst + immediate close(fd) BEFORE receiver polls (exact box/airplay teardown):
     * ACK write returns EPIPE, yet receiver MUST drain all 4 queued NDJSON commands from kernel buffer! */
    char fsock_path[96];
    snprintf(fsock_path, sizeof(fsock_path), "%s/lume_ho_f_%u.sock", tmp, (unsigned)(getpid() & 0xFFFFu));
    HandoffLog flog;
    memset(&flog, 0, sizeof(flog));
    LumeHandoffReceiver frx;
    lume_handoff_receiver_init(&frx, LUME_URL_FLAG_DENY_LOOPBACK | LUME_URL_FLAG_DENY_METADATA,
                               on_handoff_dispatch, &flog);
    CHECK(lume_handoff_receiver_bind(&frx, fsock_path) == 0);
    int ffd = lume_stream_bus_connect_unix(fsock_path);
    CHECK(ffd >= 0);
    if (ffd >= 0) {
        const char *fbatch =
            "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"play\","
            "\"url\":\"http://198.51.100.1:18888/live/cam2/index.m3u8\",\"pos\":0.0,\"rate\":1.0,\"tile_id\":9003,\"epoch\":1}\n"
            "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"scrub\","
            "\"url\":\"\",\"pos\":12.5,\"rate\":1.0,\"tile_id\":9003,\"epoch\":1}\n"
            "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"rate\","
            "\"url\":\"\",\"pos\":12.5,\"rate\":0.0,\"tile_id\":9003,\"epoch\":1}\n"
            "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"stop\","
            "\"url\":\"\",\"pos\":0.0,\"rate\":0.0,\"tile_id\":9003,\"epoch\":1}\n";
        CHECK(lume_stream_write_all(ffd, fbatch, strlen(fbatch)) == 0);
        close(ffd); /* Peer closes immediately without reading ACKs! */
    }
    for (int i = 0; i < 4; i++) {
        CHECK(lume_handoff_receiver_poll_once(&frx, 1000) == 1);
    }
    /* Next poll cleanly reaps the closed client fd without error. */
    CHECK(lume_handoff_receiver_poll_once(&frx, 20) == 0);
    lume_handoff_receiver_close(&frx);
    CHECK(flog.count == 4u);
    CHECK(flog.ops[0] == LUME_HANDOFF_OP_START_PULL);
    CHECK(flog.ops[1] == LUME_HANDOFF_OP_SEEK_PULL);
    CHECK(flog.ops[2] == LUME_HANDOFF_OP_PAUSE);
    CHECK(flog.ops[3] == LUME_HANDOFF_OP_STOP);
    CHECK(frx.accepted_cmds == 4u && frx.rejected_cmds == 0u);
}

static int failing_dispatch(void *ctx, LumeHandoffPipelineOp op, const LumeHandoffTileState *st) {
    (void)ctx;
    (void)op;
    (void)st;
    return -EIO;
}

static void test_handoff_atomic_commit_and_avahi_asan(void) {
    /* P2 #11: Failed dispatch_cb must NOT mutate or allocate tile slot. */
    LumeHandoffReceiver rx;
    lume_handoff_receiver_init(&rx, LUME_URL_FLAG_DENY_LOOPBACK | LUME_URL_FLAG_DENY_METADATA,
                               failing_dispatch, NULL);
    LumeHandoffCommand cmd;
    const char *play_msg =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"play\","
        "\"url\":\"https://media.example/v.m3u8\",\"pos\":0.0,\"rate\":1.0,\"tile_id\":42,\"epoch\":1}";
    CHECK(lume_handoff_parse_json(play_msg, strlen(play_msg), rx.url_flags, &cmd) == 0);
    CHECK(lume_handoff_receiver_apply(&rx, &cmd, NULL) == -EIO);
    CHECK(rx.tiles[0].in_use == false);

    /* P1 #2 regression: evicting 10 unrelated tiles must consume 0 slots, and evicting an
     * active tile stops playback while preserving last_epoch (never bricking with UINT64_MAX). */
    HandoffLog elog;
    memset(&elog, 0, sizeof(elog));
    LumeHandoffReceiver erx;
    lume_handoff_receiver_init(&erx, LUME_URL_FLAG_DENY_LOOPBACK | LUME_URL_FLAG_DENY_METADATA,
                               on_handoff_dispatch, &elog);
    for (uint32_t tid = 100u; tid < 110u; tid++) {
        CHECK(lume_handoff_receiver_evict_tile(&erx, tid) == 0);
    }
    for (size_t i = 0u; i < LUME_HANDOFF_MAX_TILES; i++) {
        CHECK(erx.tiles[i].in_use == false);
    }
    CHECK(elog.count == 0u);

    const char *p2 =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"play\","
        "\"url\":\"https://media.example/a.m3u8\",\"pos\":0.0,\"rate\":1.0,\"tile_id\":55,\"epoch\":2}";
    CHECK(lume_handoff_parse_json(p2, strlen(p2), erx.url_flags, &cmd) == 0);
    CHECK(lume_handoff_receiver_apply(&erx, &cmd, NULL) == 0);
    CHECK(erx.tiles[0].playing == true);
    CHECK(erx.tiles[0].last_epoch == 2u);

    CHECK(lume_handoff_receiver_evict_tile(&erx, 55u) == 0);
    CHECK(erx.tiles[0].playing == false);
    CHECK(erx.tiles[0].active_url[0] == '\0');
    CHECK(erx.tiles[0].last_epoch == 2u); /* Preserved, NOT UINT64_MAX! */
    CHECK(elog.count == 2u);
    CHECK(elog.ops[1] == LUME_HANDOFF_OP_STOP);

    /* Stale epoch 1 still rejected, while normal epoch 3 succeeds cleanly after eviction. */
    const char *p1_stale =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"play\","
        "\"url\":\"https://media.example/old.m3u8\",\"pos\":0.0,\"rate\":1.0,\"tile_id\":55,\"epoch\":1}";
    CHECK(lume_handoff_parse_json(p1_stale, strlen(p1_stale), erx.url_flags, &cmd) == 0);
    CHECK(lume_handoff_receiver_apply(&erx, &cmd, NULL) == -ESTALE);

    const char *p3 =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"play\","
        "\"url\":\"https://media.example/b.m3u8\",\"pos\":0.0,\"rate\":1.0,\"tile_id\":55,\"epoch\":3}";
    CHECK(lume_handoff_parse_json(p3, strlen(p3), erx.url_flags, &cmd) == 0);
    CHECK(lume_handoff_receiver_apply(&erx, &cmd, NULL) == 0);
    CHECK(erx.tiles[0].playing == true);
    CHECK(erx.tiles[0].last_epoch == 3u);

    /* P1 #1: ASan non-NUL-terminated exact-size heap buffer in Avahi TXT parser + boundary check. */
    const char *raw_avahi =
        "=;eth0;IPv4;CamA;_rtsp._tcp;local;c.local;198.51.100.30;554;\"notpath=/evil\" \"path=/ok\"\n"
        "=;eth0;IPv4;Loop;_rtsp._tcp;local;l.local;127.0.0.1;554;\"path=/secret\"\n"
        "=;eth0;IPv4;Meta;_http._tcp;local;m.local;169.254.169.254;80;\"path=/latest\"\n"
        "=;eth0;IPv4;NoPath;_rtsp._tcp;local;n.local;198.51.100.31;554;\"foo=bar\"";
    size_t raw_len = strlen(raw_avahi);
    char *exact_heap = (char *)malloc(raw_len); /* Intentionally NOT NUL-terminated for ASan! */
    CHECK(exact_heap != NULL);
    if (exact_heap) {
        memcpy(exact_heap, raw_avahi, raw_len);
        LumeDiscoveredStream items[8];
        size_t count = 0u;
        CHECK(lume_discovery_parse_avahi_parsable(exact_heap, raw_len, items, 8u, &count) == 0);
        /* Loopback (127.0.0.1) and metadata (169.254.169.254) MUST be filtered out! */
        CHECK(count == 2u);
        /* Must match "path=/ok" and NOT "notpath=/evil". */
        CHECK(strcmp(items[0].url, "rtsp://198.51.100.30:554/ok") == 0);
        CHECK(strcmp(items[1].url, "rtsp://198.51.100.31:554") == 0);
        free(exact_heap);
    }

    /* P2 #12: HUD favorites UTF-8 64-codepoint title & oversize ID graceful reallocation. */
    char utf8_fav[1024];
    char cjk30[128];
    cjk30[0] = '\0';
    for (int i = 0; i < 30; i++) {
        strcat(cjk30, "\xE4\xB8\xAD"); /* 30 * 3 = 90 bytes (> 64 bytes, <= 64 code points) */
    }
    snprintf(utf8_fav, sizeof(utf8_fav),
             "[{\"id\":\"id_exceeding_thirty_two_characters_limit_123456\",\"title\":\"%s\","
             "\"url\":\"rtsp://198.51.100.40:554/live\"}]",
             cjk30);
    LumeHudFavorite favs[4];
    size_t fcount = 0u;
    CHECK(lume_hud_parse_favorites_json(utf8_fav, strlen(utf8_fav), favs, 4u, &fcount) == 0);
    CHECK(fcount == 1u);
    CHECK(strcmp(favs[0].id, "fav-1") == 0);
    CHECK(strlen(favs[0].title) == 90u);
}

static void test_hud_favorites_and_discovery_projection(void) {
    /* Exact box/crates/hud/src/favorites.rs schema including duplicate URL, bad scheme,
     * and blank title (must auto-derive title). */
    const char *favs_json =
        "["
        "{\"id\":\"fav-1\",\"title\":\"Studio Cam\",\"url\":\"RTSP://198.51.100.10:8554/cam1\"},"
        "{\"id\":\"fav-2\",\"title\":\"Duplicate URL\",\"url\":\"rtsp://198.51.100.10:8554/cam1\"},"
        "{\"id\":\"fav-3\",\"title\":\"Forbidden File\",\"url\":\"file:///etc/passwd\"},"
        "{\"id\":\"fav-1\",\"title\":\"\",\"url\":\"srt://203.0.113.5:8890/feed\"}"
        "]";

    LumeHudFavorite favs[LUME_HUD_MAX_FAVORITES];
    size_t fav_count = 0u;
    CHECK(lume_hud_parse_favorites_json(favs_json, strlen(favs_json),
                                        favs, LUME_HUD_MAX_FAVORITES, &fav_count) == 0);
    CHECK(fav_count == 2u);
    CHECK(strcmp(favs[0].id, "fav-1") == 0);
    CHECK(strcmp(favs[0].title, "Studio Cam") == 0);
    CHECK(strcmp(favs[0].url, "rtsp://198.51.100.10:8554/cam1") == 0);
    /* Duplicate id "fav-1" must be auto-reassigned to unique id, and empty title auto-derived. */
    CHECK(strcmp(favs[1].id, "fav-1") != 0);
    CHECK(strcmp(favs[1].title, "203.0.113.5:8890/feed") == 0);
    CHECK(strcmp(favs[1].url, "srt://203.0.113.5:8890/feed") == 0);

    /* Enforce MAX_FAVORITES = 32 cap. */
    char big_favs[8192];
    size_t pos = 0u;
    big_favs[pos++] = '[';
    for (int i = 0; i < 40; i++) {
        pos += (size_t)snprintf(big_favs + pos, sizeof(big_favs) - pos,
                                "%s{\"id\":\"f%d\",\"title\":\"Cam %d\",\"url\":\"rtsp://198.51.100.10:8554/c%d\"}",
                                i > 0 ? "," : "", i, i, i);
    }
    big_favs[pos++] = ']';
    big_favs[pos] = '\0';
    size_t capped_count = 0u;
    CHECK(lume_hud_parse_favorites_json(big_favs, pos, favs, LUME_HUD_MAX_FAVORITES, &capped_count) == 0);
    CHECK(capped_count == LUME_HUD_MAX_FAVORITES);

    /* Re-parse 2-item favorites for projection test. */
    CHECK(lume_hud_parse_favorites_json(favs_json, strlen(favs_json),
                                        favs, LUME_HUD_MAX_FAVORITES, &fav_count) == 0);

    /* Parse Avahi parsable output (zero mDNSResponder). */
    const char *avahi_out =
        "+;eth0;IPv4;Ignored;_rtsp._tcp;local\n"
        "=;eth0;IPv4;Lab\\032Camera;_rtsp._tcp;local;cam.local;198.51.100.11;554;\"path=/main\"\n"
        "=;eth0;IPv4;OBS\\032Push;_rtmp._tcp;local;obs.local;198.51.100.12;1935;\"path=/live\"\n";
    LumeDiscoveredStream avahi_items[8];
    size_t avahi_count = 0u;
    CHECK(lume_discovery_parse_avahi_parsable(avahi_out, strlen(avahi_out),
                                              avahi_items, 8u, &avahi_count) == 0);
    CHECK(avahi_count == 2u);
    CHECK(strcmp(avahi_items[0].title, "Lab Camera") == 0);
    CHECK(strcmp(avahi_items[0].url, "rtsp://198.51.100.11:554/main") == 0);
    CHECK(strcmp(avahi_items[1].url, "rtmp://198.51.100.12:1935/live") == 0);

    /* MediaMTX active path matching favorite #0. */
    LumeMediaMtxPath mtx[1];
    memset(mtx, 0, sizeof(mtx));
    snprintf(mtx[0].name, sizeof(mtx[0].name), "cam1");
    snprintf(mtx[0].pull_url, sizeof(mtx[0].pull_url), "rtsp://198.51.100.10:8554/cam1");
    mtx[0].ready = true;

    /* Active DLNA item. */
    LumeDlnaDeviceConfig dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    snprintf(dcfg.friendly_name, sizeof(dcfg.friendly_name), "LumeWorkspace Box");
    snprintf(dcfg.udn, sizeof(dcfg.udn), "uuid:lume-cat-dlna");
    dcfg.tile_id = 4u;
    LumeDlnaDmr dmr;
    CHECK(lume_dlna_dmr_init(&dmr, &dcfg, NULL) == 0);
    snprintf(dmr.current_uri, sizeof(dmr.current_uri), "https://media.example/dlna.mp4");
    snprintf(dmr.current_title, sizeof(dmr.current_title), "Phone Cast");
    dmr.consent_state = LUME_DLNA_CONSENT_ALLOWED;

    LumeStreamCatalog cat;
    CHECK(lume_discovery_build_catalog(favs, fav_count, mtx, 1u, avahi_items, avahi_count, &dmr, &cat) == 0);
    CHECK(cat.favorite_count == 2u);
    CHECK(cat.discovered_count == 4u);
    CHECK(cat.discovered[0].origin == LUME_ORIGIN_MEDIAMTX);
    CHECK(cat.discovered[0].is_favorite == true);
    CHECK(strcmp(cat.discovered[0].favorite_id, "fav-1") == 0);
    CHECK(cat.discovered[3].origin == LUME_ORIGIN_DLNA);
    CHECK(cat.discovered[3].ready == true);

    char out_json[8192];
    size_t out_len = 0u;
    CHECK(lume_discovery_format_catalog_json(&cat, out_json, sizeof(out_json), &out_len) == 0);
    CHECK(strstr(out_json, "\"type\":\"stream.catalog\"") != NULL);
    CHECK(strstr(out_json, "\"origin\":\"mediamtx\"") != NULL);
    CHECK(strstr(out_json, "\"origin\":\"avahi\"") != NULL);
    CHECK(strstr(out_json, "\"origin\":\"dlna\"") != NULL);
    CHECK(strstr(out_json, "\"favorite_id\":\"fav-1\"") != NULL);
}

/* A receiver with no pull pipeline (what lume-stream is in v0.6.0) must refuse every
 * command with an explicit reason and must never record a tile as playing. */
static void test_handoff_without_pipeline_is_not_enabled(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || tmp[0] == '\0' || strlen(tmp) > 48u) tmp = "/tmp";
    char sock_path[96];
    snprintf(sock_path, sizeof(sock_path), "%s/lume_hn_%u.sock", tmp, (unsigned)(getpid() & 0xFFFFu));

    LumeHandoffReceiver rx;
    lume_handoff_receiver_init(&rx, LUME_URL_FLAG_DENY_METADATA, NULL, NULL);
    CHECK(lume_handoff_receiver_bind(&rx, sock_path) == 0);

    HandoffServerArg sarg = { &rx, 2 };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, handoff_server_thread, &sarg) == 0);

    char ack[256];
    const char *play_msg =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"play\","
        "\"url\":\"https://media.example/video.m3u8\",\"pos\":0.0,\"rate\":1.0,\"tile_id\":9002,\"epoch\":1}";
    ack[0] = '\0';
    CHECK(lume_handoff_send_line(sock_path, play_msg, ack, sizeof(ack)) == 0);
    CHECK(strstr(ack, "\"ok\":false") != NULL);
    CHECK(strstr(ack, "\"error_code\":\"not_enabled\"") != NULL);

    const char *stop_msg =
        "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"stop\","
        "\"tile_id\":9002,\"epoch\":2}";
    ack[0] = '\0';
    CHECK(lume_handoff_send_line(sock_path, stop_msg, ack, sizeof(ack)) == 0);
    CHECK(strstr(ack, "\"error_code\":\"not_enabled\"") != NULL);

    pthread_join(th, NULL);
    lume_handoff_receiver_close(&rx);

    CHECK(rx.accepted_cmds == 0u);
    CHECK(rx.rejected_cmds == 2u);
    for (size_t i = 0u; i < LUME_HANDOFF_MAX_TILES; i++) {
        CHECK(!rx.tiles[i].in_use);
    }
}

int main(void) {
    test_airplay_handoff_unix_socket();
    test_handoff_without_pipeline_is_not_enabled();
    test_handoff_atomic_commit_and_avahi_asan();
    test_hud_favorites_and_discovery_projection();
    if (g_failures != 0) {
        fprintf(stderr, "test_handoff_and_discovery: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_handoff_and_discovery: OK\n");
    return 0;
}
