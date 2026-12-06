/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Real box/moonlight C11 adapter process for live E2E integration:
 *   - Links real liblume_moonlight.a directly.
 *   - Pairs over real TCP with a local Sunshine-compatible peer stub using
 *     4-digit PIN + CSPRNG salt/nonce + HMAC-SHA-256 + 0700/0600 X.509 cert
 *     SHA-256 trust store (verifying wrong PIN and rogue MITM cert rejection).
 *   - Implements a real TCP LumeMlBackendOps streaming live H.264/H.265 video
 *     into LumeMlVideoPipeline (D2 SOCK_SEQPACKET+memfd -> real rtc/) and 48 kHz
 *     stereo PCM audio into LumeMlAudioPipeline (canonical LAF1 -> real box/audio/).
 *   - Consumes real Contract 3 NDJSON bus lines (source.decision, input.event,
 *     input.release_all, source.evict) verifying anti-stuck-key ordering
 *     (release_all < evict < backend stop) and dual-fence reclamation.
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

#include "lume_ml_adapter.h"
#include "lume_ml_audio.h"
#include "lume_ml_crypto.h"
#include "lume_ml_pairing.h"
#include "lume_ml_video.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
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
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define LAF1_MAGIC 0x3146414Cu
#define LAF1_VERSION 1u
#define LAF1_HDR_BYTES 32u

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static uint64_t mono_ms(void) {
    return mono_us() / 1000ull;
}

static void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void put_le64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static uint32_t get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static int hex_decode(const char *hex, uint8_t *out, size_t max_len, size_t *out_len) {
    size_t slen = strlen(hex);
    if ((slen % 2u) != 0u || (slen / 2u) > max_len) return -EINVAL;
    for (size_t i = 0u; i < slen / 2u; i++) {
        int hi = hex_nibble(hex[i * 2u]);
        int lo = hex_nibble(hex[i * 2u + 1u]);
        if (hi < 0 || lo < 0) return -EINVAL;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    if (out_len) *out_len = slen / 2u;
    return 0;
}

static void set_cloexec(int fd) {
    if (fd >= 0) {
        int fl = fcntl(fd, F_GETFD, 0);
        if (fl >= 0) (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
    }
}

static int write_exact(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0u;
    while (sent < len) {
        ssize_t n;
        do {
            n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) return -EPIPE;
        sent += (size_t)n;
    }
    return 0;
}

static int read_exact(int fd, void *buf, size_t len, int timeout_ms) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0u;
    uint64_t deadline = mono_ms() + (uint64_t)timeout_ms;
    while (got < len) {
        uint64_t now = mono_ms();
        int rem = (now < deadline) ? (int)(deadline - now) : 0;
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr;
        do {
            pr = poll(&pfd, 1, rem);
        } while (pr < 0 && errno == EINTR);
        if (pr <= 0) return (pr == 0) ? -ETIMEDOUT : -errno;
        ssize_t n;
        do {
            n = recv(fd, p + got, len - got, 0);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) return (n == 0) ? -EPIPE : -errno;
        got += (size_t)n;
    }
    return 0;
}

static int tcp_connect_ipv4(const char *host, uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    set_cloexec(fd);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1 ||
        connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    return fd;
}

static int unix_connect(const char *path) {
    struct sockaddr_un sa;
    if (!path || strlen(path) >= sizeof(sa.sun_path)) return -EINVAL;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    set_cloexec(fd);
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

/* ---- Real TCP Sunshine-compatible Peer Backend ---- */

typedef struct SunshineTcpBackend {
    char host[64];
    uint16_t port;
    int fd;
    pthread_mutex_t tx_mu;
    pthread_t rx_th;
    bool rx_started;
    atomic_bool stop;
    LumeMlStreamCallbacks cbs;
    LumeMlVideoPipeline *video;
    atomic_uint_fast64_t video_frames_in;
    atomic_uint_fast64_t audio_pkts_in;
    atomic_uint_fast64_t input_cmds_sent;
} SunshineTcpBackend;

static int sunshine_send_frame(SunshineTcpBackend *sb, uint8_t tag, const void *payload, uint32_t len) {
    uint8_t hdr[5];
    hdr[0] = tag;
    put_be32(hdr + 1u, len);
    pthread_mutex_lock(&sb->tx_mu);
    int rc = -ENOTCONN;
    if (sb->fd >= 0) {
        rc = write_exact(sb->fd, hdr, sizeof(hdr));
        if (rc == 0 && len > 0u) {
            rc = write_exact(sb->fd, payload, len);
        }
    }
    pthread_mutex_unlock(&sb->tx_mu);
    if (rc == 0 && (tag == 'K' || tag == 'B' || tag == 'C' || tag == 'M')) {
        atomic_fetch_add(&sb->input_cmds_sent, 1u);
    }
    return rc;
}

static void *sunshine_rx_thread(void *arg) {
    SunshineTcpBackend *sb = (SunshineTcpBackend *)arg;
    uint8_t *pay = (uint8_t *)malloc(256u * 1024u);
    if (!pay) return NULL;
    int frame_no = 1;

    while (!atomic_load(&sb->stop) && sb->fd >= 0) {
        uint8_t hdr[5];
        int rc = read_exact(sb->fd, hdr, sizeof(hdr), 100);
        if (rc == -ETIMEDOUT) continue;
        if (rc != 0) break;
        uint8_t tag = hdr[0];
        uint32_t len = get_be32(hdr + 1u);
        if (len > 256u * 1024u) break;
        if (len > 0u) {
            rc = read_exact(sb->fd, pay, len, 1000);
            if (rc != 0) break;
        }
        if (tag == 'V' && len > 1u && sb->cbs.on_video_decode_unit) {
            int ftype = (pay[0] != 0u) ? LUME_ML_FRAME_TYPE_IDR : LUME_ML_FRAME_TYPE_PFRAME;
            LumeMlBufferEntry entry;
            memset(&entry, 0, sizeof(entry));
            entry.data = pay + 1u;
            entry.length = len - 1u;
            entry.buffer_type = LUME_ML_BUFFER_TYPE_PICDATA;
            entry.next = NULL;

            uint64_t ts = mono_us();
            LumeMlDecodeUnit du;
            memset(&du, 0, sizeof(du));
            du.frame_number = frame_no++;
            du.frame_type = ftype;
            du.receive_time_us = ts;
            du.enqueue_time_us = ts;
            du.presentation_time_us = ts;
            du.full_length = entry.length;
            du.buffer_list = &entry;

            (void)sb->cbs.on_video_decode_unit(sb->cbs.ctx, &du);
            if (sb->video) {
                (void)lume_ml_video_flush(sb->video, 0u);
            }
            atomic_fetch_add(&sb->video_frames_in, 1u);
        } else if (tag == 'A' && len > 0u && sb->cbs.on_audio_packet) {
            sb->cbs.on_audio_packet(sb->cbs.ctx, pay, len, false);
            atomic_fetch_add(&sb->audio_pkts_in, 1u);
        }
    }
    free(pay);
    return NULL;
}

static int sb_start_connection(void *ctx, const LumeMlStreamConfig *cfg,
                               const LumeMlStreamCallbacks *cbs) {
    SunshineTcpBackend *sb = (SunshineTcpBackend *)ctx;
    int fd = tcp_connect_ipv4(sb->host, sb->port);
    if (fd < 0) return fd;

    char start_cmd[256];
    int slen = snprintf(start_cmd, sizeof(start_cmd),
                        "STREAM codec=%d width=%u height=%u fps=%u\n",
                        (int)cfg->codec, cfg->width, cfg->height, cfg->fps);
    if (slen <= 0 || write_exact(fd, start_cmd, (size_t)slen) != 0) {
        close(fd);
        return -EIO;
    }

    pthread_mutex_lock(&sb->tx_mu);
    sb->fd = fd;
    sb->cbs = *cbs;
    pthread_mutex_unlock(&sb->tx_mu);

    if (cbs->on_video_setup) {
        (void)cbs->on_video_setup(cbs->ctx, cfg->codec, cfg->width, cfg->height, cfg->fps);
    }
    if (cbs->on_audio_init) {
        (void)cbs->on_audio_init(cbs->ctx, LUME_AUDIO_SAMPLE_RATE, LUME_AUDIO_CHANNELS, 240u);
    }
    if (cbs->on_connection_started) {
        cbs->on_connection_started(cbs->ctx);
    }

    atomic_store(&sb->stop, false);
    if (pthread_create(&sb->rx_th, NULL, sunshine_rx_thread, sb) == 0) {
        sb->rx_started = true;
    }
    return 0;
}

static void sb_stop_connection(void *ctx) {
    SunshineTcpBackend *sb = (SunshineTcpBackend *)ctx;
    (void)sunshine_send_frame(sb, 'S', "STOP", 4u);
    atomic_store(&sb->stop, true);
    pthread_mutex_lock(&sb->tx_mu);
    int fd = sb->fd;
    sb->fd = -1;
    pthread_mutex_unlock(&sb->tx_mu);
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
    }
    if (sb->rx_started) {
        pthread_join(sb->rx_th, NULL);
        sb->rx_started = false;
    }
    if (fd >= 0) {
        close(fd);
    }
}

static int sb_send_key(void *ctx, int16_t key_code, int8_t action, int8_t modifiers) {
    SunshineTcpBackend *sb = (SunshineTcpBackend *)ctx;
    char msg[64];
    int n = snprintf(msg, sizeof(msg), "key=%d act=%d mod=%d",
                     (int)key_code, (int)action, (int)modifiers);
    return sunshine_send_frame(sb, 'K', msg, (uint32_t)n);
}

static int sb_send_mouse_move(void *ctx, int16_t dx, int16_t dy) {
    SunshineTcpBackend *sb = (SunshineTcpBackend *)ctx;
    char msg[64];
    int n = snprintf(msg, sizeof(msg), "dx=%d dy=%d", (int)dx, (int)dy);
    return sunshine_send_frame(sb, 'M', msg, (uint32_t)n);
}

static int sb_send_mouse_pos(void *ctx, int16_t x, int16_t y, int16_t rw, int16_t rh) {
    SunshineTcpBackend *sb = (SunshineTcpBackend *)ctx;
    char msg[64];
    int n = snprintf(msg, sizeof(msg), "x=%d y=%d w=%d h=%d", (int)x, (int)y, (int)rw, (int)rh);
    return sunshine_send_frame(sb, 'M', msg, (uint32_t)n);
}

static int sb_send_mouse_btn(void *ctx, int8_t action, int button) {
    SunshineTcpBackend *sb = (SunshineTcpBackend *)ctx;
    char msg[64];
    int n = snprintf(msg, sizeof(msg), "btn=%d act=%d", button, (int)action);
    return sunshine_send_frame(sb, 'B', msg, (uint32_t)n);
}

static int sb_send_scroll(void *ctx, int8_t clicks) {
    SunshineTcpBackend *sb = (SunshineTcpBackend *)ctx;
    char msg[32];
    int n = snprintf(msg, sizeof(msg), "scroll=%d", (int)clicks);
    return sunshine_send_frame(sb, 'M', msg, (uint32_t)n);
}

static int sb_send_text(void *ctx, const char *text, size_t len) {
    SunshineTcpBackend *sb = (SunshineTcpBackend *)ctx;
    return sunshine_send_frame(sb, 'M', text, (uint32_t)len);
}

static int sb_send_controller(void *ctx, int32_t btns, uint8_t lt, uint8_t rt,
                              int16_t lx, int16_t ly, int16_t rx, int16_t ry) {
    SunshineTcpBackend *sb = (SunshineTcpBackend *)ctx;
    char msg[96];
    int n = snprintf(msg, sizeof(msg), "btns=%d lt=%u rt=%u lx=%d ly=%d rx=%d ry=%d",
                     btns, (unsigned)lt, (unsigned)rt, (int)lx, (int)ly, (int)rx, (int)ry);
    return sunshine_send_frame(sb, 'C', msg, (uint32_t)n);
}

/* ---- Global Adapter State ---- */

static LumeMlTrustStore g_store;
static bool g_store_init = false;
static uint8_t g_pinned_server_cert[512];
static size_t g_pinned_server_cert_len = 0u;

static SunshineTcpBackend g_sb;
static bool g_sb_init = false;
static LumeMlBackendOps g_ops;
static LumeMlVideoPipeline *g_vp = NULL;
static LumeMlAudioPipeline g_ap;
static bool g_ap_init = false;
static LumeMlAdapter g_ad;
static bool g_ad_init = false;
static int g_laf1_fd = -1;
static atomic_uint_fast64_t g_laf1_pkts_sent = 0;
static uint64_t g_shared_seq = 0u;
static uint32_t g_reclaim_count = 0u;

static int on_ml_audio_frame_laf1(void *ctx, const LumeAudioFrame *frame) {
    (void)ctx;
    if (g_laf1_fd < 0 || !frame || !frame->data || frame->data_bytes == 0u) return 0;
    uint8_t hdr[LAF1_HDR_BYTES];
    put_le32(hdr + 0u, LAF1_MAGIC);
    put_le16(hdr + 4u, (uint16_t)LAF1_VERSION);
    hdr[6] = (uint8_t)frame->codec;
    hdr[7] = (uint8_t)frame->channels;
    put_le32(hdr + 8u, frame->sample_rate_hz);
    put_le32(hdr + 12u, frame->tile_id);
    put_le32(hdr + 16u, frame->frames);
    put_le32(hdr + 20u, (uint32_t)frame->data_bytes);
    put_le64(hdr + 24u, frame->pts_us);

    if (write_exact(g_laf1_fd, hdr, sizeof(hdr)) == 0 &&
        write_exact(g_laf1_fd, frame->data, frame->data_bytes) == 0) {
        atomic_fetch_add(&g_laf1_pkts_sent, 1u);
        return 0;
    }
    return -EPIPE;
}

static void on_ml_reclaimed(void *ctx, uint32_t tile_id) {
    (void)ctx;
    (void)tile_id;
    g_reclaim_count++;
}

static void cleanup_session(void) {
    if (g_ad_init) {
        lume_ml_adapter_teardown(&g_ad, LUME_ML_STOP_NONE, mono_ms());
        lume_ml_adapter_destroy(&g_ad);
        g_ad_init = false;
    }
    if (g_sb_init) {
        sb_stop_connection(&g_sb);
        pthread_mutex_destroy(&g_sb.tx_mu);
        g_sb_init = false;
    }
    if (g_ap_init) {
        lume_ml_audio_destroy(&g_ap);
        g_ap_init = false;
    }
    if (g_vp) {
        lume_ml_video_destroy(g_vp);
        g_vp = NULL;
    }
    if (g_laf1_fd >= 0) {
        close(g_laf1_fd);
        g_laf1_fd = -1;
    }
}

static int read_tcp_line(int fd, char *buf, size_t cap, int timeout_ms) {
    size_t used = 0u;
    uint64_t deadline = mono_ms() + (uint64_t)timeout_ms;
    while (used + 1u < cap) {
        uint64_t now = mono_ms();
        int rem = (now < deadline) ? (int)(deadline - now) : 0;
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr;
        do {
            pr = poll(&pfd, 1, rem);
        } while (pr < 0 && errno == EINTR);
        if (pr <= 0) return (pr == 0) ? -ETIMEDOUT : -errno;
        char ch = 0;
        ssize_t n = recv(fd, &ch, 1u, 0);
        if (n <= 0) return -EPIPE;
        if (ch == '\n') break;
        if (ch != '\r') buf[used++] = ch;
    }
    buf[used] = '\0';
    return (int)used;
}

static void cmd_pair_tcp(const char *args) {
    char host[64] = {0}, host_id[65] = {0}, pin[16] = {0}, trust_dir[256] = {0};
    unsigned port = 0u;
    if (sscanf(args, "%63s %u %64s %15s %255s", host, &port, host_id, pin, trust_dir) != 5) {
        printf("{\"ok\":false,\"error\":\"bad PAIR_TCP\"}\n");
        return;
    }

    int rc = lume_ml_trust_store_init(&g_store, trust_dir);
    if (rc != 0) {
        printf("{\"ok\":false,\"error\":\"trust_store_init\",\"rc\":%d}\n", rc);
        return;
    }
    g_store_init = true;

    static const uint8_t k_cli_cert[] = "LUME-MOONLIGHT-CLIENT-X509-DER-V1";
    LumeMlPairingCtx pctx;
    lume_ml_pairing_init(&pctx);

    /* 1. Verify wrong PIN fails closed against real Sunshine TCP peer. */
    LumeMlPairingChallenge ch_bad;
    rc = lume_ml_pairing_begin(&pctx, host_id, "Sunshine Host", "0000",
                               k_cli_cert, sizeof(k_cli_cert) - 1u, &ch_bad);
    bool wrong_pin_rejected = false;
    if (rc == 0) {
        int fd = tcp_connect_ipv4(host, (uint16_t)port);
        if (fd >= 0) {
            char salt_hex[33], cch_hex[65], cfp_hex[65], req[512], resp_line[2048];
            lume_ml_hex_encode(ch_bad.salt, sizeof(ch_bad.salt), salt_hex);
            lume_ml_hex_encode(ch_bad.client_challenge, sizeof(ch_bad.client_challenge), cch_hex);
            lume_ml_hex_encode(ch_bad.client_cert_fp, sizeof(ch_bad.client_cert_fp), cfp_hex);
            int n = snprintf(req, sizeof(req), "PAIR %s %s %s %s %" PRIu64 "\n",
                             host_id, salt_hex, cch_hex, cfp_hex, ch_bad.nonce);
            if (write_exact(fd, req, (size_t)n) == 0 &&
                read_tcp_line(fd, resp_line, sizeof(resp_line), 2000) > 0) {
                char hmac_h[65] = {0}, sch_h[65] = {0}, cert_h[1025] = {0};
                uint64_t rnonce = 0u;
                if (sscanf(resp_line, "PAIR_OK %64s %64s %1024s %" PRIu64,
                           hmac_h, sch_h, cert_h, &rnonce) == 4) {
                    LumeMlPairingResponse pr;
                    memset(&pr, 0, sizeof(pr));
                    uint8_t cert_raw[512];
                    size_t clen = 0u, tmp_l = 0u;
                    if (hex_decode(hmac_h, pr.server_response_hmac, 32u, &tmp_l) == 0 &&
                        hex_decode(sch_h, pr.server_challenge, 32u, &tmp_l) == 0 &&
                        hex_decode(cert_h, cert_raw, sizeof(cert_raw), &clen) == 0) {
                        pr.server_cert_der = cert_raw;
                        pr.server_cert_der_len = clen;
                        pr.nonce = rnonce;
                        wrong_pin_rejected = (lume_ml_pairing_finish(&pctx, &g_store, &pr,
                                                                     1733356800ull, NULL) == -EACCES);
                    }
                }
            }
            close(fd);
        }
    }

    /* 2. Valid 4-digit PIN pairing over real TCP -> persist 0700/0600 trust store. */
    LumeMlPairingChallenge ch_ok;
    rc = lume_ml_pairing_begin(&pctx, host_id, "Sunshine Host", pin,
                               k_cli_cert, sizeof(k_cli_cert) - 1u, &ch_ok);
    if (rc != 0) {
        printf("{\"ok\":false,\"error\":\"pairing_begin\",\"rc\":%d}\n", rc);
        return;
    }

    int fd = tcp_connect_ipv4(host, (uint16_t)port);
    if (fd < 0) {
        printf("{\"ok\":false,\"error\":\"tcp_connect\",\"rc\":%d}\n", fd);
        return;
    }
    char salt_hex[33], cch_hex[65], cfp_hex[65], req[512], resp_line[2048];
    lume_ml_hex_encode(ch_ok.salt, sizeof(ch_ok.salt), salt_hex);
    lume_ml_hex_encode(ch_ok.client_challenge, sizeof(ch_ok.client_challenge), cch_hex);
    lume_ml_hex_encode(ch_ok.client_cert_fp, sizeof(ch_ok.client_cert_fp), cfp_hex);
    int n = snprintf(req, sizeof(req), "PAIR %s %s %s %s %" PRIu64 "\n",
                     host_id, salt_hex, cch_hex, cfp_hex, ch_ok.nonce);
    int rlen = -1;
    if (write_exact(fd, req, (size_t)n) == 0) {
        rlen = read_tcp_line(fd, resp_line, sizeof(resp_line), 2000);
    }
    close(fd);
    if (rlen <= 0) {
        printf("{\"ok\":false,\"error\":\"pair_tcp_io\"}\n");
        return;
    }

    char hmac_h[65] = {0}, sch_h[65] = {0}, cert_h[1025] = {0};
    uint64_t rnonce = 0u;
    if (sscanf(resp_line, "PAIR_OK %64s %64s %1024s %" PRIu64,
               hmac_h, sch_h, cert_h, &rnonce) != 4) {
        printf("{\"ok\":false,\"error\":\"pair_resp_parse\"}\n");
        return;
    }
    LumeMlPairingResponse pr;
    memset(&pr, 0, sizeof(pr));
    size_t tmp_l = 0u;
    if (hex_decode(hmac_h, pr.server_response_hmac, 32u, &tmp_l) != 0 ||
        hex_decode(sch_h, pr.server_challenge, 32u, &tmp_l) != 0 ||
        hex_decode(cert_h, g_pinned_server_cert, sizeof(g_pinned_server_cert),
                   &g_pinned_server_cert_len) != 0) {
        printf("{\"ok\":false,\"error\":\"pair_hex_decode\"}\n");
        return;
    }
    pr.server_cert_der = g_pinned_server_cert;
    pr.server_cert_der_len = g_pinned_server_cert_len;
    pr.nonce = rnonce;

    uint8_t cli_proof[LUME_ML_SHA256_BYTES];
    rc = lume_ml_pairing_finish(&pctx, &g_store, &pr, 1733356800ull, cli_proof);
    if (rc != 0) {
        printf("{\"ok\":false,\"error\":\"pairing_finish\",\"rc\":%d}\n", rc);
        return;
    }

    /* 3. Verify 0700 dir, 0600 file, reload from disk, and rogue MITM cert rejection (-EACCES). */
    struct stat sd, sf;
    int dir_mode = (stat(g_store.store_dir, &sd) == 0) ? (int)(sd.st_mode & 0777) : -1;
    int file_mode = (stat(g_store.store_file, &sf) == 0) ? (int)(sf.st_mode & 0777) : -1;

    LumeMlTrustStore reloaded;
    bool reload_ok = (lume_ml_trust_store_init(&reloaded, trust_dir) == 0 &&
                      lume_ml_trust_store_load(&reloaded) == 0);
    char verified_fp[LUME_ML_SHA256_HEX_LEN + 1u] = {0};
    bool pinned_ok = reload_ok &&
                     (lume_ml_trust_verify_server_cert(&reloaded, host_id,
                                                       g_pinned_server_cert,
                                                       g_pinned_server_cert_len,
                                                       verified_fp) == 0);
    static const uint8_t k_mitm[] = "ROGUE-MITM-ATTACKER-CERT";
    bool rogue_rejected = reload_ok &&
                          (lume_ml_trust_verify_server_cert(&reloaded, host_id,
                                                            k_mitm, sizeof(k_mitm) - 1u,
                                                            NULL) == -EACCES);

    printf("{\"ok\":%s,\"wrong_pin_rejected\":%s,\"dir_mode\":%d,\"file_mode\":%d"
           ",\"reload_ok\":%s,\"pinned_ok\":%s,\"rogue_rejected\":%s,\"server_fp\":\"%s\"}\n",
           (wrong_pin_rejected && dir_mode == 0700 && file_mode == 0600 &&
            pinned_ok && rogue_rejected)
               ? "true"
               : "false",
           wrong_pin_rejected ? "true" : "false", dir_mode, file_mode,
           reload_ok ? "true" : "false", pinned_ok ? "true" : "false",
           rogue_rejected ? "true" : "false", verified_fp);
}

static void cmd_open_session(const char *args) {
    uint32_t tile_id = 0u;
    char req_id[64] = {0}, host_id[65] = {0}, shost[64] = {0};
    unsigned sport = 0u;
    char d2_sock[256] = {0}, laf1_sock[256] = {0}, codec_s[16] = "h264";
    int n = sscanf(args, "%" SCNu32 " %63s %64s %63s %u %255s %255s %15s",
                   &tile_id, req_id, host_id, shost, &sport, d2_sock, laf1_sock, codec_s);
    if (n < 7 || !g_store_init || g_pinned_server_cert_len == 0u) {
        printf("{\"ok\":false,\"error\":\"bad OPEN_SESSION or unpaired\"}\n");
        return;
    }
    cleanup_session();

    LumeMlVideoCodec codec = (strcmp(codec_s, "h265") == 0) ? LUME_ML_CODEC_H265 : LUME_ML_CODEC_H264;

    if (strcmp(laf1_sock, "-") != 0) {
        g_laf1_fd = unix_connect(laf1_sock);
        if (g_laf1_fd < 0) {
            printf("{\"ok\":false,\"error\":\"laf1_connect\",\"rc\":%d}\n", g_laf1_fd);
            return;
        }
    }

    LumeMlVideoConfig vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.tile_id = tile_id;
    vcfg.stream_id = 1u;
    vcfg.codec = codec;
    vcfg.egress_mode = LUME_ML_VIDEO_EGRESS_D2_LOCAL_SHM;
    vcfg.d2_unix_socket_path = d2_sock;
    vcfg.d2_ring_slots = 8u;
    vcfg.d2_slot_bytes = 256u * 1024u;
    int rc = lume_ml_video_create(&vcfg, &g_vp);
    if (rc != 0) {
        cleanup_session();
        printf("{\"ok\":false,\"error\":\"video_create\",\"rc\":%d}\n", rc);
        return;
    }

    LumeMlAudioConfig acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.tile_id = tile_id;
    acfg.samples_per_frame = 240u;
    acfg.frame_sink_cb = on_ml_audio_frame_laf1;
    rc = lume_ml_audio_init(&g_ap, &acfg);
    if (rc != 0) {
        cleanup_session();
        printf("{\"ok\":false,\"error\":\"audio_init\",\"rc\":%d}\n", rc);
        return;
    }
    g_ap_init = true;

    memset(&g_sb, 0, sizeof(g_sb));
    snprintf(g_sb.host, sizeof(g_sb.host), "%s", shost);
    g_sb.port = (uint16_t)sport;
    g_sb.fd = -1;
    g_sb.video = g_vp;
    pthread_mutex_init(&g_sb.tx_mu, NULL);
    atomic_init(&g_sb.stop, false);
    g_sb_init = true;

    memset(&g_ops, 0, sizeof(g_ops));
    g_ops.name = "sunshine-tcp";
    g_ops.ctx = &g_sb;
    g_ops.start_connection = sb_start_connection;
    g_ops.stop_connection = sb_stop_connection;
    g_ops.send_keyboard_event = sb_send_key;
    g_ops.send_mouse_move_event = sb_send_mouse_move;
    g_ops.send_mouse_position_event = sb_send_mouse_pos;
    g_ops.send_mouse_button_event = sb_send_mouse_btn;
    g_ops.send_scroll_event = sb_send_scroll;
    g_ops.send_utf8_text_event = sb_send_text;
    g_ops.send_controller_event = sb_send_controller;

    LumeMlAdapterConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.tile_id = tile_id;
    cfg.width = 1920u;
    cfg.height = 1080u;
    cfg.fps = 60u;
    cfg.bitrate_kbps = 20000u;
    cfg.trust_store = &g_store;
    cfg.backend = &g_ops;
    cfg.video = g_vp;
    cfg.audio = &g_ap;
    cfg.shared_seq_counter = &g_shared_seq;
    cfg.on_reclaimed = on_ml_reclaimed;

    rc = lume_ml_adapter_init(&g_ad, &cfg, mono_ms());
    if (rc != 0) {
        cleanup_session();
        printf("{\"ok\":false,\"error\":\"adapter_init\",\"rc\":%d}\n", rc);
        return;
    }
    g_ad_init = true;

    char req_json[512];
    rc = lume_ml_adapter_open_session(&g_ad, req_id, host_id, "Sunshine Gaming PC",
                                      shost, g_pinned_server_cert, g_pinned_server_cert_len,
                                      codec, mono_ms(), req_json, sizeof(req_json));
    if (rc != 0) {
        printf("{\"ok\":false,\"error\":\"open_session\",\"rc\":%d}\n", rc);
        return;
    }

    printf("{\"ok\":true,\"session_connected\":%s,\"consent_pending\":%s,\"source_request\":%s}\n",
           g_ad.session_connected ? "true" : "false",
           g_ad.consent_pending ? "true" : "false",
           req_json);
}

static void cmd_bus_line(const char *json) {
    if (!g_ad_init) {
        printf("{\"ok\":false,\"error\":\"no session\"}\n");
        return;
    }
    int rc = lume_ml_adapter_handle_bus_line(&g_ad, json, strlen(json), mono_ms());
    printf("{\"ok\":%s,\"rc\":%d,\"session_connected\":%s,\"active_holds\":%s}\n",
           rc == 0 ? "true" : "false", rc,
           g_ad.session_connected ? "true" : "false",
           lume_ml_input_has_active_holds(&g_ad.input) ? "true" : "false");
}

static void cmd_stats(void) {
    LumeMlVideoStats vs;
    memset(&vs, 0, sizeof(vs));
    if (g_vp) lume_ml_video_get_stats(g_vp, &vs);
    LumeMlAudioStats as;
    memset(&as, 0, sizeof(as));
    if (g_ap_init) lume_ml_audio_get_stats(&g_ap, &as);

    uint64_t rel_seq = 0u, evict_seq = 0u, disc_seq = 0u;
    if (g_ad_init) {
        for (size_t i = 0u; i < g_ad.audit_count; i++) {
            if (g_ad.audit[i].kind == LUME_ML_AUDIT_RELEASE_ALL_FLUSHED) rel_seq = g_ad.audit[i].seq;
            if (g_ad.audit[i].kind == LUME_ML_AUDIT_SOURCE_EVICT_ACKED) evict_seq = g_ad.audit[i].seq;
            if (g_ad.audit[i].kind == LUME_ML_AUDIT_BACKEND_DISCONNECTED) disc_seq = g_ad.audit[i].seq;
        }
    }

    printf("{\"ok\":true,\"session_connected\":%s,\"peer_verified\":%s"
           ",\"active_holds\":%s,\"keys_force_released\":%" PRIu64
           ",\"mouse_btns_force_released\":%" PRIu64
           ",\"video_aus_flushed\":%" PRIu64 ",\"video_frames_in\":%" PRIu64
           ",\"audio_frames_pushed\":%" PRIu64 ",\"laf1_pkts_sent\":%" PRIu64
           ",\"input_cmds_sent\":%" PRIu64
           ",\"release_seq\":%" PRIu64 ",\"evict_seq\":%" PRIu64 ",\"disconnect_seq\":%" PRIu64
           ",\"reclaimed\":%s,\"reclaim_count\":%" PRIu32 "}\n",
           (g_ad_init && g_ad.session_connected) ? "true" : "false",
           (g_ad_init && g_ad.peer_verified) ? "true" : "false",
           (g_ad_init && lume_ml_input_has_active_holds(&g_ad.input)) ? "true" : "false",
           g_ad_init ? (uint64_t)g_ad.input.keys_force_released : (uint64_t)0u,
           g_ad_init ? (uint64_t)g_ad.input.mouse_btns_force_released : (uint64_t)0u,
           vs.aus_flushed,
           g_sb_init ? (uint64_t)atomic_load(&g_sb.video_frames_in) : (uint64_t)0u,
           as.pcm_frames_pushed,
           (uint64_t)atomic_load(&g_laf1_pkts_sent),
           g_sb_init ? (uint64_t)atomic_load(&g_sb.input_cmds_sent) : (uint64_t)0u,
           rel_seq, evict_seq, disc_seq,
           (g_ad_init && g_ad.reclaimed) ? "true" : "false",
           g_reclaim_count);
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

        if (strncmp(line, "PAIR_TCP ", 9u) == 0) {
            cmd_pair_tcp(line + 9);
        } else if (strncmp(line, "OPEN_SESSION ", 13u) == 0) {
            cmd_open_session(line + 13);
        } else if (strncmp(line, "BUS_LINE ", 9u) == 0) {
            cmd_bus_line(line + 9);
        } else if (strcmp(line, "ACQUIRE_FRAME") == 0 && g_ad_init) {
            int rc = lume_ml_adapter_acquire_render_frame(&g_ad);
            printf("{\"ok\":%s,\"rc\":%d,\"outstanding\":%" PRIu32 "}\n",
                   rc == 0 ? "true" : "false", rc, g_ad.outstanding_render_frames);
        } else if (strcmp(line, "RELEASE_FRAME") == 0 && g_ad_init) {
            int rc = lume_ml_adapter_release_render_frame(&g_ad);
            printf("{\"ok\":%s,\"rc\":%d,\"outstanding\":%" PRIu32 "}\n",
                   rc == 0 ? "true" : "false", rc, g_ad.outstanding_render_frames);
        } else if (strcmp(line, "TRY_RECLAIM") == 0 && g_ad_init) {
            int rc = lume_ml_adapter_try_reclaim(&g_ad);
            printf("{\"ok\":true,\"rc\":%d,\"reclaimed\":%s,\"reclaim_count\":%" PRIu32 "}\n",
                   rc, g_ad.reclaimed ? "true" : "false", g_reclaim_count);
        } else if (strcmp(line, "STATS") == 0) {
            cmd_stats();
        } else if (strcmp(line, "QUIT") == 0) {
            cleanup_session();
            printf("{\"ok\":true,\"quit\":true}\n");
            return 0;
        } else {
            printf("{\"ok\":false,\"error\":\"unknown command\"}\n");
        }
    }

    cleanup_session();
    return 0;
}
