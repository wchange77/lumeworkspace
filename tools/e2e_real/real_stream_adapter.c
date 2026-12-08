/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Real box/stream C11 adapter process for live E2E integration:
 *   - Links real liblume_stream.a directly (no mocks).
 *   - Manages real MediaMTX v1.22.1 subprocess + /v3/paths/list HTTP query.
 *   - Spawns real FFmpeg pull subprocesses (RTSP, SRT, HLS/HTTP) -> Annex-B
 *     framer -> D2 SOCK_SEQPACKET+memfd video egress -> real rtc/ AND
 *     48 kHz stereo PCM -> canonical LAF1 AF_UNIX -> real box/audio/.
 *   - Runs real AirPlay stream.handoff persistent AF_UNIX receiver (with full
 *     production DENY_LOOPBACK | DENY_METADATA SSRF enforcement).
 *   - Runs real DLNA DMR HTTP UPnP/SOAP server gated by Contract 3 consent.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_rtc_wire.h"
#include "lume_stream_audio_egress.h"
#include "lume_stream_dlna.h"
#include "lume_stream_ffmpeg.h"
#include "lume_stream_handoff.h"
#include "lume_stream_lifecycle.h"
#include "lume_stream_mediamtx.h"
#include "lume_stream_video_egress.h"
#include "stream_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define MAX_PULLS 4u
#define AUDIO_CHUNK_FRAMES 480u /* 10 ms @ 48 kHz stereo S16LE = 1920 bytes */
#define AUDIO_CHUNK_BYTES (AUDIO_CHUNK_FRAMES * 4u)

typedef struct PullSlot {
    bool in_use;
    uint32_t tile_id;
    LumeStreamVideoCodec codec;
    LumeFfmpegPullProc ff;
    LumeStreamAnnexbFramer framer;
    LumeVideoEgress *video_eg;
    LumeStreamAudioClock audio_clk;
    int laf1_fd;
    atomic_bool stop;
    pthread_t video_th;
    pthread_t audio_th;
    bool video_th_started;
    bool audio_th_started;
    atomic_uint_fast64_t aus_sent;
    atomic_uint_fast64_t keyframes_sent;
    atomic_uint_fast64_t video_bytes;
    atomic_uint_fast64_t audio_packets;
    atomic_uint_fast64_t audio_frames;
    atomic_uint_fast64_t last_audio_pts_us;
} PullSlot;

static LumeMediaMtxProc g_mtx;
static bool g_mtx_init = false;
static PullSlot g_pulls[MAX_PULLS];

/* AirPlay stream.handoff receiver state */
static LumeHandoffReceiver g_handoff;
static bool g_handoff_running = false;
static atomic_bool g_handoff_stop = false;
static pthread_t g_handoff_th;
static pthread_mutex_t g_handoff_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_handoff_ops_count = 0u;
static char g_handoff_ops_seq[256] = {0};
static char g_handoff_last_url[LUME_STREAM_URL_MAX + 1u] = {0};
static uint32_t g_handoff_last_tile = 0u;
static uint64_t g_handoff_last_epoch = 0u;
static double g_handoff_last_pos = 0.0;
static double g_handoff_last_rate = 0.0;

/* DLNA DMR HTTP server state */
static LumeDlnaDmr g_dlna;
static bool g_dlna_running = false;
static atomic_bool g_dlna_stop = false;
static pthread_t g_dlna_th;
static pthread_mutex_t g_dlna_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_dlna_start_count = 0u;
static uint32_t g_dlna_stop_count = 0u;
static char g_dlna_last_bus_json[1024] = {0};
static char g_dlna_started_uri[LUME_STREAM_URL_MAX + 1u] = {0};

static int connect_unix_stream(const char *path) {
    if (!path || path[0] == '\0') return -EINVAL;
    struct sockaddr_un sa;
    if (strlen(path) >= sizeof(sa.sun_path)) return -ENAMETOOLONG;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    lume_stream_set_cloexec(fd);
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&sa, (socklen_t)sizeof(sa)) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    return fd;
}

static void on_pull_au(void *ctx, const uint8_t *au, size_t au_len, bool is_key, uint64_t seq) {
    PullSlot *sl = (PullSlot *)ctx;
    if (!sl || atomic_load(&sl->stop) || !sl->video_eg) return;
    uint64_t ts = lume_stream_mono_us();
    int rc = lume_stream_video_egress_send_au(sl->video_eg, seq, ts, ts, au, au_len, is_key);
    if (rc == 0) {
        atomic_fetch_add(&sl->aus_sent, 1u);
        if (is_key) atomic_fetch_add(&sl->keyframes_sent, 1u);
        atomic_fetch_add(&sl->video_bytes, (uint64_t)au_len);
    }
}

static void *video_pump_thread(void *arg) {
    PullSlot *sl = (PullSlot *)arg;
    uint8_t buf[16384];
    while (!atomic_load(&sl->stop)) {
        struct pollfd pfd = { sl->ff.video_fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 50);
        if (pr <= 0) continue;
        ssize_t n = read(sl->ff.video_fd, buf, sizeof(buf));
        if (n > 0) {
            (void)lume_stream_annexb_framer_feed(&sl->framer, buf, (size_t)n, on_pull_au, sl);
        } else if (n == 0) {
            break;
        } else if (errno != EINTR && errno != EAGAIN) {
            break;
        }
    }
    (void)lume_stream_annexb_framer_flush(&sl->framer, on_pull_au, sl);
    return NULL;
}

static void *audio_pump_thread(void *arg) {
    PullSlot *sl = (PullSlot *)arg;
    uint8_t chunk[AUDIO_CHUNK_BYTES];
    size_t filled = 0u;
    while (!atomic_load(&sl->stop)) {
        struct pollfd pfd = { sl->ff.audio_fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 50);
        if (pr <= 0) continue;
        ssize_t n = read(sl->ff.audio_fd, chunk + filled, sizeof(chunk) - filled);
        if (n > 0) {
            filled += (size_t)n;
            if (filled == sizeof(chunk)) {
                uint64_t now_us = lume_stream_mono_us();
                uint64_t pts = lume_stream_audio_clock_next_pts_us(
                    &sl->audio_clk, now_us, AUDIO_CHUNK_FRAMES);
                LumeAudioFrame frame;
                if (lume_stream_audio_build_frame(sl->tile_id, LUME_AUDIO_CODEC_PCM_S16, pts,
                                                  chunk, sizeof(chunk), AUDIO_CHUNK_FRAMES,
                                                  &frame) == 0 &&
                    sl->laf1_fd >= 0) {
                    if (lume_stream_audio_send_laf1(sl->laf1_fd, &frame) == 0) {
                        atomic_fetch_add(&sl->audio_packets, 1u);
                        atomic_fetch_add(&sl->audio_frames, AUDIO_CHUNK_FRAMES);
                        atomic_store(&sl->last_audio_pts_us, pts);
                    }
                }
                filled = 0u;
            }
        } else if (n == 0) {
            break;
        } else if (errno != EINTR && errno != EAGAIN) {
            break;
        }
    }
    return NULL;
}

static PullSlot *find_pull(uint32_t tile_id) {
    for (size_t i = 0u; i < MAX_PULLS; i++) {
        if (g_pulls[i].in_use && g_pulls[i].tile_id == tile_id) {
            return &g_pulls[i];
        }
    }
    return NULL;
}

static void stop_pull_slot(PullSlot *sl) {
    if (!sl || !sl->in_use) return;
    atomic_store(&sl->stop, true);
    /* Terminate ffmpeg first so video/audio pipes hit EOF cleanly. */
    (void)lume_ffmpeg_pull_stop(&sl->ff, 1000u);
    if (sl->video_th_started) {
        pthread_join(sl->video_th, NULL);
        sl->video_th_started = false;
    }
    if (sl->audio_th_started) {
        pthread_join(sl->audio_th, NULL);
        sl->audio_th_started = false;
    }
    lume_stream_annexb_framer_destroy(&sl->framer);
    if (sl->video_eg) {
        lume_stream_video_egress_close(sl->video_eg);
        sl->video_eg = NULL;
    }
    if (sl->laf1_fd >= 0) {
        close(sl->laf1_fd);
        sl->laf1_fd = -1;
    }
    sl->in_use = false;
    sl->tile_id = 0u;
}

static const char *handoff_op_name(LumeHandoffPipelineOp op) {
    switch (op) {
        case LUME_HANDOFF_OP_START_PULL: return "start_pull";
        case LUME_HANDOFF_OP_SEEK_PULL:  return "seek_pull";
        case LUME_HANDOFF_OP_PAUSE:      return "pause";
        case LUME_HANDOFF_OP_RESUME:     return "resume";
        case LUME_HANDOFF_OP_STOP:       return "stop";
        default:                         return "none";
    }
}

static int on_handoff_dispatch(void *ctx, LumeHandoffPipelineOp op, const LumeHandoffTileState *st) {
    (void)ctx;
    pthread_mutex_lock(&g_handoff_mu);
    const char *nm = handoff_op_name(op);
    size_t cur = strlen(g_handoff_ops_seq);
    if (cur > 0u && cur + 1u < sizeof(g_handoff_ops_seq)) {
        g_handoff_ops_seq[cur++] = ',';
        g_handoff_ops_seq[cur] = '\0';
    }
    snprintf(g_handoff_ops_seq + cur, sizeof(g_handoff_ops_seq) - cur, "%s", nm);
    g_handoff_ops_count++;
    g_handoff_last_tile = st->tile_id;
    g_handoff_last_epoch = st->last_epoch;
    g_handoff_last_pos = st->pos_sec;
    g_handoff_last_rate = st->rate;
    if (st->active_url[0] != '\0') {
        snprintf(g_handoff_last_url, sizeof(g_handoff_last_url), "%s", st->active_url);
    }
    pthread_mutex_unlock(&g_handoff_mu);
    return 0;
}

static void *handoff_poll_thread(void *arg) {
    (void)arg;
    while (!atomic_load(&g_handoff_stop)) {
        (void)lume_handoff_receiver_poll_once(&g_handoff, 50);
    }
    return NULL;
}

static void stop_handoff(void) {
    if (g_handoff_running) {
        atomic_store(&g_handoff_stop, true);
        pthread_join(g_handoff_th, NULL);
        lume_handoff_receiver_close(&g_handoff);
        g_handoff_running = false;
    }
}

/* Callbacks below are always invoked while g_dlna_mu is already held. */
static int on_dlna_emit_bus(void *ctx, const char *json_line, size_t len) {
    (void)ctx;
    size_t cp = (len < sizeof(g_dlna_last_bus_json) - 1u) ? len : (sizeof(g_dlna_last_bus_json) - 1u);
    memcpy(g_dlna_last_bus_json, json_line, cp);
    g_dlna_last_bus_json[cp] = '\0';
    return 0;
}

static int on_dlna_start_playback(void *ctx, uint32_t tile_id, const char *url, const char *title) {
    (void)ctx;
    (void)tile_id;
    (void)title;
    g_dlna_start_count++;
    snprintf(g_dlna_started_uri, sizeof(g_dlna_started_uri), "%s", url ? url : "");
    return 0;
}

static int on_dlna_stop_playback(void *ctx, uint32_t tile_id) {
    (void)ctx;
    (void)tile_id;
    g_dlna_stop_count++;
    return 0;
}

static void *dlna_poll_thread(void *arg) {
    (void)arg;
    while (!atomic_load(&g_dlna_stop)) {
        pthread_mutex_lock(&g_dlna_mu);
        int fd = g_dlna.http_listen_fd;
        pthread_mutex_unlock(&g_dlna_mu);
        if (fd < 0) {
            lume_stream_sleep_ms(20u);
            continue;
        }
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 50);
        if (pr > 0) {
            pthread_mutex_lock(&g_dlna_mu);
            (void)lume_dlna_dmr_poll_http_once(&g_dlna, 0);
            pthread_mutex_unlock(&g_dlna_mu);
        }
    }
    return NULL;
}

static void stop_dlna(void) {
    if (g_dlna_running) {
        atomic_store(&g_dlna_stop, true);
        pthread_join(g_dlna_th, NULL);
        pthread_mutex_lock(&g_dlna_mu);
        lume_dlna_dmr_close(&g_dlna);
        pthread_mutex_unlock(&g_dlna_mu);
        g_dlna_running = false;
    }
}

static void cleanup_all(void) {
    for (size_t i = 0u; i < MAX_PULLS; i++) {
        stop_pull_slot(&g_pulls[i]);
    }
    stop_handoff();
    stop_dlna();
    if (g_mtx_init) {
        (void)lume_mediamtx_stop(&g_mtx, 1500u);
        g_mtx_init = false;
    }
}

static void cmd_start_mediamtx(const char *args) {
    char bin[512] = {0}, cfg_dir[512] = {0}, bind_host[64] = {0};
    unsigned api_p = 0u, rtsp_p = 0u, srt_p = 0u, hls_p = 0u, mpegts_p = 0u;
    if (sscanf(args, "%511s %511s %63s %u %u %u %u %u",
               bin, cfg_dir, bind_host, &api_p, &rtsp_p, &srt_p, &hls_p, &mpegts_p) != 8) {
        printf("{\"ok\":false,\"error\":\"bad START_MEDIAMTX args\"}\n");
        return;
    }

    LumeMediaMtxConfig cfg;
    lume_mediamtx_config_init_default(&cfg);
    snprintf(cfg.bind_host, sizeof(cfg.bind_host), "%s", bind_host);
    /* Keep MediaMTX control API strictly on loopback (127.0.0.1), matching both
     * box/stream's loopback-only API policy and MediaMTX v1.22.1 default API ACL. */
    snprintf(cfg.api_host, sizeof(cfg.api_host), "127.0.0.1");
    cfg.api_port = (uint16_t)api_p;
    cfg.rtsp_port = (uint16_t)rtsp_p;
    cfg.srt_port = (uint16_t)srt_p;
    cfg.hls_port = (uint16_t)hls_p;
    cfg.mpegts_udp_port = (uint16_t)mpegts_p;
    cfg.enable_rtsp = true;
    cfg.enable_srt = true;
    cfg.enable_hls = true;
    cfg.enable_rtmp = false;
    cfg.enable_webrtc = false;
    cfg.enable_mpegts = (mpegts_p > 0u);

    char yaml[4096];
    size_t ylen = 0u;
    int rc = lume_mediamtx_generate_yaml(&cfg, yaml, sizeof(yaml), &ylen);
    if (rc != 0) {
        printf("{\"ok\":false,\"error\":\"generate_yaml\",\"rc\":%d}\n", rc);
        return;
    }

    char cfg_path[600];
    snprintf(cfg_path, sizeof(cfg_path), "%s/mediamtx.yml", cfg_dir);
    FILE *fp = fopen(cfg_path, "wb");
    if (!fp) {
        printf("{\"ok\":false,\"error\":\"fopen_yaml\",\"errno\":%d}\n", errno);
        return;
    }
    size_t nw = fwrite(yaml, 1u, ylen, fp);
    fclose(fp);
    if (nw != ylen) {
        printf("{\"ok\":false,\"error\":\"fwrite_yaml\"}\n");
        return;
    }

    memset(&g_mtx, 0, sizeof(g_mtx));
    g_mtx.pid = -1;
    rc = lume_mediamtx_start(&g_mtx, bin, cfg_path);
    if (rc != 0) {
        printf("{\"ok\":false,\"error\":\"mediamtx_start\",\"rc\":%d}\n", rc);
        return;
    }
    g_mtx_init = true;
    printf("{\"ok\":true,\"mediamtx_pid\":%d,\"cfg_path\":\"%s\"}\n", (int)g_mtx.pid, cfg_path);
}

static void cmd_query_paths(const char *args) {
    char api_host[64] = {0}, rtsp_host[64] = {0};
    unsigned api_p = 0u, rtsp_p = 0u;
    if (sscanf(args, "%63s %u %63s %u", api_host, &api_p, rtsp_host, &rtsp_p) != 4) {
        printf("{\"ok\":false,\"error\":\"bad QUERY_PATHS args\"}\n");
        return;
    }
    LumeMediaMtxPath items[16];
    size_t count = 0u;
    int rc = lume_mediamtx_query_paths(api_host, (uint16_t)api_p, rtsp_host, (uint16_t)rtsp_p,
                                       2000u, items, 16u, &count);
    if (rc != 0) {
        printf("{\"ok\":false,\"rc\":%d,\"running\":%s}\n",
               rc, (g_mtx_init && lume_mediamtx_is_running(&g_mtx)) ? "true" : "false");
        return;
    }
    printf("{\"ok\":true,\"count\":%zu,\"paths\":[", count);
    for (size_t i = 0u; i < count; i++) {
        char ename[256], etracks[256], eurl[1024];
        lume_stream_json_escape(ename, sizeof(ename), items[i].name, strlen(items[i].name));
        lume_stream_json_escape(etracks, sizeof(etracks), items[i].tracks_summary,
                                strlen(items[i].tracks_summary));
        lume_stream_json_escape(eurl, sizeof(eurl), items[i].pull_url, strlen(items[i].pull_url));
        printf("%s{\"name\":\"%s\",\"ready\":%s,\"tracks\":\"%s\",\"bytes\":%" PRIu64
               ",\"pull_url\":\"%s\"}",
               i > 0u ? "," : "", ename, items[i].ready ? "true" : "false",
               etracks, items[i].bytes_received, eurl);
    }
    printf("]}\n");
}

static void cmd_start_pull(const char *args) {
    uint32_t tile_id = 0u;
    char url[LUME_STREAM_URL_MAX + 1u] = {0};
    char d2_sock[256] = {0};
    char laf1_sock[256] = {0};
    char codec_s[16] = "h264";
    int n = sscanf(args, "%" SCNu32 " %1023s %255s %255s %15s",
                   &tile_id, url, d2_sock, laf1_sock, codec_s);
    if (n < 4 || tile_id == 0u) {
        printf("{\"ok\":false,\"error\":\"bad START_PULL args\"}\n");
        return;
    }
    if (find_pull(tile_id) != NULL) {
        printf("{\"ok\":false,\"error\":\"duplicate tile_id\"}\n");
        return;
    }
    PullSlot *sl = NULL;
    for (size_t i = 0u; i < MAX_PULLS; i++) {
        if (!g_pulls[i].in_use) {
            sl = &g_pulls[i];
            break;
        }
    }
    if (!sl) {
        printf("{\"ok\":false,\"error\":\"max pulls reached\"}\n");
        return;
    }
    memset(sl, 0, sizeof(*sl));
    sl->ff.pid = -1;
    sl->ff.video_fd = -1;
    sl->ff.audio_fd = -1;
    sl->laf1_fd = -1;
    sl->tile_id = tile_id;
    sl->codec = (strcmp(codec_s, "h265") == 0) ? LUME_STREAM_CODEC_H265 : LUME_STREAM_CODEC_H264;
    lume_stream_audio_clock_reset(&sl->audio_clk);
    atomic_init(&sl->stop, false);

    int rc = lume_stream_annexb_framer_init(&sl->framer, sl->codec);
    if (rc != 0) {
        printf("{\"ok\":false,\"error\":\"framer_init\",\"rc\":%d}\n", rc);
        return;
    }

    LumeVideoEgressConfig vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.mode = LUME_VIDEO_EGRESS_LOCAL_SHM;
    vcfg.tile_id = tile_id;
    vcfg.stream_id = 1u;
    vcfg.codec = (sl->codec == LUME_STREAM_CODEC_H265) ? LUME_CODEC_H265 : LUME_CODEC_H264;
    vcfg.unix_socket_path = d2_sock;
    vcfg.ring_slots = 8u;
    vcfg.slot_bytes = 256u * 1024u;
    rc = lume_stream_video_egress_open(&vcfg, &sl->video_eg);
    if (rc != 0) {
        lume_stream_annexb_framer_destroy(&sl->framer);
        printf("{\"ok\":false,\"error\":\"video_egress_open\",\"rc\":%d}\n", rc);
        return;
    }

    if (strcmp(laf1_sock, "-") != 0) {
        int afd = connect_unix_stream(laf1_sock);
        if (afd < 0) {
            lume_stream_video_egress_close(sl->video_eg);
            sl->video_eg = NULL;
            lume_stream_annexb_framer_destroy(&sl->framer);
            printf("{\"ok\":false,\"error\":\"laf1_connect\",\"rc\":%d}\n", afd);
            return;
        }
        sl->laf1_fd = afd;
    }

    LumeFfmpegPullSpec spec;
    memset(&spec, 0, sizeof(spec));
    spec.url = url;
    spec.codec = sl->codec;
    spec.target = LUME_TARGET_HOST;
    spec.hwaccel = LUME_HWACCEL_SOFTWARE;
    spec.copy_video_bitstream = true;
    spec.enable_audio_pcm = (sl->laf1_fd >= 0);
    spec.audio_pcm_f32 = false;
    spec.audio_pipe_fd = 3;
    spec.rtsp_tcp = true;
    spec.url_flags = LUME_URL_FLAG_DENY_METADATA;

    rc = lume_ffmpeg_pull_start(&sl->ff, &spec);
    if (rc != 0) {
        if (sl->laf1_fd >= 0) close(sl->laf1_fd);
        sl->laf1_fd = -1;
        lume_stream_video_egress_close(sl->video_eg);
        sl->video_eg = NULL;
        lume_stream_annexb_framer_destroy(&sl->framer);
        printf("{\"ok\":false,\"error\":\"ffmpeg_pull_start\",\"rc\":%d}\n", rc);
        return;
    }

    sl->in_use = true;
    if (pthread_create(&sl->video_th, NULL, video_pump_thread, sl) == 0) {
        sl->video_th_started = true;
    }
    if (sl->ff.audio_fd >= 0 && pthread_create(&sl->audio_th, NULL, audio_pump_thread, sl) == 0) {
        sl->audio_th_started = true;
    }

    printf("{\"ok\":true,\"tile_id\":%" PRIu32 ",\"ffmpeg_pid\":%d}\n", tile_id, (int)sl->ff.pid);
}

static void cmd_pull_stats(const char *args) {
    uint32_t tile_id = 0u;
    if (sscanf(args, "%" SCNu32, &tile_id) != 1) {
        printf("{\"ok\":false,\"error\":\"bad PULL_STATS\"}\n");
        return;
    }
    PullSlot *sl = find_pull(tile_id);
    if (!sl) {
        printf("{\"ok\":false,\"error\":\"tile not found\"}\n");
        return;
    }
    printf("{\"ok\":true,\"tile_id\":%" PRIu32
           ",\"aus_sent\":%" PRIu64 ",\"keyframes_sent\":%" PRIu64
           ",\"video_bytes\":%" PRIu64 ",\"audio_packets\":%" PRIu64
           ",\"audio_frames\":%" PRIu64 ",\"last_audio_pts_us\":%" PRIu64 "}\n",
           tile_id,
           (uint64_t)atomic_load(&sl->aus_sent),
           (uint64_t)atomic_load(&sl->keyframes_sent),
           (uint64_t)atomic_load(&sl->video_bytes),
           (uint64_t)atomic_load(&sl->audio_packets),
           (uint64_t)atomic_load(&sl->audio_frames),
           (uint64_t)atomic_load(&sl->last_audio_pts_us));
}

static void cmd_stop_pull(const char *args) {
    uint32_t tile_id = 0u;
    if (sscanf(args, "%" SCNu32, &tile_id) != 1) {
        printf("{\"ok\":false,\"error\":\"bad STOP_PULL\"}\n");
        return;
    }
    PullSlot *sl = find_pull(tile_id);
    if (!sl) {
        printf("{\"ok\":true,\"stopped\":false}\n");
        return;
    }
    stop_pull_slot(sl);
    printf("{\"ok\":true,\"stopped\":true,\"tile_id\":%" PRIu32 "}\n", tile_id);
}

static void cmd_start_handoff(const char *args) {
    char sock_path[108] = {0};
    if (sscanf(args, "%107s", sock_path) != 1) {
        printf("{\"ok\":false,\"error\":\"bad START_HANDOFF\"}\n");
        return;
    }
    stop_handoff();
    /* Full production SSRF protection enabled: DENY_LOOPBACK | DENY_METADATA. */
    lume_handoff_receiver_init(&g_handoff,
                               LUME_URL_FLAG_DENY_LOOPBACK | LUME_URL_FLAG_DENY_METADATA,
                               on_handoff_dispatch, NULL);
    int rc = lume_handoff_receiver_bind(&g_handoff, sock_path);
    if (rc != 0) {
        printf("{\"ok\":false,\"error\":\"handoff_bind\",\"rc\":%d}\n", rc);
        return;
    }
    atomic_store(&g_handoff_stop, false);
    if (pthread_create(&g_handoff_th, NULL, handoff_poll_thread, NULL) != 0) {
        lume_handoff_receiver_close(&g_handoff);
        printf("{\"ok\":false,\"error\":\"pthread_create\"}\n");
        return;
    }
    g_handoff_running = true;
    printf("{\"ok\":true,\"handoff_sock\":\"%s\"}\n", sock_path);
}

static void cmd_handoff_stats(void) {
    pthread_mutex_lock(&g_handoff_mu);
    char eurl[LUME_STREAM_URL_MAX * 2u + 1u];
    lume_stream_json_escape(eurl, sizeof(eurl), g_handoff_last_url, strlen(g_handoff_last_url));
    printf("{\"ok\":true,\"ops_count\":%" PRIu32 ",\"ops\":\"%s\""
           ",\"accepted\":%" PRIu64 ",\"rejected\":%" PRIu64
           ",\"last_tile_id\":%" PRIu32 ",\"last_epoch\":%" PRIu64
           ",\"last_pos\":%.3f,\"last_rate\":%.3f,\"last_url\":\"%s\"}\n",
           g_handoff_ops_count, g_handoff_ops_seq,
           g_handoff.accepted_cmds, g_handoff.rejected_cmds,
           g_handoff_last_tile, g_handoff_last_epoch,
           g_handoff_last_pos, g_handoff_last_rate, eurl);
    pthread_mutex_unlock(&g_handoff_mu);
}

static void cmd_start_dlna(const char *args) {
    uint32_t tile_id = 0u;
    char bind_addr[64] = {0};
    unsigned port = 0u;
    if (sscanf(args, "%" SCNu32 " %63s %u", &tile_id, bind_addr, &port) != 3 || tile_id == 0u) {
        printf("{\"ok\":false,\"error\":\"bad START_DLNA\"}\n");
        return;
    }
    stop_dlna();

    LumeDlnaDeviceConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.friendly_name, sizeof(cfg.friendly_name), "LumeWorkspace Real E2E Box");
    snprintf(cfg.udn, sizeof(cfg.udn), "uuid:lume-real-e2e-dlna-%u", (unsigned)tile_id);
    snprintf(cfg.advertise_host, sizeof(cfg.advertise_host), "%s", bind_addr);
    cfg.http_port = (uint16_t)port;
    cfg.tile_id = tile_id;
    /* Full production SSRF protection enabled: DENY_LOOPBACK | DENY_METADATA. */
    cfg.url_flags = LUME_URL_FLAG_DENY_LOOPBACK | LUME_URL_FLAG_DENY_METADATA;

    LumeDlnaCallbacks cb;
    memset(&cb, 0, sizeof(cb));
    cb.emit_bus_json = on_dlna_emit_bus;
    cb.start_playback = on_dlna_start_playback;
    cb.stop_playback = on_dlna_stop_playback;

    int rc = lume_dlna_dmr_init(&g_dlna, &cfg, &cb);
    if (rc != 0) {
        printf("{\"ok\":false,\"error\":\"dlna_init\",\"rc\":%d}\n", rc);
        return;
    }
    rc = lume_dlna_dmr_bind_http(&g_dlna, bind_addr, (uint16_t)port);
    if (rc != 0) {
        printf("{\"ok\":false,\"error\":\"dlna_bind\",\"rc\":%d}\n", rc);
        return;
    }

    atomic_store(&g_dlna_stop, false);
    if (pthread_create(&g_dlna_th, NULL, dlna_poll_thread, NULL) != 0) {
        lume_dlna_dmr_close(&g_dlna);
        printf("{\"ok\":false,\"error\":\"pthread_create\"}\n");
        return;
    }
    g_dlna_running = true;
    printf("{\"ok\":true,\"bound_port\":%u,\"tile_id\":%" PRIu32 "}\n",
           (unsigned)g_dlna.bound_http_port, tile_id);
}

static void print_dlna_stats(int last_rc) {
    pthread_mutex_lock(&g_dlna_mu);
    char euri[LUME_STREAM_URL_MAX * 2u + 1u];
    char esuri[LUME_STREAM_URL_MAX * 2u + 1u];
    char ebus[2048];
    lume_stream_json_escape(euri, sizeof(euri), g_dlna.current_uri, strlen(g_dlna.current_uri));
    lume_stream_json_escape(esuri, sizeof(esuri), g_dlna_started_uri, strlen(g_dlna_started_uri));
    lume_stream_json_escape(ebus, sizeof(ebus), g_dlna_last_bus_json, strlen(g_dlna_last_bus_json));
    printf("{\"ok\":true,\"rc\":%d,\"bound_port\":%u"
           ",\"transport_state\":\"%s\",\"consent_state\":%d"
           ",\"playback_active\":%s,\"start_count\":%" PRIu32 ",\"stop_count\":%" PRIu32
           ",\"pending_req_id\":\"%s\",\"current_uri\":\"%s\""
           ",\"started_uri\":\"%s\",\"last_bus_json\":\"%s\"}\n",
           last_rc, (unsigned)g_dlna.bound_http_port,
           lume_dlna_transport_state_str(g_dlna.transport_state),
           (int)g_dlna.consent_state,
           g_dlna.playback_active ? "true" : "false",
           g_dlna_start_count, g_dlna_stop_count,
           g_dlna.pending_req_id, euri, esuri, ebus);
    pthread_mutex_unlock(&g_dlna_mu);
}

static void cmd_dlna_bus_event(const char *json_line) {
    LumeBusEvent ev;
    int prc = lume_stream_bus_parse_event(json_line, strlen(json_line), &ev);
    if (prc != 0) {
        printf("{\"ok\":false,\"error\":\"parse_event\",\"rc\":%d}\n", prc);
        return;
    }
    pthread_mutex_lock(&g_dlna_mu);
    int rc = lume_dlna_dmr_on_bus_event(&g_dlna, &ev);
    pthread_mutex_unlock(&g_dlna_mu);
    print_dlna_stats(rc);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("{\"ready\":true,\"pid\":%d}\n", (int)getpid());

    char line[4096];
    while (fgets(line, sizeof(line), stdin) != NULL) {
        size_t n = strlen(line);
        while (n > 0u && (line[n - 1u] == '\n' || line[n - 1u] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0u) continue;

        if (strncmp(line, "START_MEDIAMTX ", 15u) == 0) {
            cmd_start_mediamtx(line + 15);
        } else if (strncmp(line, "QUERY_PATHS ", 12u) == 0) {
            cmd_query_paths(line + 12);
        } else if (strncmp(line, "START_PULL ", 11u) == 0) {
            cmd_start_pull(line + 11);
        } else if (strncmp(line, "PULL_STATS ", 11u) == 0) {
            cmd_pull_stats(line + 11);
        } else if (strncmp(line, "STOP_PULL ", 10u) == 0) {
            cmd_stop_pull(line + 10);
        } else if (strncmp(line, "START_HANDOFF ", 14u) == 0) {
            cmd_start_handoff(line + 14);
        } else if (strcmp(line, "HANDOFF_STATS") == 0) {
            cmd_handoff_stats();
        } else if (strncmp(line, "START_DLNA ", 11u) == 0) {
            cmd_start_dlna(line + 11);
        } else if (strncmp(line, "DLNA_BUS_EVENT ", 15u) == 0) {
            cmd_dlna_bus_event(line + 15);
        } else if (strcmp(line, "DLNA_STATS") == 0) {
            print_dlna_stats(0);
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
