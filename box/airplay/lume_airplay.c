/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume_airplay: Standalone AirPlay Mirroring receiver bridge for LumeBox.
 * Wraps FDH2/UxPlay (GPL-3.0) RAOP/AirPlay server callbacks, exports TXT
 * attributes for Android NsdManager (or uses built-in mdnsd on Linux),
 * registers a local source tile on LumeHub's TileControlBus Unix socket
 * using OpenSSL Ed25519 authentication, and forwards decrypted Annex-B
 * H.264/H.265 frames over loopback LAU1 TCP into LumeRtc/MediaCodec.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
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
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <openssl/evp.h>
#include <openssl/rand.h>

#include "airplay_audio.h"
#include "airplay_local_transport.h"
#include "airplay_trusted_clients.h"
#include "airplay_video_url.h"
#include "dnssd.h"
#include "lau1_frame.h"
#include "logger.h"
#include "raop.h"

#define DEFAULT_TILE_ID 9001u
#define DEFAULT_WIDTH 1920
#define DEFAULT_HEIGHT 1080
#define DEFAULT_FPS 60
#define DEFAULT_HEARTBEAT_INTERVAL_MS 2000u
#define STREAM_ID_BASE 0x41505900u
#define LUME_AIRPLAY_MAX_IRAP_BYTES LUME_LAU1_MAX_PAYLOAD
#define LUME_AIRPLAY_MAX_PARAMS_BYTES 16384u

typedef struct {
    char name[96];
    char mac_str[24];
    unsigned char mac_bytes[6];
    char keyfile[512];
    char trusted_clients_file[512];
    char hub_keyfile[512];
    char hub_socket[512];
    char media_socket[512];
    char audio_socket[512];
    char stream_handoff_socket[512];
    uint32_t tile_id;
    int width;
    int height;
    int fps;
    uint32_t idle_timeout_ms;
    uint32_t heartbeat_interval_ms;
    unsigned char pin_mode; /* 0 = open LAN, 1 = 4-digit PIN remembered, 3 = fresh 4-digit PIN */
    bool consent_required;
    bool no_mdns;
    bool no_video_url;
    bool h265_enabled;
} airplay_config_t;

typedef struct {
    airplay_config_t cfg;
    EVP_PKEY *hub_key;
    char hub_pub_b64[64];

    pthread_mutex_t stdout_mu;
    pthread_mutex_t media_mu;
    int media_fd;
    uint16_t media_port;
    uint16_t connected_media_port;
    char media_socket[512];
    lume_airplay_lmt_sender_t lmt_tx;
    uint64_t last_lmt_retry_ms;
    uint32_t stream_id;
    uint64_t frame_seq;
    bool need_irap;
    lume_gop_cache_t gop_cache;
    uint8_t cached_params[LUME_AIRPLAY_MAX_PARAMS_BYTES];
    size_t cached_params_len;
    uint8_t cached_params_codec;

    pthread_mutex_t audio_mu;
    lume_airplay_audio_t audio;

    pthread_mutex_t video_url_mu;
    lume_airplay_video_url_t video_url;

    pthread_mutex_t trusted_mu;
    lume_airplay_trusted_store_t trusted_clients;

    /* The stdin thread reaches the receiver through this; main clears it before tearing the receiver down. */
    pthread_mutex_t raop_mu;
    raop_t *raop;

    pthread_mutex_t state_mu;
    pthread_cond_t state_cv;
    bool mirror_active;
    bool client_admitted;
    bool session_evicted;
    bool client_event_emitted;
    bool client_pk_verified;
    char verified_pk_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u];
    lume_airplay_staged_trust_t staged_trust;
    uint64_t conn_epoch;
    int mirror_width;
    int mirror_height;
    int bus_wake_pipe[2];
    int stdin_wake_pipe[2];
    int hb_wake_pipe[2];

    atomic_bool stop;
    atomic_bool tile_hidden;
    atomic_bool media_admitted;
    bool audio_teardown_flush_pending; /* guarded by audio_mu */
    atomic_uint_least64_t active_epoch;
} airplay_app_t;

static airplay_app_t g_app;
static atomic_int g_bus_wake_fd = -1;
static atomic_int g_stdin_wake_fd = -1;
static atomic_int g_hb_wake_fd = -1;

static void sleep_ms(unsigned int ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000ul);
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
        if (atomic_load(&g_app.stop)) break;
    }
}

static uint64_t monotonic_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}

static void on_signal(int sig) {
    (void)sig;
    int saved_errno = errno;
    atomic_store(&g_app.stop, true);
    char b = 1;
    int bfd = atomic_load(&g_bus_wake_fd);
    if (bfd >= 0) {
        ssize_t ignored = write(bfd, &b, 1);
        (void)ignored;
    }
    int sfd = atomic_load(&g_stdin_wake_fd);
    if (sfd >= 0) {
        ssize_t ignored = write(sfd, &b, 1);
        (void)ignored;
    }
    int hfd = atomic_load(&g_hb_wake_fd);
    if (hfd >= 0) {
        ssize_t ignored = write(hfd, &b, 1);
        (void)ignored;
    }
    errno = saved_errno;
}

static void wake_hb(void) {
    int hfd = atomic_load(&g_hb_wake_fd);
    if (hfd >= 0) {
        char b = 1;
        ssize_t ignored = write(hfd, &b, 1);
        (void)ignored;
    }
}

static void wake_bus(airplay_app_t *app) {
    pthread_cond_broadcast(&app->state_cv);
    int bfd = atomic_load(&g_bus_wake_fd);
    if (bfd >= 0) {
        char b = 1;
        ssize_t ignored = write(bfd, &b, 1);
        (void)ignored;
    }
}

static void wake_stdin(void) {
    int sfd = atomic_load(&g_stdin_wake_fd);
    if (sfd >= 0) {
        char b = 1;
        ssize_t ignored = write(sfd, &b, 1);
        (void)ignored;
    }
}

static void emit_json_line(airplay_app_t *app, const char *json) {
    pthread_mutex_lock(&app->stdout_mu);
    fputs(json, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    pthread_mutex_unlock(&app->stdout_mu);
}

static void emit_json_line_cb(void *ctx, const char *json) {
    emit_json_line((airplay_app_t *)ctx, json);
}

static bool write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += (size_t)n;
    }
    return true;
}

static void close_media_locked(airplay_app_t *app) {
    if (app->media_fd >= 0) {
        close(app->media_fd);
        app->media_fd = -1;
    }
    app->connected_media_port = 0;
    lume_airplay_lmt_close(&app->lmt_tx);
}

static void close_tcp_media_locked(airplay_app_t *app) {
    if (app->media_fd >= 0) {
        close(app->media_fd);
        app->media_fd = -1;
    }
    app->connected_media_port = 0;
}

static uint32_t lau1_to_lmt_codec(uint8_t codec) {
    return (codec == LUME_LAU1_CODEC_H265) ? LUME_AIRPLAY_LMT_CODEC_H265 : LUME_AIRPLAY_LMT_CODEC_H264;
}

static bool ensure_lmt_connected_locked(airplay_app_t *app, uint8_t codec) {
    if (!atomic_load(&app->media_admitted) || app->media_socket[0] == '\0') {
        lume_airplay_lmt_close(&app->lmt_tx);
        return false;
    }
    uint32_t lmt_codec = lau1_to_lmt_codec(codec);
    if (lume_airplay_lmt_is_connected(&app->lmt_tx)) {
        if (app->lmt_tx.codec != lmt_codec ||
            strcmp(app->lmt_tx.socket_path, app->media_socket) != 0) {
            lume_airplay_lmt_close(&app->lmt_tx);
            app->need_irap = true;
        } else {
            bool closed = false;
            for (int iter = 0; iter < 64; iter++) {
                uint32_t reason = 0u, attempt = 0u;
                int pr = lume_airplay_lmt_poll_incoming(&app->lmt_tx, &reason, &attempt);
                if (pr == 0) {
                    break;
                }
                if (pr == 1) {
                    /* Receiver requested a keyframe; drain any additional queued requests. */
                    app->need_irap = true;
                    continue;
                }
                lume_airplay_lmt_close(&app->lmt_tx);
                app->need_irap = true;
                closed = true;
                break;
            }
            if (!closed) {
                return true;
            }
        }
    }

    uint64_t now_ms = monotonic_us() / 1000ull;
    if (app->last_lmt_retry_ms != 0ull && now_ms < app->last_lmt_retry_ms + 250ull) {
        return false;
    }
    app->last_lmt_retry_ms = now_ms;

    if (lume_airplay_lmt_connect(&app->lmt_tx, app->media_socket,
                                 app->cfg.tile_id, lmt_codec, 0u, 0u) != 0) {
        return false;
    }
    /* Prefer D2 local transport over legacy TCP when connected. */
    close_tcp_media_locked(app);
    app->need_irap = true;
    return true;
}

static bool drain_media_rx_locked(airplay_app_t *app) {
    if (app->media_fd < 0) return false;
    uint8_t sink[256];
    for (;;) {
        ssize_t n = recv(app->media_fd, sink, sizeof(sink), MSG_DONTWAIT);
        if (n > 0) continue;
        if (n == 0) {
            close_tcp_media_locked(app);
            app->need_irap = true;
            return false;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
        close_tcp_media_locked(app);
        app->need_irap = true;
        return false;
    }
}

static bool ensure_media_connected_locked(airplay_app_t *app) {
    if (!atomic_load(&app->media_admitted) || app->media_port == 0) {
        close_tcp_media_locked(app);
        return false;
    }
    if (app->media_fd >= 0 && app->connected_media_port == app->media_port) {
        if (drain_media_rx_locked(app)) {
            return true;
        }
        /* Peer closed or errored: reconnect cleanly with need_irap = true below. */
    }
    close_tcp_media_locked(app);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 250000;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(app->media_port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    app->media_fd = fd;
    app->connected_media_port = app->media_port;
    app->need_irap = true;
    return true;
}

static bool send_lau1_frame_locked(airplay_app_t *app, uint8_t codec, bool irap,
                                   uint64_t ts_us, const uint8_t *payload, size_t len) {
    if (len == 0 || len > LUME_LAU1_MAX_PAYLOAD) {
        return false;
    }
    /* Never silently reconnect mid-GOP: on peer EOF, fail so the caller replays from IRAP. */
    if (app->media_fd < 0 || !drain_media_rx_locked(app)) {
        return false;
    }
    uint8_t hdr[LUME_LAU1_HEADER_SIZE];
    uint64_t seq = ++app->frame_seq;
    if (!lume_lau1_build_header(hdr, app->cfg.tile_id, app->stream_id, seq, ts_us,
                                codec, irap ? LUME_LAU1_FLAG_IRAP : 0u, (uint32_t)len)) {
        return false;
    }
    if (!write_all_fd(app->media_fd, hdr, sizeof(hdr)) ||
        !write_all_fd(app->media_fd, payload, len)) {
        close_tcp_media_locked(app);
        app->need_irap = true;
        return false;
    }
    return true;
}

static bool send_media_frame_locked(airplay_app_t *app, uint8_t codec, bool irap,
                                    uint64_t capture_ts_us, uint64_t media_pts_us,
                                    const uint8_t *payload, size_t len) {
    if (lume_airplay_lmt_is_connected(&app->lmt_tx)) {
        uint64_t seq = ++app->frame_seq;
        if (lume_airplay_lmt_send_au(&app->lmt_tx, seq, capture_ts_us, media_pts_us,
                                     lau1_to_lmt_codec(codec), irap, payload, len) == 0) {
            return true;
        }
        lume_airplay_lmt_close(&app->lmt_tx);
        app->need_irap = true;
        return false;
    }
    return send_lau1_frame_locked(app, codec, irap, capture_ts_us, payload, len);
}

static bool ensure_any_media_connected_locked(airplay_app_t *app, uint8_t codec) {
    if (app->media_socket[0] != '\0' && ensure_lmt_connected_locked(app, codec)) {
        return true;
    }
    return ensure_media_connected_locked(app);
}

/* Replays the cached SPS/PPS+IRAP and any contiguous startup P-frames once the
 * local D2 socket or loopback LAU1 receiver opens. Always clears need_irap after
 * replaying the IRAP because iOS AirPlay Mirroring uses an open-ended GOP without PLI/IDR. */
static void try_replay_cached_gop_locked(airplay_app_t *app) {
    if (atomic_load(&app->stop) || !atomic_load(&app->media_admitted)) return;
    if (app->gop_cache.count == 0) return;
    if (app->media_socket[0] == '\0' && app->media_port == 0) return;
    uint8_t head_codec = app->gop_cache.frames[0].codec;
    if (!ensure_any_media_connected_locked(app, head_codec)) return;
    for (size_t i = 0; i < app->gop_cache.count; i++) {
        const lume_gop_frame_t *f = &app->gop_cache.frames[i];
        uint64_t cap_ts = f->ts_us ? f->ts_us : monotonic_us();
        uint64_t pts = f->media_pts_us ? f->media_pts_us : cap_ts;
        if (!send_media_frame_locked(app, f->codec, f->irap, cap_ts, pts, f->data, f->len)) {
            return;
        }
    }
    app->need_irap = false;
    /* Keep index 0 (latest SPS/PPS+IRAP) for fallback reconnects, release P-frame tail. */
    lume_gop_cache_clear_tail(&app->gop_cache);
    app->gop_cache.tail_dropped = true;
}

/* --- Persistent Ed25519 identity for local TileControlBus authentication --- */

static bool load_or_create_hub_key(airplay_app_t *app) {
    unsigned char seed[32];
    bool loaded = false;

    if (app->cfg.hub_keyfile[0] != '\0') {
        int fd = open(app->cfg.hub_keyfile, O_RDONLY);
        if (fd >= 0) {
            ssize_t n = read(fd, seed, sizeof(seed));
            close(fd);
            if (n == (ssize_t)sizeof(seed)) {
                loaded = true;
            }
        }
    }
    if (!loaded) {
        if (RAND_bytes(seed, (int)sizeof(seed)) != 1) {
            return false;
        }
        if (app->cfg.hub_keyfile[0] != '\0') {
            char tmp_path[560];
            int tlen = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", app->cfg.hub_keyfile);
            if (tlen > 0 && (size_t)tlen < sizeof(tmp_path)) {
                int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
                if (fd >= 0) {
                    ssize_t w = write(fd, seed, sizeof(seed));
                    int synced = (w == (ssize_t)sizeof(seed)) ? fsync(fd) : -1;
                    close(fd);
                    if (synced == 0) {
                        if (rename(tmp_path, app->cfg.hub_keyfile) != 0) {
                            unlink(tmp_path);
                        }
                    } else {
                        unlink(tmp_path);
                    }
                }
            }
        }
    }

    app->hub_key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL, seed, sizeof(seed));
    memset(seed, 0, sizeof(seed));
    if (!app->hub_key) {
        return false;
    }
    unsigned char pub[32];
    size_t pub_len = sizeof(pub);
    if (EVP_PKEY_get_raw_public_key(app->hub_key, pub, &pub_len) != 1 || pub_len != 32) {
        EVP_PKEY_free(app->hub_key);
        app->hub_key = NULL;
        return false;
    }
    EVP_EncodeBlock((unsigned char *)app->hub_pub_b64, pub, 32);
    return true;
}

static bool extract_json_string(const char *json, const char *key, char *out, size_t out_cap) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < out_cap) {
        if (*p == '\\' && p[1] != '\0') {
            p++;
        }
        out[n++] = *p++;
    }
    if (*p != '"') return false;
    out[n] = '\0';
    return true;
}

static bool read_line_unix_raw(int fd, int wake_fd, char *buf, size_t cap, int timeout_ms, bool abort_if_inactive) {
    size_t pos = 0;
    uint64_t deadline = monotonic_us() + (uint64_t)timeout_ms * 1000ull;
    while (pos + 1 < cap) {
        uint64_t now = monotonic_us();
        if (now >= deadline) return false;
        int wait_ms = (int)((deadline - now) / 1000ull);
        if (wait_ms < 1) wait_ms = 1;

        struct pollfd pfds[2];
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        pfds[1].fd = wake_fd;
        pfds[1].events = POLLIN;
        int r = poll(pfds, wake_fd >= 0 ? 2 : 1, wait_ms);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (r == 0) return false;
        if (wake_fd >= 0 && (pfds[1].revents & POLLIN)) {
            char drain[64];
            while (read(wake_fd, drain, sizeof(drain)) > 0) {}
            if (atomic_load(&g_app.stop)) return false;
            if (abort_if_inactive) {
                pthread_mutex_lock(&g_app.state_mu);
                bool active = g_app.mirror_active && !g_app.session_evicted &&
                              (!g_app.cfg.consent_required || g_app.client_admitted);
                pthread_mutex_unlock(&g_app.state_mu);
                if (!active) return false;
            }
        }
        if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            return false;
        }
        if (pfds[0].revents & POLLIN) {
            char c = 0;
            ssize_t n = recv(fd, &c, 1, 0);
            if (n <= 0) return false;
            if (c == '\n') {
                buf[pos] = '\0';
                return true;
            }
            if (c != '\r') {
                buf[pos++] = c;
            }
        }
    }
    buf[pos] = '\0';
    return true;
}

static bool read_line_unix(int fd, int wake_fd, char *buf, size_t cap, int timeout_ms) {
    return read_line_unix_raw(fd, wake_fd, buf, cap, timeout_ms, true);
}

static bool bus_send_line(int fd, const char *line) {
    size_t len = strlen(line);
    return write_all_fd(fd, (const uint8_t *)line, len);
}

static int bus_dial_and_auth(airplay_app_t *app, int wake_fd, bool abort_if_inactive) {
    if (app->cfg.hub_socket[0] == '\0' || !app->hub_key) {
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    if (strlen(app->cfg.hub_socket) >= sizeof(un.sun_path)) {
        close(fd);
        return -1;
    }
    strncpy(un.sun_path, app->cfg.hub_socket, sizeof(un.sun_path) - 1);

    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, (struct sockaddr *)&un, sizeof(un)) != 0) {
        close(fd);
        return -1;
    }

    char line[2048];
    char nonce[256];
    if (!bus_send_line(fd, "{\"v\":1,\"type\":\"auth.challenge\",\"device_id\":\"airplay\"}\n") ||
        !read_line_unix_raw(fd, wake_fd, line, sizeof(line), 2000, abort_if_inactive) ||
        !strstr(line, "\"ok\":true") ||
        !extract_json_string(line, "nonce", nonce, sizeof(nonce))) {
        close(fd);
        return -1;
    }

    char payload[320];
    int plen = snprintf(payload, sizeof(payload), "lume-bus-v1\nairplay\n%s", nonce);
    if (plen <= 0 || (size_t)plen >= sizeof(payload)) {
        close(fd);
        return -1;
    }

    unsigned char sig[64];
    size_t sig_len = sizeof(sig);
    EVP_MD_CTX *mctx = EVP_MD_CTX_new();
    bool signed_ok = mctx &&
        EVP_DigestSignInit(mctx, NULL, NULL, NULL, app->hub_key) == 1 &&
        EVP_DigestSign(mctx, sig, &sig_len, (const unsigned char *)payload, (size_t)plen) == 1 &&
        sig_len == 64;
    if (mctx) EVP_MD_CTX_free(mctx);
    if (!signed_ok) {
        close(fd);
        return -1;
    }

    char sig_b64[128];
    EVP_EncodeBlock((unsigned char *)sig_b64, sig, 64);

    char verify_msg[320];
    snprintf(verify_msg, sizeof(verify_msg),
             "{\"v\":1,\"type\":\"auth.verify\",\"device_id\":\"airplay\",\"signature\":\"%s\"}\n",
             sig_b64);
    if (!bus_send_line(fd, verify_msg) ||
        !read_line_unix_raw(fd, wake_fd, line, sizeof(line), 2000, abort_if_inactive) ||
        !strstr(line, "\"ok\":true")) {
        close(fd);
        return -1;
    }
    return fd;
}

static uint32_t read_process_rss_mb(void) {
#if defined(__linux__)
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return 0u;
    unsigned long size_pages = 0, rss_pages = 0;
    int got = fscanf(f, "%lu %lu", &size_pages, &rss_pages);
    fclose(f);
    if (got != 2) return 0u;
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    return (uint32_t)(((uint64_t)rss_pages * (uint64_t)ps) / (1024ull * 1024ull));
#else
    return 0u;
#endif
}

static uint32_t read_process_open_fds(void) {
#if defined(__linux__)
    DIR *d = opendir("/proc/self/fd");
    if (!d) return 0u;
    uint32_t count = 0u;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] != '.') count++;
    }
    closedir(d);
    return count > 0u ? count - 1u : 0u;
#else
    return 0u;
#endif
}

static bool openssl_sha256_cb(const uint8_t *data, size_t len, uint8_t out_digest[32]) {
    if (!data || !out_digest) return false;
    unsigned int out_len = 0u;
    return EVP_Digest(data, len, out_digest, &out_len, EVP_sha256(), NULL) == 1 && out_len == 32u;
}

static bool send_contract6_heartbeat(int fd, int wake_fd, const char *state,
                                     const char *auth_strength, uint64_t idle_ms,
                                     uint32_t active_tiles, int timeout_ms) {
    if (fd < 0 || !state || !auth_strength) return false;
    char msg[320];
    int n = snprintf(
        msg, sizeof(msg),
        "{\"v\":1,\"type\":\"adapter.heartbeat\",\"adapter\":\"airplay\",\"state\":\"%s\","
        "\"auth_strength\":\"%s\",\"idle_ms\":%llu,\"rss_mb\":%u,\"open_fds\":%u,"
        "\"active_tiles\":%u}\n",
        state, auth_strength, (unsigned long long)idle_ms, (unsigned int)read_process_rss_mb(),
        (unsigned int)read_process_open_fds(), (unsigned int)active_tiles
    );
    if (n <= 0 || (size_t)n >= sizeof(msg)) return false;
    char ack[512];
    return bus_send_line(fd, msg) &&
           read_line_unix_raw(fd, wake_fd, ack, sizeof(ack), timeout_ms, false) &&
           strstr(ack, "\"ok\":true") != NULL;
}

static void *heartbeat_thread_main(void *arg) {
    airplay_app_t *app = (airplay_app_t *)arg;
    uint32_t interval_ms = app->cfg.heartbeat_interval_ms ? app->cfg.heartbeat_interval_ms : DEFAULT_HEARTBEAT_INTERVAL_MS;
    if (interval_ms < 500u) interval_ms = 500u;
    if (interval_ms > 10000u) interval_ms = 10000u;

    int fd = -1;
    bool sent_starting = false;
    uint64_t idle_since_ms = monotonic_us() / 1000ull;

    while (!atomic_load(&app->stop)) {
        pthread_mutex_lock(&app->state_mu);
        bool active_mirror = app->mirror_active && !app->session_evicted &&
                             (!app->cfg.consent_required || app->client_admitted);
        bool client_verified = app->client_pk_verified;
        pthread_mutex_unlock(&app->state_mu);
        pthread_mutex_lock(&app->video_url_mu);
        bool active_vurl = app->video_url.active && atomic_load(&app->media_admitted);
        pthread_mutex_unlock(&app->video_url_mu);

        bool active = active_mirror || active_vurl;
        /* P2-3: While active, report actual session verification state; only fall back to pin_mode when idle. */
        const char *auth_str = active
            ? (client_verified ? "cryptographic" : "none")
            : ((app->cfg.pin_mode != 0u) ? "cryptographic" : "none");
        uint32_t active_tiles = active ? 1u : 0u;
        uint64_t now_ms = monotonic_us() / 1000ull;
        uint64_t idle_ms = 0ull;
        if (active) {
            idle_since_ms = now_ms;
        } else {
            idle_ms = (now_ms >= idle_since_ms) ? (now_ms - idle_since_ms) : 0ull;
        }

        if (app->cfg.hub_socket[0] != '\0') {
            if (fd < 0) {
                fd = bus_dial_and_auth(app, app->hb_wake_pipe[0], false);
                sent_starting = false;
            }
            if (fd >= 0 && !sent_starting) {
                if (send_contract6_heartbeat(fd, app->hb_wake_pipe[0], "starting", auth_str,
                                             0ull, active_tiles, 1500)) {
                    sent_starting = true;
                } else {
                    close(fd);
                    fd = -1;
                }
            }
        }

        if (app->cfg.idle_timeout_ms > 0u && !active && idle_ms >= (uint64_t)app->cfg.idle_timeout_ms) {
            if (fd >= 0) {
                (void)send_contract6_heartbeat(fd, -1, "draining", auth_str, idle_ms, 0u, 200);
                (void)send_contract6_heartbeat(fd, -1, "stopped", auth_str, idle_ms, 0u, 200);
                close(fd);
                fd = -1;
            }
            atomic_store(&app->stop, true);
            wake_bus(app);
            wake_stdin();
            break;
        }

        if (fd >= 0) {
            const char *st = active ? "active" : "idle";
            if (!send_contract6_heartbeat(fd, app->hb_wake_pipe[0], st, auth_str,
                                          idle_ms, active_tiles, 1500)) {
                close(fd);
                fd = -1;
            }
        }

        int wait_ms = (int)interval_ms;
        if (app->cfg.idle_timeout_ms > 0u && !active) {
            uint64_t rem = ((uint64_t)app->cfg.idle_timeout_ms > idle_ms)
                ? ((uint64_t)app->cfg.idle_timeout_ms - idle_ms) : 0ull;
            if (rem < (uint64_t)wait_ms) {
                wait_ms = (int)(rem + 10ull);
            }
        }
        if (wait_ms < 50) wait_ms = 50;

        if (app->hb_wake_pipe[0] >= 0) {
            struct pollfd pfd;
            pfd.fd = app->hb_wake_pipe[0];
            pfd.events = POLLIN;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, wait_ms);
            if (pr > 0 && (pfd.revents & POLLIN)) {
                char drain[64];
                while (read(app->hb_wake_pipe[0], drain, sizeof(drain)) > 0) {}
            }
        } else {
            sleep_ms((unsigned int)wait_ms);
        }
    }

    if (fd >= 0) {
        const char *auth_str = (app->cfg.pin_mode != 0u) ? "cryptographic" : "none";
        uint64_t now_ms = monotonic_us() / 1000ull;
        uint64_t idle_ms = (now_ms >= idle_since_ms) ? (now_ms - idle_since_ms) : 0ull;
        (void)send_contract6_heartbeat(fd, -1, "draining", auth_str, idle_ms, 0u, 200);
        (void)send_contract6_heartbeat(fd, -1, "stopped", auth_str, idle_ms, 0u, 200);
        close(fd);
    }
    return NULL;
}

static void run_bus_session(airplay_app_t *app) {
    int fd = bus_dial_and_auth(app, app->bus_wake_pipe[0], true);
    if (fd < 0) return;

    char line[2048];

    pthread_mutex_lock(&app->state_mu);
    int w = app->mirror_width > 0 ? app->mirror_width : app->cfg.width;
    int h = app->mirror_height > 0 ? app->mirror_height : app->cfg.height;
    pthread_mutex_unlock(&app->state_mu);
    int sent_w = w;
    int sent_h = h;

    char attach_msg[384];
    snprintf(attach_msg, sizeof(attach_msg),
             "{\"v\":1,\"type\":\"source.attach\",\"tile_id\":%u,\"kind\":\"ios\","
             "\"label\":\"AirPlay\",\"width\":%d,\"height\":%d,\"online\":true}\n",
             app->cfg.tile_id, w, h);
    if (!bus_send_line(fd, attach_msg) ||
        !read_line_unix(fd, app->bus_wake_pipe[0], line, sizeof(line), 2000) ||
        !strstr(line, "\"ok\":true")) {
        close(fd);
        return;
    }

    while (!atomic_load(&app->stop)) {
        pthread_mutex_lock(&app->state_mu);
        bool active = app->mirror_active && !app->session_evicted &&
                      (!app->cfg.consent_required || app->client_admitted);
        int cur_w = app->mirror_width;
        int cur_h = app->mirror_height;
        pthread_mutex_unlock(&app->state_mu);
        if (!active) break;

        if (!read_line_unix(fd, app->bus_wake_pipe[0], line, sizeof(line), 2500)) {
            break;
        }
        if (strstr(line, "\"type\":\"source.ping\"")) {
            char reply[160];
            if (cur_w > 0 && cur_h > 0 && (cur_w != sent_w || cur_h != sent_h)) {
                snprintf(reply, sizeof(reply),
                         "{\"v\":1,\"type\":\"ack\",\"ok\":true,\"size\":{\"width\":%d,\"height\":%d}}\n",
                         cur_w, cur_h);
                sent_w = cur_w;
                sent_h = cur_h;
            } else {
                snprintf(reply, sizeof(reply), "{\"v\":1,\"type\":\"ack\",\"ok\":true}\n");
            }
            if (!bus_send_line(fd, reply)) break;
        } else if (strstr(line, "\"type\":\"tile.qos\"")) {
            bool hidden = strstr(line, "\"visibility\":\"hidden\"") != NULL;
            bool was_hidden = atomic_exchange(&app->tile_hidden, hidden);
            if (was_hidden && !hidden && atomic_load(&app->media_admitted)) {
                pthread_mutex_lock(&app->media_mu);
                if (atomic_load(&app->media_admitted) &&
                    (app->need_irap || (!lume_airplay_lmt_is_connected(&app->lmt_tx) && app->media_fd < 0))) {
                    try_replay_cached_gop_locked(app);
                }
                pthread_mutex_unlock(&app->media_mu);
            }
            if (!bus_send_line(fd, "{\"v\":1,\"type\":\"ack\",\"ok\":true}\n")) break;
        } else if (strstr(line, "\"type\":\"source.evict\"")) {
            (void)bus_send_line(fd, "{\"v\":1,\"type\":\"ack\",\"ok\":true}\n");
            pthread_mutex_lock(&app->state_mu);
            app->session_evicted = true;
            app->mirror_active = false;
            app->client_admitted = false;
            app->client_pk_verified = false;
            app->client_event_emitted = false;
            app->verified_pk_fp[0] = '\0';
            lume_airplay_staged_trust_clear(&app->staged_trust);
            app->conn_epoch++;
            atomic_store(&app->active_epoch, app->conn_epoch);
            atomic_store(&app->media_admitted, false);
            pthread_mutex_lock(&app->media_mu);
            app->media_port = 0;
            close_media_locked(app);
            lume_gop_cache_clear(&app->gop_cache);
            app->cached_params_len = 0;
            app->need_irap = true;
            pthread_mutex_unlock(&app->media_mu);
            pthread_mutex_unlock(&app->state_mu);
            pthread_mutex_lock(&app->audio_mu);
            lume_airplay_audio_on_flush(&app->audio);
            pthread_mutex_unlock(&app->audio_mu);
            pthread_mutex_lock(&app->video_url_mu);
            lume_airplay_video_url_reset(&app->video_url);
            pthread_mutex_unlock(&app->video_url_mu);
            emit_json_line(app, "{\"event\":\"evicted\"}");
            /* Cleanly terminate the receiver process so the displaced RAOP/RTSP TCP session
             * closes immediately and can never re-attach in a FIFO eviction storm. */
            atomic_store(&app->stop, true);
            wake_stdin();
            wake_bus(app);
            wake_hb();
            break;
        } else {
            /* lumehub already enforces view-only rejection for TileKindIOS without physical HID. */
            if (!bus_send_line(fd, "{\"v\":1,\"type\":\"ack\",\"ok\":true}\n")) break;
        }
    }

    close(fd);
}

static void *bus_thread_main(void *arg) {
    airplay_app_t *app = (airplay_app_t *)arg;
    while (!atomic_load(&app->stop)) {
        pthread_mutex_lock(&app->state_mu);
        while (!atomic_load(&app->stop) &&
               !(app->mirror_active && !app->session_evicted &&
                 (!app->cfg.consent_required || app->client_admitted))) {
            pthread_cond_wait(&app->state_cv, &app->state_mu);
        }
        bool active = app->mirror_active && !app->session_evicted &&
                      (!app->cfg.consent_required || app->client_admitted);
        pthread_mutex_unlock(&app->state_mu);
        if (atomic_load(&app->stop)) break;
        if (!active) continue;

        run_bus_session(app);
        if (!atomic_load(&app->stop)) {
            pthread_mutex_lock(&app->state_mu);
            bool still_active = app->mirror_active && !app->session_evicted &&
                                (!app->cfg.consent_required || app->client_admitted);
            pthread_mutex_unlock(&app->state_mu);
            if (still_active) {
                sleep_ms(250);
            }
        }
    }
    return NULL;
}

static void revoke_active_session(airplay_app_t *app, bool emit_disconnected) {
    pthread_mutex_lock(&app->state_mu);
    app->client_admitted = false;
    app->mirror_active = false;
    app->client_pk_verified = false;
    app->client_event_emitted = false;
    app->verified_pk_fp[0] = '\0';
    lume_airplay_staged_trust_clear(&app->staged_trust);
    app->conn_epoch++;
    atomic_store(&app->active_epoch, app->conn_epoch);
    atomic_store(&app->media_admitted, false);
    pthread_mutex_lock(&app->media_mu);
    app->media_port = 0;
    close_media_locked(app);
    lume_gop_cache_clear(&app->gop_cache);
    app->cached_params_len = 0;
    app->need_irap = true;
    pthread_mutex_unlock(&app->media_mu);
    pthread_mutex_unlock(&app->state_mu);
    pthread_mutex_lock(&app->audio_mu);
    lume_airplay_audio_on_flush(&app->audio);
    pthread_mutex_unlock(&app->audio_mu);
    pthread_mutex_lock(&app->video_url_mu);
    lume_airplay_video_url_reset(&app->video_url);
    pthread_mutex_unlock(&app->video_url_mu);
    if (emit_disconnected) {
        emit_json_line(app, "{\"event\":\"disconnected\"}");
    }
    wake_bus(app);
    wake_hb();
}

static void handle_stdin_line(airplay_app_t *app, const char *line, bool *should_quit) {
    uint16_t port = 0;
    uint64_t admit_epoch = 0;
    bool admit_remember = false;
    char sock_path[512];
    char revoke_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u];
    if (lume_airplay_parse_port_cmd(line, &port)) {
        pthread_mutex_lock(&app->state_mu);
        bool active = app->mirror_active && !app->session_evicted;
        pthread_mutex_unlock(&app->state_mu);

        pthread_mutex_lock(&app->media_mu);
        if (app->media_port != port) {
            app->media_port = port;
            close_tcp_media_locked(app);
            app->need_irap = true;
        }
        if (port != 0 && active && atomic_load(&app->media_admitted)) {
            try_replay_cached_gop_locked(app);
        }
        pthread_mutex_unlock(&app->media_mu);
    } else if (lume_airplay_parse_media_sock_cmd(line, sock_path, sizeof(sock_path))) {
        pthread_mutex_lock(&app->state_mu);
        bool active = app->mirror_active && !app->session_evicted;
        pthread_mutex_unlock(&app->state_mu);

        pthread_mutex_lock(&app->media_mu);
        if (strcmp(app->media_socket, sock_path) != 0) {
            snprintf(app->media_socket, sizeof(app->media_socket), "%s", sock_path);
            lume_airplay_lmt_close(&app->lmt_tx);
            app->last_lmt_retry_ms = 0ull;
            app->need_irap = true;
        }
        if (sock_path[0] != '\0' && active && atomic_load(&app->media_admitted)) {
            try_replay_cached_gop_locked(app);
        }
        pthread_mutex_unlock(&app->media_mu);
    } else if (lume_airplay_audio_parse_sock_cmd(line, sock_path, sizeof(sock_path))) {
        pthread_mutex_lock(&app->audio_mu);
        (void)lume_airplay_audio_set_socket(&app->audio, sock_path);
        pthread_mutex_unlock(&app->audio_mu);
    } else if (lume_airplay_video_url_parse_sock_cmd(line, sock_path, sizeof(sock_path))) {
        pthread_mutex_lock(&app->video_url_mu);
        (void)lume_airplay_video_url_set_socket(&app->video_url, sock_path);
        pthread_mutex_unlock(&app->video_url_mu);
    } else if (lume_airplay_parse_revoke_pk_cmd(line, revoke_fp)) {
        pthread_mutex_lock(&app->trusted_mu);
        (void)lume_airplay_trusted_revoke_fp(&app->trusted_clients, revoke_fp, NULL);
        pthread_mutex_unlock(&app->trusted_mu);
        bool revoke_live = false;
        pthread_mutex_lock(&app->state_mu);
        if (app->staged_trust.active && strcmp(app->staged_trust.pk_fp, revoke_fp) == 0) {
            lume_airplay_staged_trust_clear(&app->staged_trust);
        }
        if (app->client_pk_verified && strcmp(app->verified_pk_fp, revoke_fp) == 0) {
            revoke_live = true;
        }
        pthread_mutex_unlock(&app->state_mu);
        if (revoke_live) {
            revoke_active_session(app, true);
        }
    } else if (lume_airplay_parse_clear_trusted_cmd(line)) {
        pthread_mutex_lock(&app->trusted_mu);
        lume_airplay_trusted_clear(&app->trusted_clients);
        pthread_mutex_unlock(&app->trusted_mu);
        bool revoke_live = false;
        pthread_mutex_lock(&app->state_mu);
        lume_airplay_staged_trust_clear(&app->staged_trust);
        if (app->client_pk_verified) {
            revoke_live = true;
        }
        pthread_mutex_unlock(&app->state_mu);
        if (revoke_live) {
            revoke_active_session(app, true);
        }
    } else if (lume_airplay_parse_admit_cmd(line, &admit_epoch, &admit_remember)) {
        bool admitted_now = false;
        bool active = false;
        lume_airplay_staged_trust_t commit_copy;
        memset(&commit_copy, 0, sizeof(commit_copy));
        pthread_mutex_lock(&app->state_mu);
        if (!app->session_evicted && admit_epoch == app->conn_epoch) {
            if (admit_remember && app->cfg.pin_mode == 1u &&
                app->client_pk_verified && app->staged_trust.active &&
                app->staged_trust.epoch == admit_epoch) {
                commit_copy = app->staged_trust;
            }
            /* Plain ADMIT discards staged key; ADMIT_REMEMBER persists commit_copy below. */
            lume_airplay_staged_trust_clear(&app->staged_trust);
            app->client_admitted = true;
            atomic_store(&app->media_admitted, true);
            active = app->mirror_active;
            admitted_now = true;
        }
        pthread_mutex_unlock(&app->state_mu);
        if (admitted_now) {
            if (commit_copy.active) {
                pthread_mutex_lock(&app->trusted_mu);
                (void)lume_airplay_staged_trust_commit_on_admit(
                    &app->trusted_clients, &commit_copy, admit_epoch, true);
                pthread_mutex_unlock(&app->trusted_mu);
            }
            wake_bus(app);
            wake_hb();
            pthread_mutex_lock(&app->media_mu);
            if (active && (app->media_socket[0] != '\0' || app->media_port != 0) &&
                atomic_load(&app->media_admitted) &&
                atomic_load(&app->active_epoch) == admit_epoch) {
                try_replay_cached_gop_locked(app);
            }
            pthread_mutex_unlock(&app->media_mu);
            pthread_mutex_lock(&app->video_url_mu);
            if (atomic_load(&app->media_admitted) &&
                atomic_load(&app->active_epoch) == admit_epoch) {
                (void)lume_airplay_video_url_on_admitted(&app->video_url, admit_epoch);
            }
            pthread_mutex_unlock(&app->video_url_mu);
        }
    } else if (strcmp(line, "REJECT") == 0) {
        revoke_active_session(app, false);
        /* Close the refused client's connections too: left open, it would keep holding the one client
         * slot and every other device would be answered 409. */
        pthread_mutex_lock(&app->raop_mu);
        if (app->raop) raop_remove_known_connections(app->raop);
        pthread_mutex_unlock(&app->raop_mu);
    } else if (strncmp(line, "QUIT", 4) == 0) {
        *should_quit = true;
    }
}

static void *stdin_thread_main(void *arg) {
    airplay_app_t *app = (airplay_app_t *)arg;
    char line[600];
    size_t pos = 0;
    bool should_quit = false;

    while (!atomic_load(&app->stop) && !should_quit) {
        struct pollfd pfds[2];
        pfds[0].fd = STDIN_FILENO;
        pfds[0].events = POLLIN;
        pfds[1].fd = app->stdin_wake_pipe[0];
        pfds[1].events = POLLIN;
        int nfds = (app->stdin_wake_pipe[0] >= 0) ? 2 : 1;
        int r = poll(pfds, (nfds_t)nfds, 250);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) continue;
        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            char drain[64];
            while (read(app->stdin_wake_pipe[0], drain, sizeof(drain)) > 0) {}
            if (atomic_load(&app->stop)) break;
        }
        if (pfds[0].revents & POLLNVAL) {
            break;
        }
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            char buf[128];
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break; /* EOF shuts down cleanly so no orphan process outlives LumeBox. */
            }
            for (ssize_t i = 0; i < n; i++) {
                if (buf[i] == '\n') {
                    line[pos] = '\0';
                    handle_stdin_line(app, line, &should_quit);
                    pos = 0;
                    if (should_quit) break;
                } else if (buf[i] != '\r' && pos + 1 < sizeof(line)) {
                    line[pos++] = buf[i];
                }
            }
        }
    }
    atomic_store(&app->stop, true);
    wake_bus(app);
    wake_hb();
    return NULL;
}

/* --- UxPlay RAOP callbacks (every slot non-NULL) --- */

static void cb_log(void *cls, int level, const char *msg) {
    (void)cls;
    if (level <= LOGGER_WARNING && msg) {
        fprintf(stderr, "[airplay:%d] %s\n", level, msg);
        fflush(stderr);
    }
}

static void cb_audio_process(void *cls, raop_ntp_t *ntp, audio_decode_struct *data) {
    (void)ntp;
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || !data || !data->data || data->data_len <= 0) return;
    if (atomic_load(&app->stop)) return;

    pthread_mutex_lock(&app->state_mu);
    bool evicted = app->session_evicted;
    uint64_t expected_epoch = app->conn_epoch;
    pthread_mutex_unlock(&app->state_mu);
    if (evicted) return;

    pthread_mutex_lock(&app->audio_mu);
    /* Re-verify consent and session epoch inside audio_mu (the send lock) so a concurrent
     * revoke/evict/session-switch flush cannot be raced by a pre-lock admission snapshot. */
    if (atomic_load(&app->stop) || atomic_load(&app->active_epoch) != expected_epoch) {
        pthread_mutex_unlock(&app->audio_mu);
        return;
    }
    bool admitted = atomic_load(&app->media_admitted);
    (void)lume_airplay_audio_process(
        &app->audio, data->ct, data->data, (size_t)data->data_len,
        data->ntp_time_local, admitted);
    pthread_mutex_unlock(&app->audio_mu);
}

static void set_mirror_state(airplay_app_t *app, bool active, int w, int h);

static void cb_video_process(void *cls, raop_ntp_t *ntp, video_decode_struct *data) {
    (void)ntp;
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || !data || !data->data || data->data_len <= 0) return;
    if (atomic_load(&app->stop)) return;

    pthread_mutex_lock(&app->state_mu);
    bool evicted = app->session_evicted;
    bool active = app->mirror_active;
    pthread_mutex_unlock(&app->state_mu);
    if (evicted) return;
    if (!active) {
        set_mirror_state(app, true, app->cfg.width, app->cfg.height);
    }

    uint8_t codec = data->is_h265 ? LUME_LAU1_CODEC_H265 : LUME_LAU1_CODEC_H264;
    size_t len = (size_t)data->data_len;
    bool has_params = lume_lau1_has_param_sets(codec, data->data, len);
    bool has_vcl = lume_lau1_has_vcl(codec, data->data, len);
    bool irap = lume_lau1_detect_irap(codec, data->data, len);
    uint64_t capture_ts_us = monotonic_us();
    uint64_t media_pts_us = lume_airplay_ntp_to_monotonic_us(data->ntp_time_local);

    pthread_mutex_lock(&app->media_mu);
    if (has_params) {
        uint8_t tmp_params[LUME_AIRPLAY_MAX_PARAMS_BYTES];
        size_t plen = 0;
        if (lume_lau1_extract_param_sets(codec, data->data, len, tmp_params,
                                         sizeof(tmp_params), &plen)) {
            memcpy(app->cached_params, tmp_params, plen);
            app->cached_params_len = plen;
            app->cached_params_codec = codec;
        }
    }
    /* Non-VCL packets (SPS/PPS/SEI only) are cached above and prepended onto the next IRAP slice. */
    if (!has_vcl) {
        pthread_mutex_unlock(&app->media_mu);
        return;
    }

    const uint8_t *send_buf = data->data;
    size_t send_len = len;
    if (irap) {
        bool prepend_params = (!has_params && app->cached_params_len > 0 && app->cached_params_codec == codec);
        if (lume_gop_cache_set_irap_pts(&app->gop_cache, codec, capture_ts_us, media_pts_us,
                                        prepend_params ? app->cached_params : NULL,
                                        prepend_params ? app->cached_params_len : 0u,
                                        data->data, len)) {
            send_buf = app->gop_cache.frames[0].data;
            send_len = app->gop_cache.frames[0].len;
        }
    }

    /* Fail-closed consent gate: cache latest IRAP/params while awaiting wearer approval,
     * but never connect or emit any D2/LAU1 media packet until ADMIT has been granted. */
    if (!atomic_load(&app->media_admitted)) {
        if (!irap) {
            lume_gop_cache_append_pframe_pts(&app->gop_cache, codec, capture_ts_us, media_pts_us,
                                             data->data, len);
        }
        close_media_locked(app);
        app->need_irap = true;
        pthread_mutex_unlock(&app->media_mu);
        return;
    }

    /* Keep forwarding to the local decoder even while the tile is off-axis (tile_hidden):
     * AirPlay Mirroring is already decrypted locally and has no IDR/PLI feedback, so pausing
     * P-frames would break the H.264/H.265 DPB chain when the wearer turns back to the screen.
     * LumeFramePool supersedes unconsumed hidden frames in O(1) without GPU import. */
    if (!ensure_any_media_connected_locked(app, codec)) {
        if (!irap) {
            lume_gop_cache_append_pframe_pts(&app->gop_cache, codec, capture_ts_us, media_pts_us,
                                             data->data, len);
        }
        pthread_mutex_unlock(&app->media_mu);
        return;
    }
    if (app->need_irap && !irap) {
        if (app->gop_cache.count > 0) {
            try_replay_cached_gop_locked(app);
        }
        if (app->need_irap) {
            pthread_mutex_unlock(&app->media_mu);
            return;
        }
    }

    if (send_media_frame_locked(app, codec, irap, capture_ts_us, media_pts_us, send_buf, send_len)) {
        if (irap) {
            app->need_irap = false;
        }
        /* Live stream is running: keep only index 0 (latest IRAP) for fallback reconnects. */
        if (app->gop_cache.count > 0) {
            lume_gop_cache_clear_tail(&app->gop_cache);
            app->gop_cache.tail_dropped = true;
        }
    } else if (irap) {
        app->need_irap = true;
    } else {
        app->gop_cache.tail_dropped = true;
        lume_gop_cache_clear_tail(&app->gop_cache);
    }
    pthread_mutex_unlock(&app->media_mu);
}

static void set_mirror_state(airplay_app_t *app, bool active, int w, int h) {
    pthread_mutex_lock(&app->state_mu);
    if (active && app->session_evicted) {
        pthread_mutex_unlock(&app->state_mu);
        return;
    }
    bool was_active = app->mirror_active;
    app->mirror_active = active;
    if (w > 0 && h > 0) {
        app->mirror_width = w;
        app->mirror_height = h;
    }
    if (active && !was_active) {
        pthread_mutex_lock(&app->media_mu);
        app->stream_id++;
        app->frame_seq = 0;
        app->need_irap = true;
        lume_gop_cache_clear(&app->gop_cache);
        app->cached_params_len = 0;
        pthread_mutex_unlock(&app->media_mu);
    } else if (!active && was_active) {
        pthread_mutex_lock(&app->media_mu);
        close_media_locked(app);
        lume_gop_cache_clear(&app->gop_cache);
        app->cached_params_len = 0;
        pthread_mutex_unlock(&app->media_mu);
    }
    pthread_mutex_unlock(&app->state_mu);
    wake_bus(app);
}

static uint64_t reset_client_consent(airplay_app_t *app, bool clear_evicted, bool allow_open_admit) {
    pthread_mutex_lock(&app->state_mu);
    app->conn_epoch++;
    uint64_t ep = app->conn_epoch;
    atomic_store(&app->active_epoch, ep);
    if (clear_evicted) {
        app->session_evicted = false;
    }
    app->client_pk_verified = false;
    app->verified_pk_fp[0] = '\0';
    app->client_event_emitted = false;
    lume_airplay_staged_trust_clear(&app->staged_trust);
    /* On disconnect/teardown (allow_open_admit == false), ALWAYS revoke media admission —
     * even in open mode — because UxPlay invokes conn_destroy BEFORE raop_rtp_destroy stops
     * the old audio RTP thread (raop.c:552-572). */
    app->client_admitted = allow_open_admit && !app->cfg.consent_required;
    pthread_mutex_lock(&app->audio_mu);
    atomic_store(&app->media_admitted, app->client_admitted);
    app->audio_teardown_flush_pending = !allow_open_admit;
    lume_airplay_audio_on_flush(&app->audio);
    pthread_mutex_unlock(&app->audio_mu);
    if (app->cfg.consent_required || !allow_open_admit) {
        pthread_mutex_lock(&app->media_mu);
        close_media_locked(app);
        lume_gop_cache_clear(&app->gop_cache);
        app->cached_params_len = 0;
        app->need_irap = true;
        pthread_mutex_unlock(&app->media_mu);
    }
    pthread_mutex_unlock(&app->state_mu);
    if (app->cfg.consent_required || !allow_open_admit) {
        pthread_mutex_lock(&app->video_url_mu);
        lume_airplay_video_url_reset(&app->video_url);
        pthread_mutex_unlock(&app->video_url_mu);
    }
    wake_bus(app);
    wake_hb();
    return ep;
}

static void cb_conn_init(void *cls) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || atomic_load(&app->stop)) return;
    /* Called once a connection has identified itself as a client, never on a bare TCP accept (patch 0002).
     * P2-1: Do NOT tear down an active admitted mirroring or video-URL session for a further connection. */
    pthread_mutex_lock(&app->state_mu);
    bool mirror_busy = app->mirror_active && !app->session_evicted &&
                       (!app->cfg.consent_required || app->client_admitted);
    pthread_mutex_unlock(&app->state_mu);
    pthread_mutex_lock(&app->video_url_mu);
    bool vurl_busy = app->video_url.active && atomic_load(&app->media_admitted);
    pthread_mutex_unlock(&app->video_url_mu);
    if (mirror_busy || vurl_busy) {
        return;
    }
    uint64_t ep = reset_client_consent(app, true, true);
    char msg[96];
    snprintf(msg, sizeof(msg), "{\"event\":\"connected\",\"epoch\":%llu}", (unsigned long long)ep);
    emit_json_line(app, msg);
}

static void cb_conn_destroy(void *cls) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || atomic_load(&app->stop)) return;
    /* Block media sending BEFORE UxPlay stops the old RTP threads in raop.c:562-572;
     * final post-stop flush runs in cb_video_flush (raop.c:575). */
    (void)reset_client_consent(app, false, false);
    set_mirror_state(app, false, 0, 0);
    emit_json_line(app, "{\"event\":\"disconnected\"}");
}

static void cb_video_reset(void *cls, reset_type_t rt) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || atomic_load(&app->stop)) return;
    if (rt == RESET_TYPE_RTP_SHUTDOWN || rt == RESET_TYPE_NOHOLD) {
        (void)reset_client_consent(app, false, false);
        set_mirror_state(app, false, 0, 0);
        emit_json_line(app, "{\"event\":\"disconnected\"}");
    }
}

static int cb_video_size(void *cls, video_codec_t codec, unsigned short ws, unsigned short hs,
                         unsigned short xo, unsigned short yo, unsigned short w, unsigned short h) {
    (void)xo; (void)yo;
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || atomic_load(&app->stop)) return 0;
    pthread_mutex_lock(&app->state_mu);
    bool evicted = app->session_evicted;
    uint64_t ep = app->conn_epoch;
    if (!evicted && ep == 0) {
        app->conn_epoch = 1;
        atomic_store(&app->active_epoch, 1);
        ep = 1;
    }
    pthread_mutex_unlock(&app->state_mu);
    if (evicted) return 0;

    int eff_w = (w > 0) ? (int)w : (int)ws;
    int eff_h = (h > 0) ? (int)h : (int)hs;
    if (eff_w <= 0) eff_w = app->cfg.width;
    if (eff_h <= 0) eff_h = app->cfg.height;
    set_mirror_state(app, true, eff_w, eff_h);

    char msg[224];
    const char *cname = (codec == VIDEO_CODEC_H265) ? "h265" : "h264";
    snprintf(msg, sizeof(msg),
             "{\"event\":\"resized\",\"epoch\":%llu,\"width\":%d,\"height\":%d,\"codec\":\"%s\"}",
             (unsigned long long)ep, eff_w, eff_h, cname);
    emit_json_line(app, msg);
    return 0;
}

static void cb_mirror_running(void *cls, bool running) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || atomic_load(&app->stop)) return;
    if (!running) {
        set_mirror_state(app, false, 0, 0);
    }
}

static void cb_report_client(void *cls, char *did, char *model, char *name, bool *admit) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (admit) *admit = true;
    if (!app || atomic_load(&app->stop)) return;

    /* Unverified open-LAN client (pin_mode == 0): always emit auth_strength = "none".
     * PIN-verified clients arrive exclusively via cb_register_client after UxPlay verifies
     * pair-verify step 2 (STATUS_FINISHED). */
    uint64_t ep = reset_client_consent(app, true, true);
    pthread_mutex_lock(&app->state_mu);
    app->client_event_emitted = true;
    pthread_mutex_unlock(&app->state_mu);

    char esc_did[128] = {0};
    char esc_name[128] = {0};
    char esc_model[128] = {0};
    if (did) lume_airplay_json_escape(esc_did, sizeof(esc_did), did, strlen(did));
    if (name) lume_airplay_json_escape(esc_name, sizeof(esc_name), name, strlen(name));
    if (model) lume_airplay_json_escape(esc_model, sizeof(esc_model), model, strlen(model));

    char msg[576];
    snprintf(msg, sizeof(msg),
             "{\"event\":\"client\",\"epoch\":%llu,\"did\":\"%s\",\"name\":\"%s\","
             "\"model\":\"%s\",\"auth_strength\":\"none\"}",
             (unsigned long long)ep, esc_did, esc_name, esc_model);
    emit_json_line(app, msg);
}

static void cb_display_pin(void *cls, char *pin) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || atomic_load(&app->stop)) return;
    char esc[32] = {0};
    if (pin) lume_airplay_json_escape(esc, sizeof(esc), pin, strlen(pin));
    char msg[96];
    snprintf(msg, sizeof(msg), "{\"event\":\"pin\",\"code\":\"%s\"}", esc);
    emit_json_line(app, msg);
}

static void cb_video_pause(void *cls) { (void)cls; }
static void cb_video_resume(void *cls) { (void)cls; }
static void cb_conn_feedback(void *cls) { (void)cls; }
static void cb_conn_reset(void *cls, int reason) { (void)cls; (void)reason; }
static void cb_audio_flush(void *cls) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || atomic_load(&app->stop)) return;
    pthread_mutex_lock(&app->audio_mu);
    lume_airplay_audio_on_flush(&app->audio);
    pthread_mutex_unlock(&app->audio_mu);
}
static void cb_video_flush(void *cls) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || atomic_load(&app->stop)) return;
    /* UxPlay invokes video_flush on every conn_destroy — including unnotified bystander
     * connections where patch 0002 suppressed cb_conn_destroy (raop.c:552-576). Flush
     * audio ONLY when a real session teardown requested the post-join cleanup. */
    pthread_mutex_lock(&app->audio_mu);
    if (app->audio_teardown_flush_pending && !atomic_load(&app->media_admitted)) {
        app->audio_teardown_flush_pending = false;
        lume_airplay_audio_on_flush(&app->audio);
    }
    pthread_mutex_unlock(&app->audio_mu);
}
static double cb_audio_set_client_volume(void *cls) { (void)cls; return 0.0; }
static void cb_audio_set_volume(void *cls, float vol) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || atomic_load(&app->stop)) return;
    pthread_mutex_lock(&app->audio_mu);
    lume_airplay_audio_on_volume(&app->audio, vol);
    pthread_mutex_unlock(&app->audio_mu);
}
static void cb_audio_set_metadata(void *cls, const void *b, int l) { (void)cls; (void)b; (void)l; }
static void cb_audio_set_coverart(void *cls, const void *b, int l) { (void)cls; (void)b; (void)l; }
static void cb_audio_stop_coverart(void *cls) { (void)cls; }
static void cb_audio_remote_id(void *cls, const char *a, const char *b) { (void)cls; (void)a; (void)b; }
static void cb_audio_progress(void *cls, uint32_t *a, uint32_t *b, uint32_t *c) { (void)cls; (void)a; (void)b; (void)c; }
static void cb_audio_format(void *cls, unsigned char *ct, unsigned short *spf, bool *u, bool *m, uint64_t *af) {
    (void)u; (void)m;
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || atomic_load(&app->stop)) return;
    pthread_mutex_lock(&app->state_mu);
    bool open_readmit = !app->session_evicted && !app->cfg.consent_required;
    if (open_readmit && !app->client_admitted) {
        app->client_admitted = true;
    }
    pthread_mutex_lock(&app->audio_mu);
    if (open_readmit) {
        app->audio_teardown_flush_pending = false;
        atomic_store(&app->media_admitted, true);
    }
    lume_airplay_audio_on_format(&app->audio, ct ? *ct : 0u, spf ? *spf : 0u, af ? *af : 0ull);
    pthread_mutex_unlock(&app->audio_mu);
    pthread_mutex_unlock(&app->state_mu);
}
static void cb_register_client(void *cls, const char *did, const char *pk_str, const char *name) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || !pk_str || atomic_load(&app->stop)) return;
    /* P0-1 + P1-1: Patched UxPlay invokes cb_register_client ONLY after pair-verify step 2
     * Ed25519 signature verification reached STATUS_FINISHED (never unauthenticated).
     * Stage the verified key in memory only — disk persistence occurs ONLY when the wearer
     * explicitly confirms ALLOW_REMEMBER (`ADMIT_REMEMBER <epoch>`). */
    char pk_fp[LUME_AIRPLAY_PK_FP_HEX_LEN + 1u] = {0};
    if (!lume_airplay_compute_pk_fp(openssl_sha256_cb, pk_str, pk_fp, NULL)) {
        return;
    }

    uint64_t ep = reset_client_consent(app, true, true);
    pthread_mutex_lock(&app->state_mu);
    app->client_pk_verified = true;
    app->client_event_emitted = true;
    memcpy(app->verified_pk_fp, pk_fp, sizeof(app->verified_pk_fp));
    if (app->cfg.pin_mode == 1u) {
        (void)lume_airplay_staged_trust_set(
            &app->staged_trust, openssl_sha256_cb, ep, pk_str, did, name, NULL);
    }
    pthread_mutex_unlock(&app->state_mu);
    wake_hb();

    char esc_did[128] = {0};
    char esc_name[128] = {0};
    if (did) lume_airplay_json_escape(esc_did, sizeof(esc_did), did, strlen(did));
    if (name) lume_airplay_json_escape(esc_name, sizeof(esc_name), name, strlen(name));
    char msg[640];
    snprintf(msg, sizeof(msg),
             "{\"event\":\"client_verified\",\"epoch\":%llu,\"pk_fp\":\"%s\","
             "\"did\":\"%s\",\"name\":\"%s\",\"auth_strength\":\"cryptographic\"}",
             (unsigned long long)ep, pk_fp, esc_did, esc_name);
    emit_json_line(app, msg);
}
static bool cb_check_register(void *cls, const char *pk_str) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || !pk_str || atomic_load(&app->stop)) return false;
    /* Read-only trusted-key lookup (never mutates global auth state!). Only pin_mode == 1
     * permits returning pair-verify without fresh PIN. */
    if (app->cfg.pin_mode != 1u) return false;

    pthread_mutex_lock(&app->trusted_mu);
    bool known = lume_airplay_trusted_check_pk(&app->trusted_clients, pk_str, NULL);
    pthread_mutex_unlock(&app->trusted_mu);
    return known;
}
static const char *cb_passwd(void *cls, int *len) { (void)cls; if (len) *len = 0; return ""; }
static void cb_export_dacp(void *cls, const char *a, const char *b) { (void)cls; (void)a; (void)b; }

static uint64_t current_valid_epoch(airplay_app_t *app, bool *evicted_out) {
    pthread_mutex_lock(&app->state_mu);
    bool ev = app->session_evicted;
    uint64_t ep = app->conn_epoch;
    if (!ev && ep == 0u) {
        app->conn_epoch = 1u;
        atomic_store(&app->active_epoch, 1u);
        ep = 1u;
    }
    pthread_mutex_unlock(&app->state_mu);
    if (evicted_out) *evicted_out = ev;
    return ep;
}

static void cb_on_play(void *cls, const char *loc, const float pos) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || app->cfg.no_video_url || atomic_load(&app->stop)) return;
    bool evicted = false;
    uint64_t ep = current_valid_epoch(app, &evicted);
    if (evicted) return;
    bool admitted = atomic_load(&app->media_admitted);
    /* P2-7: Standalone AirPlay Video push before client identification still needs a
     * non-rememberable prompt on Android/Hub without leaking or forwarding the URL. */
    if (!admitted) {
        bool emit_prompt = false;
        pthread_mutex_lock(&app->state_mu);
        if (!app->session_evicted && app->conn_epoch == ep && !app->client_event_emitted) {
            app->client_event_emitted = true;
            emit_prompt = true;
        }
        pthread_mutex_unlock(&app->state_mu);
        if (emit_prompt) {
            char msg[160];
            snprintf(msg, sizeof(msg),
                     "{\"event\":\"client\",\"epoch\":%llu,\"did\":\"\",\"name\":\"AirPlay Video\","
                     "\"model\":\"\",\"auth_strength\":\"none\"}",
                     (unsigned long long)ep);
            emit_json_line(app, msg);
        }
    }
    pthread_mutex_lock(&app->video_url_mu);
    (void)lume_airplay_video_url_on_play(&app->video_url, loc, pos, ep, admitted);
    pthread_mutex_unlock(&app->video_url_mu);
}

static void cb_on_scrub(void *cls, const float pos) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || app->cfg.no_video_url || atomic_load(&app->stop)) return;
    bool evicted = false;
    uint64_t ep = current_valid_epoch(app, &evicted);
    if (evicted) return;
    bool admitted = atomic_load(&app->media_admitted);
    pthread_mutex_lock(&app->video_url_mu);
    (void)lume_airplay_video_url_on_scrub(&app->video_url, pos, ep, admitted);
    pthread_mutex_unlock(&app->video_url_mu);
}

static void cb_on_rate(void *cls, const float rate) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || app->cfg.no_video_url || atomic_load(&app->stop)) return;
    bool evicted = false;
    uint64_t ep = current_valid_epoch(app, &evicted);
    if (evicted) return;
    bool admitted = atomic_load(&app->media_admitted);
    pthread_mutex_lock(&app->video_url_mu);
    (void)lume_airplay_video_url_on_rate(&app->video_url, rate, ep, admitted);
    pthread_mutex_unlock(&app->video_url_mu);
}

static void cb_on_stop(void *cls) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!app || app->cfg.no_video_url || atomic_load(&app->stop)) return;
    bool evicted = false;
    uint64_t ep = current_valid_epoch(app, &evicted);
    bool admitted = !evicted && atomic_load(&app->media_admitted);
    pthread_mutex_lock(&app->video_url_mu);
    (void)lume_airplay_video_url_on_stop(&app->video_url, ep, admitted);
    pthread_mutex_unlock(&app->video_url_mu);
}

static void cb_on_info(void *cls, playback_info_t *info) {
    airplay_app_t *app = (airplay_app_t *)cls;
    if (!info) return;
    memset(info, 0, sizeof(*info));
    if (!app || app->cfg.no_video_url) {
        info->position = -1.0;
        return;
    }
    double dur = 0.0, pos = -1.0;
    float rate = 0.0f;
    bool ready = false;
    pthread_mutex_lock(&app->video_url_mu);
    lume_airplay_video_url_get_playback_info(&app->video_url, &dur, &pos, &rate, &ready);
    pthread_mutex_unlock(&app->video_url_mu);
    info->duration = dur;
    info->position = pos;
    info->rate = rate;
    info->ready_to_play = ready;
    info->playback_likely_to_keep_up = ready;
    info->seek_start = 0.0;
    info->seek_duration = dur;
}
static float cb_on_remove(void *cls) { (void)cls; return 0.0f; }
static void cb_custom_profile(void *cls, const char **p) { (void)cls; if (p) *p = NULL; }

static bool parse_mac(const char *s, unsigned char out[6]) {
    if (!s || strlen(s) != 17) return false;
    unsigned int b[6];
    for (int i = 0; i < 6; i++) {
        char hi = s[i * 3];
        char lo = s[i * 3 + 1];
        if (!((hi >= '0' && hi <= '9') || (hi >= 'a' && hi <= 'f') || (hi >= 'A' && hi <= 'F')) ||
            !((lo >= '0' && lo <= '9') || (lo >= 'a' && lo <= 'f') || (lo >= 'A' && lo <= 'F'))) {
            return false;
        }
        if (i < 5 && s[i * 3 + 2] != ':') return false;
    }
    if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) out[i] = (unsigned char)b[i];
    return true;
}

static bool parse_ulong_range(const char *s, unsigned long lo, unsigned long hi, unsigned long *out) {
    if (!s || s[0] == '\0' || s[0] == '-') return false;
    errno = 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < lo || v > hi) return false;
    *out = v;
    return true;
}

static size_t append_txt_json(char *dst, size_t cap, const char *txt, int len) {
    size_t pos = 0;
    if (cap < 3) return 0;
    dst[pos++] = '{';
    int i = 0;
    bool first = true;
    while (i < len) {
        unsigned char n = (unsigned char)txt[i++];
        if (i + n > len) break;
        const char *entry = txt + i;
        i += n;
        const char *eq = memchr(entry, '=', n);
        if (!eq) continue;
        size_t klen = (size_t)(eq - entry);
        size_t vlen = (size_t)n - klen - 1u;
        char kbuf[128], vbuf[256];
        lume_airplay_json_escape(kbuf, sizeof(kbuf), entry, klen);
        lume_airplay_json_escape(vbuf, sizeof(vbuf), eq + 1, vlen);
        int wrote = snprintf(dst + pos, cap - pos, "%s\"%s\":\"%s\"", first ? "" : ",", kbuf, vbuf);
        if (wrote < 0 || (size_t)wrote >= cap - pos - 2) break;
        pos += (size_t)wrote;
        first = false;
    }
    dst[pos++] = '}';
    dst[pos] = '\0';
    return pos;
}

int main(int argc, char **argv) {
    memset(&g_app, 0, sizeof(g_app));
    g_app.media_fd = -1;
    lume_airplay_lmt_init(&g_app.lmt_tx);
    g_app.stream_id = STREAM_ID_BASE;
    g_app.need_irap = true;
    g_app.bus_wake_pipe[0] = -1;
    g_app.bus_wake_pipe[1] = -1;
    g_app.stdin_wake_pipe[0] = -1;
    g_app.stdin_wake_pipe[1] = -1;
    g_app.hb_wake_pipe[0] = -1;
    g_app.hb_wake_pipe[1] = -1;
    pthread_mutex_init(&g_app.stdout_mu, NULL);
    pthread_mutex_init(&g_app.media_mu, NULL);
    pthread_mutex_init(&g_app.audio_mu, NULL);
    pthread_mutex_init(&g_app.video_url_mu, NULL);
    pthread_mutex_init(&g_app.trusted_mu, NULL);
    pthread_mutex_init(&g_app.state_mu, NULL);
    pthread_mutex_init(&g_app.raop_mu, NULL);
    pthread_cond_init(&g_app.state_cv, NULL);

    snprintf(g_app.cfg.name, sizeof(g_app.cfg.name), "LumeBox");
    snprintf(g_app.cfg.mac_str, sizeof(g_app.cfg.mac_str), "02:4C:55:4D:45:01");
    parse_mac(g_app.cfg.mac_str, g_app.cfg.mac_bytes);
    g_app.cfg.tile_id = DEFAULT_TILE_ID;
    g_app.cfg.width = DEFAULT_WIDTH;
    g_app.cfg.height = DEFAULT_HEIGHT;
    g_app.cfg.fps = DEFAULT_FPS;
    g_app.cfg.heartbeat_interval_ms = DEFAULT_HEARTBEAT_INTERVAL_MS;
    g_app.cfg.pin_mode = 0;

    for (int i = 1; i < argc; i++) {
        unsigned long parsed = 0;
        if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            snprintf(g_app.cfg.name, sizeof(g_app.cfg.name), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--mac") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (parse_mac(m, g_app.cfg.mac_bytes)) {
                snprintf(g_app.cfg.mac_str, sizeof(g_app.cfg.mac_str), "%s", m);
            }
        } else if (strcmp(argv[i], "--keyfile") == 0 && i + 1 < argc) {
            snprintf(g_app.cfg.keyfile, sizeof(g_app.cfg.keyfile), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--trusted-clients-file") == 0 && i + 1 < argc) {
            snprintf(g_app.cfg.trusted_clients_file, sizeof(g_app.cfg.trusted_clients_file), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--hub-keyfile") == 0 && i + 1 < argc) {
            snprintf(g_app.cfg.hub_keyfile, sizeof(g_app.cfg.hub_keyfile), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--hub-socket") == 0 && i + 1 < argc) {
            snprintf(g_app.cfg.hub_socket, sizeof(g_app.cfg.hub_socket), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--media-socket") == 0 && i + 1 < argc) {
            snprintf(g_app.cfg.media_socket, sizeof(g_app.cfg.media_socket), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--audio-socket") == 0 && i + 1 < argc) {
            snprintf(g_app.cfg.audio_socket, sizeof(g_app.cfg.audio_socket), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--stream-handoff-socket") == 0 && i + 1 < argc) {
            snprintf(g_app.cfg.stream_handoff_socket, sizeof(g_app.cfg.stream_handoff_socket), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--tile-id") == 0 && i + 1 < argc) {
            if (parse_ulong_range(argv[++i], 1ul, 0xfffffffful, &parsed)) {
                g_app.cfg.tile_id = (uint32_t)parsed;
            }
        } else if (strcmp(argv[i], "--idle-timeout-ms") == 0 && i + 1 < argc) {
            if (parse_ulong_range(argv[++i], 1000ul, 300000ul, &parsed)) {
                g_app.cfg.idle_timeout_ms = (uint32_t)parsed;
            }
        } else if (strcmp(argv[i], "--heartbeat-interval-ms") == 0 && i + 1 < argc) {
            if (parse_ulong_range(argv[++i], 500ul, 10000ul, &parsed)) {
                g_app.cfg.heartbeat_interval_ms = (uint32_t)parsed;
            }
        } else if (strcmp(argv[i], "--pin-mode") == 0 && i + 1 < argc) {
            if (parse_ulong_range(argv[++i], 0ul, 3ul, &parsed) &&
                (parsed == 0ul || parsed == 1ul || parsed == 3ul)) {
                g_app.cfg.pin_mode = (unsigned char)parsed;
            }
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            if (parse_ulong_range(argv[++i], 320ul, 4096ul, &parsed)) g_app.cfg.width = (int)parsed;
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            if (parse_ulong_range(argv[++i], 240ul, 4096ul, &parsed)) g_app.cfg.height = (int)parsed;
        } else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
            if (parse_ulong_range(argv[++i], 15ul, 120ul, &parsed)) g_app.cfg.fps = (int)parsed;
        } else if (strcmp(argv[i], "--no-mdns") == 0) {
            g_app.cfg.no_mdns = true;
        } else if (strcmp(argv[i], "--no-video-url") == 0) {
            g_app.cfg.no_video_url = true;
        } else if (strcmp(argv[i], "--h265") == 0) {
            g_app.cfg.h265_enabled = true;
        } else if (strcmp(argv[i], "--consent") == 0) {
            g_app.cfg.consent_required = true;
        }
    }
    snprintf(g_app.media_socket, sizeof(g_app.media_socket), "%s", g_app.cfg.media_socket);
    lume_airplay_audio_init(&g_app.audio, g_app.cfg.tile_id);
    if (g_app.cfg.audio_socket[0] != '\0') {
        (void)lume_airplay_audio_set_socket(&g_app.audio, g_app.cfg.audio_socket);
    }
    lume_airplay_video_url_init(&g_app.video_url, g_app.cfg.tile_id, emit_json_line_cb, &g_app);
    if (g_app.cfg.stream_handoff_socket[0] != '\0') {
        (void)lume_airplay_video_url_set_socket(&g_app.video_url, g_app.cfg.stream_handoff_socket);
    }
    lume_airplay_trusted_init(&g_app.trusted_clients, g_app.cfg.trusted_clients_file, openssl_sha256_cb);
    (void)lume_airplay_trusted_load(&g_app.trusted_clients);
    atomic_store(&g_app.active_epoch, 0ull);

    g_app.client_admitted = !g_app.cfg.consent_required;
    atomic_store(&g_app.media_admitted, g_app.client_admitted);

    if (pipe(g_app.bus_wake_pipe) == 0) {
        fcntl(g_app.bus_wake_pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(g_app.bus_wake_pipe[1], F_SETFL, O_NONBLOCK);
        atomic_store(&g_bus_wake_fd, g_app.bus_wake_pipe[1]);
    }
    if (pipe(g_app.stdin_wake_pipe) == 0) {
        fcntl(g_app.stdin_wake_pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(g_app.stdin_wake_pipe[1], F_SETFL, O_NONBLOCK);
        atomic_store(&g_stdin_wake_fd, g_app.stdin_wake_pipe[1]);
    }
    if (pipe(g_app.hb_wake_pipe) == 0) {
        fcntl(g_app.hb_wake_pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(g_app.hb_wake_pipe[1], F_SETFL, O_NONBLOCK);
        atomic_store(&g_hb_wake_fd, g_app.hb_wake_pipe[1]);
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    if (!load_or_create_hub_key(&g_app)) {
        fprintf(stderr, "lume_airplay: failed to initialize Ed25519 key\n");
        return 1;
    }

    int err = 0;
    dnssd_t *dnssd = dnssd_init(g_app.cfg.name, (int)strlen(g_app.cfg.name),
                                (const char *)g_app.cfg.mac_bytes, 6,
                                g_app.cfg.pin_mode, &err);
    if (!dnssd || err) {
        fprintf(stderr, "lume_airplay: dnssd_init failed (%d)\n", err);
        return 2;
    }
    dnssd_set_airplay_features(dnssd, 0, g_app.cfg.no_video_url ? 0 : 1);
    dnssd_set_airplay_features(dnssd, 4, 0);
    dnssd_set_airplay_features(dnssd, 42, g_app.cfg.h265_enabled ? 1 : 0);
    dnssd_set_airplay_features(dnssd, 27, 1);

    raop_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.cls = &g_app;
    cbs.audio_process = cb_audio_process;
    cbs.video_process = cb_video_process;
    cbs.video_pause = cb_video_pause;
    cbs.video_resume = cb_video_resume;
    cbs.conn_feedback = cb_conn_feedback;
    cbs.conn_reset = cb_conn_reset;
    cbs.video_reset = cb_video_reset;
    cbs.video_set_codec_and_size = cb_video_size;
    cbs.conn_init = cb_conn_init;
    cbs.conn_destroy = cb_conn_destroy;
    cbs.audio_flush = cb_audio_flush;
    cbs.video_flush = cb_video_flush;
    cbs.audio_set_client_volume = cb_audio_set_client_volume;
    cbs.audio_set_volume = cb_audio_set_volume;
    cbs.audio_set_metadata = cb_audio_set_metadata;
    cbs.audio_set_coverart = cb_audio_set_coverart;
    cbs.audio_stop_coverart_rendering = cb_audio_stop_coverart;
    cbs.audio_remote_control_id = cb_audio_remote_id;
    cbs.audio_set_progress = cb_audio_progress;
    cbs.audio_get_format = cb_audio_format;
    cbs.mirror_video_running = cb_mirror_running;
    cbs.report_client_request = cb_report_client;
    cbs.display_pin = cb_display_pin;
    cbs.register_client = cb_register_client;
    cbs.check_register = cb_check_register;
    cbs.passwd = cb_passwd;
    cbs.export_dacp = cb_export_dacp;
    cbs.on_video_play = cb_on_play;
    cbs.on_video_scrub = cb_on_scrub;
    cbs.on_video_rate = cb_on_rate;
    cbs.on_video_stop = cb_on_stop;
    cbs.on_video_acquire_playback_info = cb_on_info;
    cbs.on_video_playlist_remove = cb_on_remove;
    cbs.get_custom_profile = cb_custom_profile;

    raop_t *raop = raop_init(&cbs);
    if (!raop) return 3;
    raop_set_log_callback(raop, cb_log, &g_app);
    raop_set_log_level(raop, LOGGER_WARNING);
    /* nohold: with consent on, a second host must not be able to replace (and so end) a session that is
     * approved or waiting for approval; it is answered 409 until the holder leaves (patch 0002 still lets
     * the holder's own address back in). Without consent the newest client wins. */
    int nohold = g_app.cfg.consent_required ? 0 : 1;
    if (raop_init2(raop, nohold, g_app.cfg.mac_str, g_app.cfg.keyfile[0] ? g_app.cfg.keyfile : "")) {
        raop_destroy(raop);
        return 4;
    }

    raop_set_plist(raop, "width", g_app.cfg.width);
    raop_set_plist(raop, "height", g_app.cfg.height);
    raop_set_plist(raop, "refreshRate", g_app.cfg.fps);
    raop_set_plist(raop, "maxFPS", g_app.cfg.fps);
    raop_set_plist(raop, "overscanned", 0);
    if (!g_app.cfg.no_video_url) {
        /* P1-2: Activate UxPlay _airplay._tcp HTTP/1.1 HLS/video-URL handler. */
        raop_set_plist(raop, "hls", 1);
    }
    if (g_app.cfg.pin_mode != 0) {
        /* 0 (<10000) selects UxPlay random 4-digit PIN mode for both pin_mode 1 and 3. */
        raop_set_plist(raop, "pin", 0);
    }

    unsigned short tcp[2] = {0, 0};
    unsigned short udp[3] = {0, 0, 0};
    raop_set_tcp_ports(raop, tcp);
    raop_set_udp_ports(raop, udp);

    unsigned short port = raop_get_port(raop);
    if (raop_start_httpd(raop, &port) < 0) {
        raop_destroy(raop);
        return 5;
    }
    raop_set_port(raop, port);
    raop_set_dnssd(raop, dnssd);

    if (dnssd_register_raop(dnssd, port) || dnssd_register_airplay(dnssd, port)) {
        raop_stop_httpd(raop);
        raop_destroy(raop);
        dnssd_destroy(dnssd);
        return 6;
    }

    int ap_len = 0, raop_len = 0;
    const char *ap_txt = dnssd_get_airplay_txt(dnssd, &ap_len);
    const char *raop_txt = dnssd_get_raop_txt(dnssd, &raop_len);

    char ap_json[2048], raop_json[2048], esc_name[192], raop_prefix[16];
    append_txt_json(ap_json, sizeof(ap_json), ap_txt ? ap_txt : "", ap_len);
    append_txt_json(raop_json, sizeof(raop_json), raop_txt ? raop_txt : "", raop_len);
    lume_airplay_json_escape(esc_name, sizeof(esc_name), g_app.cfg.name, strlen(g_app.cfg.name));
    snprintf(raop_prefix, sizeof(raop_prefix), "%02X%02X%02X%02X%02X%02X",
             g_app.cfg.mac_bytes[0], g_app.cfg.mac_bytes[1], g_app.cfg.mac_bytes[2],
             g_app.cfg.mac_bytes[3], g_app.cfg.mac_bytes[4], g_app.cfg.mac_bytes[5]);

    if (g_app.cfg.no_mdns) {
        /* Android NsdManager owns port 5353; keep TXT buffers populated for GET /info. */
        dnssd_unregister_airplay(dnssd);
        dnssd_unregister_raop(dnssd);
    }

    g_app.raop = raop;
    pthread_t bus_thr, stdin_thr, hb_thr;
    bool bus_started = (pthread_create(&bus_thr, NULL, bus_thread_main, &g_app) == 0);
    bool stdin_started = (pthread_create(&stdin_thr, NULL, stdin_thread_main, &g_app) == 0);
    bool hb_started = false;
    if (g_app.cfg.hub_socket[0] != '\0' || g_app.cfg.idle_timeout_ms > 0u) {
        hb_started = (pthread_create(&hb_thr, NULL, heartbeat_thread_main, &g_app) == 0);
    }

    char ready[8192];
    int rlen = snprintf(ready, sizeof(ready),
                        "{\"event\":\"ready\",\"name\":\"%s\",\"raop_name\":\"%s@%s\",\"port\":%u,"
                        "\"tile_id\":%u,\"hub_public_key\":\"%s\",\"airplay_txt\":%s,\"raop_txt\":%s}",
                        esc_name, raop_prefix, esc_name, (unsigned int)port, g_app.cfg.tile_id,
                        g_app.hub_pub_b64, ap_json, raop_json);
    if (rlen > 0 && (size_t)rlen < sizeof(ready)) {
        emit_json_line(&g_app, ready);
    }

    while (!atomic_load(&g_app.stop) && raop_is_running(raop)) {
        sleep_ms(100);
    }

    /* The RAOP server thread ended on its own (fatal accept/select error): leave with an error, so that
     * whoever started this process starts a new one. */
    bool server_gone = !atomic_exchange(&g_app.stop, true);
    if (server_gone) fprintf(stderr, "[airplay] RAOP server stopped unexpectedly\n");
    pthread_mutex_lock(&g_app.raop_mu);
    g_app.raop = NULL;
    pthread_mutex_unlock(&g_app.raop_mu);
    set_mirror_state(&g_app, false, 0, 0);
    wake_bus(&g_app);
    wake_stdin();
    wake_hb();
    if (!g_app.cfg.no_mdns) {
        dnssd_unregister_airplay(dnssd);
        dnssd_unregister_raop(dnssd);
    }
    raop_stop_httpd(raop);
    /* P1-5: Join all UxPlay threads via raop_destroy strictly BEFORE tearing down shared state. */
    raop_destroy(raop);
    if (bus_started) pthread_join(bus_thr, NULL);
    if (stdin_started) pthread_join(stdin_thr, NULL);
    if (hb_started) pthread_join(hb_thr, NULL);

    pthread_mutex_lock(&g_app.media_mu);
    close_media_locked(&g_app);
    lume_gop_cache_destroy(&g_app.gop_cache);
    pthread_mutex_unlock(&g_app.media_mu);

    pthread_mutex_lock(&g_app.audio_mu);
    lume_airplay_audio_destroy(&g_app.audio);
    pthread_mutex_unlock(&g_app.audio_mu);

    pthread_mutex_lock(&g_app.video_url_mu);
    lume_airplay_video_url_destroy(&g_app.video_url);
    pthread_mutex_unlock(&g_app.video_url_mu);

    dnssd_destroy(dnssd);
    if (g_app.hub_key) EVP_PKEY_free(g_app.hub_key);
    atomic_exchange(&g_bus_wake_fd, -1);
    atomic_exchange(&g_stdin_wake_fd, -1);
    atomic_exchange(&g_hb_wake_fd, -1);
    if (g_app.bus_wake_pipe[0] >= 0) close(g_app.bus_wake_pipe[0]);
    if (g_app.bus_wake_pipe[1] >= 0) close(g_app.bus_wake_pipe[1]);
    if (g_app.stdin_wake_pipe[0] >= 0) close(g_app.stdin_wake_pipe[0]);
    if (g_app.stdin_wake_pipe[1] >= 0) close(g_app.stdin_wake_pipe[1]);
    if (g_app.hb_wake_pipe[0] >= 0) close(g_app.hb_wake_pipe[0]);
    if (g_app.hb_wake_pipe[1] >= 0) close(g_app.hb_wake_pipe[1]);
    return server_gone ? 7 : 0;
}
