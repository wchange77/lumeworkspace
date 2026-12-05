/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Real-adapter E2E box/audio host:
 *   - Links real box/audio/ 48 kHz stereo mixer + LUME_AUDIO_BACKEND_NULL.
 *   - Binds a real AF_UNIX SOCK_STREAM server accepting canonical 32-byte
 *     little-endian "LAF1" Contract 5 audio packets from all 4 concurrent
 *     real C11 adapter processes (stream, airplay, miracast, moonlight).
 *   - Verifies non-silent RMS energy, monotonic CLOCK_MONOTONIC PTS,
 *     and focus / mix_all / lock audio routing with zero NaN/Inf/clipping.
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

#include "lume_audio_backend.h"
#include "lume_audio_bus.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define LAF1_MAGIC 0x3146414Cu /* "LAF1" little-endian */
#define LAF1_VERSION 1u
#define LAF1_HDR_BYTES 32u
#define LAF1_MAX_PAYLOAD (256u * 1024u)
#define MAX_LAF1_CLIENTS 16u
#define MAX_TRACKED_TILES 16u

typedef struct Laf1Client {
    int fd;
    uint8_t *buf;
    size_t cap;
    size_t len;
} Laf1Client;

typedef struct TileRxStats {
    bool in_use;
    uint32_t tile_id;
    uint64_t packets_rx;
    uint64_t frames_rx;
    uint64_t push_ok;
    uint64_t push_err;
    uint64_t first_pts_us;
    uint64_t last_pts_us;
    uint64_t pts_non_monotonic;
    double sum_sq;
    uint64_t sample_count;
    float peak;
    uint64_t bad_samples;
} TileRxStats;

static LumeAudioBus *g_bus = NULL;
static LumeAudioBackend *g_backend = NULL;
static int g_listen_fd = -1;
static char g_sock_path[108] = {0};
static pthread_t g_rx_thread;
static bool g_rx_started = false;
static atomic_bool g_rx_stop = false;
static atomic_uint_fast64_t g_bad_headers = 0;

static pthread_mutex_t g_stats_mu = PTHREAD_MUTEX_INITIALIZER;
static TileRxStats g_tile_stats[MAX_TRACKED_TILES];

static float g_prev_l = 0.0f;
static bool g_have_prev = false;

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static void sleep_ms(unsigned ms) {
    struct timespec ts = {(time_t)(ms / 1000u), (long)((ms % 1000u) * 1000000u)};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t get_le64(const uint8_t *p) {
    return (uint64_t)p[0] |
           ((uint64_t)p[1] << 8) |
           ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) |
           ((uint64_t)p[6] << 48) |
           ((uint64_t)p[7] << 56);
}

static void set_cloexec_nonblock(int fd, bool nonblock) {
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
    }
    if (nonblock) {
        int sfl = fcntl(fd, F_GETFL, 0);
        if (sfl >= 0) {
            (void)fcntl(fd, F_SETFL, sfl | O_NONBLOCK);
        }
    }
}

static TileRxStats *get_or_create_tile_stats_locked(uint32_t tile_id) {
    TileRxStats *free_slot = NULL;
    for (size_t i = 0u; i < MAX_TRACKED_TILES; i++) {
        if (g_tile_stats[i].in_use && g_tile_stats[i].tile_id == tile_id) {
            return &g_tile_stats[i];
        }
        if (!g_tile_stats[i].in_use && !free_slot) {
            free_slot = &g_tile_stats[i];
        }
    }
    if (free_slot) {
        memset(free_slot, 0, sizeof(*free_slot));
        free_slot->in_use = true;
        free_slot->tile_id = tile_id;
    }
    return free_slot;
}

static int process_laf1_packet(const uint8_t *pkt, size_t hdr_and_pay_len) {
    if (hdr_and_pay_len < LAF1_HDR_BYTES) {
        return -EINVAL;
    }
    uint32_t magic = get_le32(pkt + 0u);
    uint16_t version = get_le16(pkt + 4u);
    uint8_t codec = pkt[6];
    uint8_t channels = pkt[7];
    uint32_t sample_rate = get_le32(pkt + 8u);
    uint32_t tile_id = get_le32(pkt + 12u);
    uint32_t frames = get_le32(pkt + 16u);
    uint32_t data_bytes = get_le32(pkt + 20u);
    uint64_t pts_us = get_le64(pkt + 24u);

    if (magic != LAF1_MAGIC || version != LAF1_VERSION ||
        tile_id == 0u || channels != LUME_AUDIO_CHANNELS ||
        sample_rate != LUME_AUDIO_SAMPLE_RATE || frames == 0u ||
        data_bytes == 0u || data_bytes > LAF1_MAX_PAYLOAD ||
        (size_t)LAF1_HDR_BYTES + (size_t)data_bytes != hdr_and_pay_len) {
        atomic_fetch_add(&g_bad_headers, 1u);
        return -EBADMSG;
    }

    const uint8_t *payload = pkt + LAF1_HDR_BYTES;
    double sum_sq = 0.0;
    float peak = 0.0f;
    uint64_t samples = 0u;
    uint64_t bad = 0u;

    if (codec == LUME_AUDIO_CODEC_PCM_S16) {
        if ((uint64_t)frames * 4ull != (uint64_t)data_bytes) {
            atomic_fetch_add(&g_bad_headers, 1u);
            return -EBADMSG;
        }
        size_t ns = (size_t)frames * 2u;
        for (size_t i = 0u; i < ns; i++) {
            uint16_t raw = get_le16(payload + i * 2u);
            int16_t sv = (int16_t)raw;
            float fv = (float)sv / 32768.0f;
            float av = fabsf(fv);
            if (av > peak) peak = av;
            sum_sq += (double)fv * (double)fv;
        }
        samples = (uint64_t)ns;
    } else if (codec == LUME_AUDIO_CODEC_PCM_F32) {
        if ((uint64_t)frames * 8ull != (uint64_t)data_bytes) {
            atomic_fetch_add(&g_bad_headers, 1u);
            return -EBADMSG;
        }
        size_t ns = (size_t)frames * 2u;
        for (size_t i = 0u; i < ns; i++) {
            float fv = 0.0f;
            memcpy(&fv, payload + i * 4u, sizeof(float));
            if (!isfinite(fv)) {
                bad++;
                continue;
            }
            float av = fabsf(fv);
            if (av > peak) peak = av;
            sum_sq += (double)fv * (double)fv;
        }
        samples = (uint64_t)ns;
    } else {
        atomic_fetch_add(&g_bad_headers, 1u);
        return -EBADMSG;
    }

    LumeAudioFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.tile_id = tile_id;
    frame.sample_rate_hz = sample_rate;
    frame.channels = channels;
    frame.reserved = 0u;
    frame.codec = (LumeAudioCodec)codec;
    frame.pts_us = pts_us;
    frame.data = payload;
    frame.data_bytes = data_bytes;
    frame.frames = frames;

    size_t written = 0u;
    int prc = lume_audio_bus_push_contract_frame(g_bus, &frame, &written);

    pthread_mutex_lock(&g_stats_mu);
    TileRxStats *ts = get_or_create_tile_stats_locked(tile_id);
    if (ts) {
        ts->packets_rx++;
        ts->frames_rx += (uint64_t)frames;
        if (prc == LUME_AUDIO_OK) {
            ts->push_ok++;
        } else {
            ts->push_err++;
        }
        if (pts_us > 0u) {
            if (ts->first_pts_us == 0u) {
                ts->first_pts_us = pts_us;
            } else if (pts_us < ts->last_pts_us) {
                ts->pts_non_monotonic++;
            }
            ts->last_pts_us = pts_us;
        }
        ts->sum_sq += sum_sq;
        ts->sample_count += samples;
        if (peak > ts->peak) ts->peak = peak;
        ts->bad_samples += bad;
    }
    pthread_mutex_unlock(&g_stats_mu);
    return 0;
}

static void close_client(Laf1Client *c) {
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    free(c->buf);
    c->buf = NULL;
    c->cap = 0u;
    c->len = 0u;
}

static bool drain_client_packets(Laf1Client *c) {
    while (c->len >= LAF1_HDR_BYTES) {
        uint32_t magic = get_le32(c->buf + 0u);
        uint16_t version = get_le16(c->buf + 4u);
        uint32_t data_bytes = get_le32(c->buf + 20u);
        if (magic != LAF1_MAGIC || version != LAF1_VERSION || data_bytes == 0u ||
            data_bytes > LAF1_MAX_PAYLOAD) {
            atomic_fetch_add(&g_bad_headers, 1u);
            return false;
        }
        size_t need = (size_t)LAF1_HDR_BYTES + (size_t)data_bytes;
        if (c->len < need) {
            break;
        }
        if (process_laf1_packet(c->buf, need) != 0) {
            return false;
        }
        size_t rem = c->len - need;
        if (rem > 0u) {
            memmove(c->buf, c->buf + need, rem);
        }
        c->len = rem;
    }
    return true;
}

static void *laf1_server_thread(void *arg) {
    (void)arg;
    Laf1Client clients[MAX_LAF1_CLIENTS];
    for (size_t i = 0u; i < MAX_LAF1_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].buf = NULL;
        clients[i].cap = 0u;
        clients[i].len = 0u;
    }

    while (!atomic_load(&g_rx_stop)) {
        struct pollfd pfds[1u + MAX_LAF1_CLIENTS];
        size_t cmap[1u + MAX_LAF1_CLIENTS];
        nfds_t nfds = 0u;

        pfds[nfds].fd = g_listen_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        cmap[nfds] = MAX_LAF1_CLIENTS;
        nfds++;

        for (size_t i = 0u; i < MAX_LAF1_CLIENTS; i++) {
            if (clients[i].fd >= 0) {
                pfds[nfds].fd = clients[i].fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                cmap[nfds] = i;
                nfds++;
            }
        }

        int pr = poll(pfds, nfds, 25);
        if (pr <= 0) {
            continue;
        }

        if ((pfds[0].revents & POLLIN) != 0) {
            int cfd = accept(g_listen_fd, NULL, NULL);
            if (cfd >= 0) {
                set_cloexec_nonblock(cfd, true);
                bool stored = false;
                for (size_t i = 0u; i < MAX_LAF1_CLIENTS; i++) {
                    if (clients[i].fd < 0) {
                        clients[i].fd = cfd;
                        clients[i].cap = LAF1_HDR_BYTES + LAF1_MAX_PAYLOAD;
                        clients[i].buf = (uint8_t *)malloc(clients[i].cap);
                        clients[i].len = 0u;
                        if (!clients[i].buf) {
                            close(cfd);
                            clients[i].fd = -1;
                            clients[i].cap = 0u;
                        } else {
                            stored = true;
                        }
                        break;
                    }
                }
                if (!stored) {
                    close(cfd);
                }
            }
        }

        for (nfds_t k = 1u; k < nfds; k++) {
            if ((pfds[k].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) == 0) {
                continue;
            }
            Laf1Client *c = &clients[cmap[k]];
            if (c->fd < 0) continue;

            for (;;) {
                if (c->len >= c->cap) {
                    close_client(c);
                    break;
                }
                ssize_t n = recv(c->fd, c->buf + c->len, c->cap - c->len, 0);
                if (n > 0) {
                    c->len += (size_t)n;
                    if (!drain_client_packets(c)) {
                        close_client(c);
                        break;
                    }
                    continue;
                }
                if (n == 0) {
                    close_client(c);
                    break;
                }
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                close_client(c);
                break;
            }
        }
    }

    for (size_t i = 0u; i < MAX_LAF1_CLIENTS; i++) {
        close_client(&clients[i]);
    }
    return NULL;
}

static void stop_laf1_server(void) {
    if (g_rx_started) {
        atomic_store(&g_rx_stop, true);
        pthread_join(g_rx_thread, NULL);
        g_rx_started = false;
    }
    if (g_listen_fd >= 0) {
        close(g_listen_fd);
        g_listen_fd = -1;
    }
    if (g_sock_path[0] != '\0') {
        (void)unlink(g_sock_path);
        g_sock_path[0] = '\0';
    }
}

static void cmd_listen(const char *args) {
    char path[108] = {0};
    if (sscanf(args, "%107s", path) != 1) {
        printf("{\"ok\":false,\"error\":\"bad LISTEN args\"}\n");
        return;
    }
    stop_laf1_server();

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        printf("{\"ok\":false,\"error\":\"socket\",\"errno\":%d}\n", errno);
        return;
    }
    set_cloexec_nonblock(fd, true);

    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    (void)unlink(path);

    if (bind(fd, (struct sockaddr *)&sa, (socklen_t)sizeof(sa)) != 0 ||
        chmod(path, 0600) != 0 ||
        listen(fd, (int)MAX_LAF1_CLIENTS) != 0) {
        int err = errno;
        close(fd);
        (void)unlink(path);
        printf("{\"ok\":false,\"error\":\"bind_listen\",\"errno\":%d}\n", err);
        return;
    }

    g_listen_fd = fd;
    snprintf(g_sock_path, sizeof(g_sock_path), "%s", path);
    atomic_store(&g_rx_stop, false);
    if (pthread_create(&g_rx_thread, NULL, laf1_server_thread, NULL) != 0) {
        close(g_listen_fd);
        g_listen_fd = -1;
        (void)unlink(g_sock_path);
        g_sock_path[0] = '\0';
        printf("{\"ok\":false,\"error\":\"pthread_create\"}\n");
        return;
    }
    g_rx_started = true;
    printf("{\"ok\":true,\"laf1_sock\":\"%s\"}\n", g_sock_path);
}

static void cmd_attach(const char *args) {
    uint32_t tile_id = 0u;
    if (sscanf(args, "%" SCNu32, &tile_id) != 1 || tile_id == 0u) {
        printf("{\"ok\":false,\"error\":\"bad ATTACH\"}\n");
        return;
    }
    int rc = lume_audio_bus_attach_tile(g_bus, tile_id);
    printf("{\"ok\":%s,\"rc\":%d,\"tile_id\":%" PRIu32 "}\n",
           rc == LUME_AUDIO_OK ? "true" : "false", rc, tile_id);
}

static void cmd_detach(const char *args) {
    uint32_t tile_id = 0u;
    if (sscanf(args, "%" SCNu32, &tile_id) != 1 || tile_id == 0u) {
        printf("{\"ok\":false,\"error\":\"bad DETACH\"}\n");
        return;
    }
    int rc = lume_audio_bus_detach_tile(g_bus, tile_id);
    printf("{\"ok\":%s,\"rc\":%d,\"tile_id\":%" PRIu32 "}\n",
           rc == LUME_AUDIO_OK ? "true" : "false", rc, tile_id);
}

static void cmd_focus(const char *args) {
    uint32_t tile_id = 0u;
    if (sscanf(args, "%" SCNu32, &tile_id) != 1) {
        printf("{\"ok\":false,\"error\":\"bad FOCUS\"}\n");
        return;
    }
    int rc = lume_audio_bus_set_focused_tile(g_bus, tile_id);
    printf("{\"ok\":%s,\"rc\":%d,\"tile_id\":%" PRIu32 "}\n",
           rc == LUME_AUDIO_OK ? "true" : "false", rc, tile_id);
}

static void cmd_route_json(const char *json) {
    LumeAudioRoute route;
    memset(&route, 0, sizeof(route));
    int prc = lume_audio_route_parse_json(json, strlen(json), &route);
    if (prc != LUME_AUDIO_OK) {
        printf("{\"ok\":false,\"error\":\"route_parse\",\"rc\":%d}\n", prc);
        return;
    }
    int src = lume_audio_bus_set_route(g_bus, route.mode, route.tile_id);
    printf("{\"ok\":%s,\"rc\":%d,\"mode\":\"%s\",\"tile_id\":%" PRIu32 "}\n",
           src == LUME_AUDIO_OK ? "true" : "false", src,
           lume_audio_route_mode_to_str(route.mode), route.tile_id);
}

static void print_tile_stats_json(uint32_t tile_id, bool ok) {
    TileRxStats rx;
    memset(&rx, 0, sizeof(rx));
    pthread_mutex_lock(&g_stats_mu);
    for (size_t i = 0u; i < MAX_TRACKED_TILES; i++) {
        if (g_tile_stats[i].in_use && g_tile_stats[i].tile_id == tile_id) {
            rx = g_tile_stats[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_stats_mu);

    LumeAudioTileStats bs;
    memset(&bs, 0, sizeof(bs));
    int brc = lume_audio_bus_get_tile_stats(g_bus, tile_id, &bs);
    double rms = (rx.sample_count > 0u) ? sqrt(rx.sum_sq / (double)rx.sample_count) : 0.0;

    printf("{\"ok\":%s,\"tile_id\":%" PRIu32
           ",\"packets_rx\":%" PRIu64 ",\"frames_rx\":%" PRIu64
           ",\"push_ok\":%" PRIu64 ",\"push_err\":%" PRIu64
           ",\"first_pts_us\":%" PRIu64 ",\"last_pts_us\":%" PRIu64
           ",\"pts_non_monotonic\":%" PRIu64
           ",\"input_rms\":%.6f,\"input_peak\":%.6f,\"bad_samples\":%" PRIu64
           ",\"bus_attached\":%s,\"current_gain\":%.4f"
           ",\"bus_pushed_frames\":%" PRIu64 ",\"last_skew_us\":%" PRId64
           ",\"underruns\":%" PRIu64 ",\"overruns\":%" PRIu64
           ",\"bad_headers\":%" PRIu64 "}\n",
           ok ? "true" : "false", tile_id,
           rx.packets_rx, rx.frames_rx, rx.push_ok, rx.push_err,
           rx.first_pts_us, rx.last_pts_us, rx.pts_non_monotonic,
           rms, (double)rx.peak, rx.bad_samples,
           brc == LUME_AUDIO_OK ? "true" : "false", (double)bs.current_gain,
           bs.pushed_frames, bs.last_skew_us, bs.underrun_frames, bs.overrun_frames,
           (uint64_t)atomic_load(&g_bad_headers));
}

static void cmd_wait_frames(const char *args) {
    uint32_t tile_id = 0u;
    uint64_t min_frames = 0u;
    uint32_t timeout_ms = 0u;
    if (sscanf(args, "%" SCNu32 " %" SCNu64 " %" SCNu32, &tile_id, &min_frames, &timeout_ms) != 3 ||
        tile_id == 0u) {
        printf("{\"ok\":false,\"error\":\"bad WAIT_FRAMES\"}\n");
        return;
    }
    uint64_t deadline = mono_us() + (uint64_t)timeout_ms * 1000ull;
    bool reached = false;
    for (;;) {
        uint64_t got = 0u;
        pthread_mutex_lock(&g_stats_mu);
        for (size_t i = 0u; i < MAX_TRACKED_TILES; i++) {
            if (g_tile_stats[i].in_use && g_tile_stats[i].tile_id == tile_id) {
                got = g_tile_stats[i].frames_rx;
                break;
            }
        }
        pthread_mutex_unlock(&g_stats_mu);
        if (got >= min_frames) {
            reached = true;
            break;
        }
        if (mono_us() >= deadline) {
            break;
        }
        sleep_ms(10u);
    }
    print_tile_stats_json(tile_id, reached);
}

static void cmd_render(const char *args) {
    uint32_t blocks = 0u;
    uint32_t pace_ms = 0u;
    int got_args = sscanf(args, "%" SCNu32 " %" SCNu32, &blocks, &pace_ms);
    if (got_args < 1 || blocks == 0u || blocks > 400u) {
        printf("{\"ok\":false,\"error\":\"bad RENDER\"}\n");
        return;
    }

    const size_t block = 240u; /* 5 ms @ 48 kHz */
    float out[240 * 2];
    double sum_sq = 0.0;
    uint64_t samples = 0u;
    uint64_t nan_inf = 0u;
    uint64_t clipped = 0u;
    float max_abs = 0.0f;
    float max_delta = 0.0f;

    for (uint32_t b = 0u; b < blocks; b++) {
        int rrc = lume_audio_backend_null_render_f32(g_backend, out, block);
        if (rrc != LUME_AUDIO_OK) {
            printf("{\"ok\":false,\"error\":\"null_render_f32\",\"rc\":%d}\n", rrc);
            return;
        }
        for (size_t i = 0u; i < block; i++) {
            float l = out[i * 2u];
            float r = out[i * 2u + 1u];
            if (!isfinite(l) || !isfinite(r)) {
                nan_inf++;
                continue;
            }
            float al = fabsf(l);
            float ar = fabsf(r);
            if (al > 1.0f || ar > 1.0f) clipped++;
            if (al > max_abs) max_abs = al;
            if (ar > max_abs) max_abs = ar;
            sum_sq += (double)l * (double)l + (double)r * (double)r;
            samples += 2u;
            if (g_have_prev) {
                float d = fabsf(l - g_prev_l);
                if (d > max_delta) max_delta = d;
            }
            g_prev_l = l;
            g_have_prev = true;
        }
        if (pace_ms > 0u) {
            sleep_ms(pace_ms);
        }
    }

    double out_rms = (samples > 0u) ? sqrt(sum_sq / (double)samples) : 0.0;
    LumeAudioBackendStats bst;
    lume_audio_backend_get_stats(g_backend, &bst);

    printf("{\"ok\":true,\"blocks\":%" PRIu32
           ",\"output_rms\":%.6f,\"max_abs\":%.6f,\"max_delta\":%.6f"
           ",\"nan_inf\":%" PRIu64 ",\"clipped\":%" PRIu64
           ",\"callbacks_total\":%" PRIu64 ",\"frames_rendered\":%" PRIu64
           ",\"bad_headers\":%" PRIu64 "}\n",
           blocks, out_rms, (double)max_abs, (double)max_delta,
           nan_inf, clipped, bst.callbacks_total, bst.frames_rendered,
           (uint64_t)atomic_load(&g_bad_headers));
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);

    LumeAudioBusConfig bcfg;
    lume_audio_bus_config_init(&bcfg);
    bcfg.ring_capacity_frames = 16384u; /* ~341 ms per tile for smooth multi-adapter mixing */
    if (lume_audio_bus_create(&bcfg, &g_bus) != LUME_AUDIO_OK || g_bus == NULL) {
        fprintf(stderr, "lume-real-box-audio: lume_audio_bus_create failed\n");
        return 1;
    }

    LumeAudioBackendConfig kcfg;
    lume_audio_backend_config_init(&kcfg);
    kcfg.preferred_kind = LUME_AUDIO_BACKEND_NULL;
    if (lume_audio_backend_create(g_bus, &kcfg, &g_backend) != LUME_AUDIO_OK ||
        lume_audio_backend_start(g_backend) != LUME_AUDIO_OK) {
        fprintf(stderr, "lume-real-box-audio: null backend init failed\n");
        lume_audio_bus_destroy(g_bus);
        return 1;
    }

    printf("{\"ready\":true,\"pid\":%d}\n", (int)getpid());

    char line[2048];
    while (fgets(line, sizeof(line), stdin) != NULL) {
        size_t n = strlen(line);
        while (n > 0u && (line[n - 1u] == '\n' || line[n - 1u] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0u) continue;

        if (strncmp(line, "LISTEN ", 7u) == 0) {
            cmd_listen(line + 7);
        } else if (strncmp(line, "ATTACH ", 7u) == 0) {
            cmd_attach(line + 7);
        } else if (strncmp(line, "DETACH ", 7u) == 0) {
            cmd_detach(line + 7);
        } else if (strncmp(line, "FOCUS ", 6u) == 0) {
            cmd_focus(line + 6);
        } else if (strncmp(line, "ROUTE_JSON ", 11u) == 0) {
            cmd_route_json(line + 11);
        } else if (strncmp(line, "RENDER ", 7u) == 0) {
            cmd_render(line + 7);
        } else if (strncmp(line, "TILE_STATS ", 11u) == 0) {
            uint32_t tid = 0u;
            if (sscanf(line + 11, "%" SCNu32, &tid) == 1 && tid > 0u) {
                print_tile_stats_json(tid, true);
            } else {
                printf("{\"ok\":false,\"error\":\"bad TILE_STATS\"}\n");
            }
        } else if (strncmp(line, "WAIT_FRAMES ", 12u) == 0) {
            cmd_wait_frames(line + 12);
        } else if (strcmp(line, "QUIT") == 0) {
            stop_laf1_server();
            lume_audio_backend_stop(g_backend);
            lume_audio_backend_destroy(g_backend);
            lume_audio_bus_destroy(g_bus);
            printf("{\"ok\":true,\"quit\":true}\n");
            return 0;
        } else {
            printf("{\"ok\":false,\"error\":\"unknown command\"}\n");
        }
    }

    stop_laf1_server();
    lume_audio_backend_stop(g_backend);
    lume_audio_backend_destroy(g_backend);
    lume_audio_bus_destroy(g_bus);
    return 0;
}
