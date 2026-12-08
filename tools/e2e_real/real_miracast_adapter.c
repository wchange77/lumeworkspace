/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Real box/miracast C11 adapter process for live E2E integration:
 *   - Links real liblume_miracast.a directly.
 *   - Runs real [MS-MICE] TCP server with SHA-256 PIN challenge/response.
 *   - Drives real WFD RTSP M1-M7 + M16 keepalive + M8 TEARDOWN over TCP.
 *   - Receives live RTP/MPEG-TS UDP packets (ffmpeg-generated H.264 video +
 *     48 kHz stereo WFD 0x83 LPCM audio), demuxes via lume_wfd_mpegts_push_rtp(),
 *     and pushes video over D2 SOCK_SEQPACKET+memfd to real rtc/ and audio over
 *     canonical 32-byte little-endian LAF1 AF_UNIX to real box/audio/ under a
 *     fail-closed consent gate.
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

#include "lume_miracast_egress.h"
#include "lume_miracast_mice.h"
#include "lume_miracast_mpegts.h"
#include "lume_miracast_rtsp.h"
#include "miracast_internal.h"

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
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* [MS-MICE] TCP server state */
static int g_mice_listen_fd = -1;
static uint16_t g_mice_port = 0u;
static char g_mice_pin[32] = {0};
static pthread_t g_mice_th;
static bool g_mice_running = false;
static atomic_bool g_mice_stop = false;
static pthread_mutex_t g_mice_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_mice_accepted = 0u;
static uint32_t g_mice_rejected = 0u;
static LumeMiceSessionResult g_mice_last;

/* WFD RTSP TCP client state */
static int g_rtsp_fd = -1;
static LumeWfdRtspSession g_rtsp;
static bool g_rtsp_init = false;

/* UDP RTP/MPEG-TS + Egress state */
static int g_rtp_fd = -1;
static uint16_t g_rtp_port = 0u;
static _Atomic uint16_t g_expected_server_rtp_port = 0u;
static _Atomic uint16_t g_rtp_last_src_port = 0u;
static _Atomic uint64_t g_rtp_wrong_src_port_drops = 0u;
static LumeMiracastEgress *g_egress = NULL;
static LumeWfdMpegTsDemux *g_demux = NULL;
static pthread_t g_rtp_th;
static bool g_rtp_running = false;
static atomic_bool g_rtp_stop = false;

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

/* Reads one complete RTSP/1.0 message (headers + Content-Length body) from TCP socket. */
static int read_rtsp_msg(int fd, char *buf, size_t cap, size_t *out_len, int timeout_ms) {
    size_t used = 0u;
    size_t hdr_end = 0u;
    bool have_hdr = false;
    size_t content_len = 0u;
    uint64_t deadline = lume_mc_mono_ms() + (uint64_t)timeout_ms;

    while (used + 1u < cap) {
        uint64_t now = lume_mc_mono_ms();
        int rem = (now < deadline) ? (int)(deadline - now) : 0;
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr;
        do {
            pr = poll(&pfd, 1, rem);
        } while (pr < 0 && errno == EINTR);
        if (pr <= 0) return (pr == 0) ? -ETIMEDOUT : -errno;

        char ch = 0;
        ssize_t n = recv(fd, &ch, 1u, 0);
        if (n <= 0) return (n == 0) ? -EPIPE : -errno;
        buf[used++] = ch;
        buf[used] = '\0';

        if (!have_hdr && used >= 4u &&
            buf[used - 4u] == '\r' && buf[used - 3u] == '\n' &&
            buf[used - 2u] == '\r' && buf[used - 1u] == '\n') {
            have_hdr = true;
            hdr_end = used;
            /* Parse Content-Length if present. */
            const char *cl = strstr(buf, "Content-Length:");
            if (!cl) cl = strstr(buf, "content-length:");
            if (cl && cl < buf + hdr_end) {
                content_len = (size_t)strtoul(cl + 15, NULL, 10);
            }
            if (content_len == 0u) {
                *out_len = used;
                return 0;
            }
        } else if (have_hdr && used >= hdr_end + content_len) {
            *out_len = used;
            return 0;
        }
    }
    return -EMSGSIZE;
}

static void *mice_server_thread(void *arg) {
    (void)arg;
    while (!atomic_load(&g_mice_stop)) {
        struct pollfd pfd = { g_mice_listen_fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 50);
        if (pr <= 0) continue;
        int cfd = accept(g_mice_listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        set_cloexec(cfd);

        LumeMiceSessionResult res;
        memset(&res, 0, sizeof(res));
        int rc = lume_mice_server_handle_conn(cfd, g_mice_pin[0] ? g_mice_pin : NULL, 2000, &res);
        close(cfd);

        pthread_mutex_lock(&g_mice_mu);
        if (rc == 0) {
            g_mice_accepted++;
            g_mice_last = res;
        } else {
            g_mice_rejected++;
        }
        pthread_mutex_unlock(&g_mice_mu);
    }
    return NULL;
}

static void stop_mice(void) {
    if (g_mice_running) {
        atomic_store(&g_mice_stop, true);
        pthread_join(g_mice_th, NULL);
        g_mice_running = false;
    }
    if (g_mice_listen_fd >= 0) {
        close(g_mice_listen_fd);
        g_mice_listen_fd = -1;
    }
    g_mice_port = 0u;
}

static void on_demux_video(void *ctx, const LumeWfdVideoAu *au) {
    (void)ctx;
    if (g_egress) {
        (void)lume_miracast_egress_push_video(g_egress, au);
    }
}

static void on_demux_audio(void *ctx, const LumeAudioFrame *frame) {
    (void)ctx;
    if (g_egress) {
        (void)lume_miracast_egress_push_audio(g_egress, frame);
    }
}

static void *rtp_recv_thread(void *arg) {
    (void)arg;
    uint8_t pkt[2048];
    while (!atomic_load(&g_rtp_stop)) {
        struct pollfd pfd = { g_rtp_fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 50);
        if (pr <= 0) continue;
        struct sockaddr_in src;
        socklen_t srclen = sizeof(src);
        ssize_t n = recvfrom(g_rtp_fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&src, &srclen);
        if (n > 0 && g_demux) {
            uint16_t src_port = (srclen >= (socklen_t)sizeof(src)) ? ntohs(src.sin_port) : 0u;
            uint16_t expected_port = atomic_load(&g_expected_server_rtp_port);
            if (expected_port != 0u && src_port != expected_port) {
                atomic_fetch_add(&g_rtp_wrong_src_port_drops, 1u);
                continue;
            }
            atomic_store(&g_rtp_last_src_port, src_port);
            (void)lume_wfd_mpegts_push_rtp(g_demux, pkt, (size_t)n, lume_mc_mono_us());
        }
    }
    if (g_demux) {
        lume_wfd_mpegts_flush(g_demux, lume_mc_mono_us());
    }
    return NULL;
}

static void stop_media(void) {
    if (g_rtp_running) {
        atomic_store(&g_rtp_stop, true);
        pthread_join(g_rtp_th, NULL);
        g_rtp_running = false;
    }
    if (g_rtp_fd >= 0) {
        close(g_rtp_fd);
        g_rtp_fd = -1;
    }
    g_rtp_port = 0u;
    atomic_store(&g_expected_server_rtp_port, 0u);
    atomic_store(&g_rtp_last_src_port, 0u);
    atomic_store(&g_rtp_wrong_src_port_drops, 0u);
    if (g_demux) {
        lume_wfd_mpegts_destroy(g_demux);
        g_demux = NULL;
    }
    if (g_egress) {
        lume_miracast_egress_close(g_egress);
        g_egress = NULL;
    }
}

static void stop_rtsp(void) {
    if (g_rtsp_fd >= 0) {
        close(g_rtsp_fd);
        g_rtsp_fd = -1;
    }
    g_rtsp_init = false;
}

static void cleanup_all(void) {
    stop_media();
    stop_rtsp();
    stop_mice();
}

static void cmd_start_mice(const char *args) {
    char bind_addr[64] = {0}, pin[32] = {0};
    unsigned port = 0u;
    int n = sscanf(args, "%63s %u %31s", bind_addr, &port, pin);
    if (n < 2) {
        printf("{\"ok\":false,\"error\":\"bad START_MICE\"}\n");
        return;
    }
    stop_mice();
    snprintf(g_mice_pin, sizeof(g_mice_pin), "%s", (n >= 3 && strcmp(pin, "-") != 0) ? pin : "");

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        printf("{\"ok\":false,\"error\":\"socket\",\"errno\":%d}\n", errno);
        return;
    }
    set_cloexec(fd);
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, bind_addr, &sa.sin_addr) != 1) {
        close(fd);
        printf("{\"ok\":false,\"error\":\"bad bind_addr\"}\n");
        return;
    }
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 8) != 0) {
        int err = errno;
        close(fd);
        printf("{\"ok\":false,\"error\":\"bind_listen\",\"errno\":%d}\n", err);
        return;
    }
    socklen_t slen = sizeof(sa);
    if (getsockname(fd, (struct sockaddr *)&sa, &slen) == 0) {
        g_mice_port = ntohs(sa.sin_port);
    }
    g_mice_listen_fd = fd;
    atomic_store(&g_mice_stop, false);
    if (pthread_create(&g_mice_th, NULL, mice_server_thread, NULL) != 0) {
        close(g_mice_listen_fd);
        g_mice_listen_fd = -1;
        printf("{\"ok\":false,\"error\":\"pthread_create\"}\n");
        return;
    }
    g_mice_running = true;
    printf("{\"ok\":true,\"mice_port\":%u}\n", (unsigned)g_mice_port);
}

static void cmd_mice_stats(void) {
    pthread_mutex_lock(&g_mice_mu);
    char efname[256], epeer[256];
    lume_mc_json_escape(efname, sizeof(efname), g_mice_last.friendly_name_utf8,
                        strlen(g_mice_last.friendly_name_utf8));
    lume_mc_json_escape(epeer, sizeof(epeer), g_mice_last.peer_id, strlen(g_mice_last.peer_id));
    printf("{\"ok\":true,\"accepted\":%" PRIu32 ",\"rejected\":%" PRIu32
           ",\"pin_verified\":%s,\"peer_id\":\"%s\",\"friendly_name\":\"%s\",\"rtsp_port\":%u}\n",
           g_mice_accepted, g_mice_rejected,
           g_mice_last.pin_verified ? "true" : "false",
           epeer, efname, (unsigned)g_mice_last.rtsp_port);
    pthread_mutex_unlock(&g_mice_mu);
}

static void cmd_run_rtsp(const char *args) {
    char host[64] = {0};
    unsigned src_port = 0u, rtp_port = 0u;
    if (sscanf(args, "%63s %u %u", host, &src_port, &rtp_port) != 3 ||
        src_port == 0u || rtp_port == 0u) {
        printf("{\"ok\":false,\"error\":\"bad RUN_RTSP\"}\n");
        return;
    }
    stop_rtsp();

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        printf("{\"ok\":false,\"error\":\"socket\"}\n");
        return;
    }
    set_cloexec(fd);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)src_port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1 ||
        connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        int err = errno;
        close(fd);
        printf("{\"ok\":false,\"error\":\"connect\",\"errno\":%d}\n", err);
        return;
    }

    if (lume_wfd_rtsp_init(&g_rtsp, LUME_WFD_PROFILE_1080P, (uint16_t)rtp_port) != 0) {
        close(fd);
        printf("{\"ok\":false,\"error\":\"rtsp_init\"}\n");
        return;
    }
    g_rtsp_fd = fd;
    g_rtsp_init = true;

    /* Exchange M1..M7 (+ optional M16 keepalive) over real TCP socket. */
    char rx[LUME_WFD_RTSP_MAX_MESSAGE + 1u];
    char tx[LUME_WFD_RTSP_MAX_MESSAGE + 1u];
    for (int step = 0; step < 20; step++) {
        size_t rx_len = 0u;
        int rc = read_rtsp_msg(g_rtsp_fd, rx, sizeof(rx), &rx_len, 3000);
        if (rc != 0) {
            printf("{\"ok\":false,\"error\":\"read_rtsp\",\"rc\":%d,\"state\":\"%s\"}\n",
                   rc, lume_wfd_rtsp_state_str(g_rtsp.state));
            return;
        }
        size_t reply_len = 0u;
        rc = lume_wfd_rtsp_handle_incoming(&g_rtsp, rx, rx_len, lume_mc_mono_us(),
                                           tx, sizeof(tx), &reply_len);
        if (rc != 0) {
            if (reply_len > 0u) (void)write_exact(g_rtsp_fd, tx, reply_len);
            printf("{\"ok\":false,\"error\":\"rtsp_handle\",\"rc\":%d,\"state\":\"%s\"}\n",
                   rc, lume_wfd_rtsp_state_str(g_rtsp.state));
            return;
        }
        if (reply_len > 0u) {
            if (write_exact(g_rtsp_fd, tx, reply_len) != 0) {
                printf("{\"ok\":false,\"error\":\"write_reply\"}\n");
                return;
            }
        }
        size_t req_len = 0u;
        int brc = lume_wfd_rtsp_build_next_request(&g_rtsp, tx, sizeof(tx), &req_len);
        if (brc == 1 && req_len > 0u) {
            if (write_exact(g_rtsp_fd, tx, req_len) != 0) {
                printf("{\"ok\":false,\"error\":\"write_req\"}\n");
                return;
            }
        }
        if (g_rtsp.state == LUME_WFD_RTSP_PLAYING && g_rtsp.keepalive_count >= 1u) {
            break;
        }
    }

    if (g_rtsp.server_rtp_port != 0u) {
        atomic_store(&g_expected_server_rtp_port, g_rtsp.server_rtp_port);
    }

    printf("{\"ok\":%s,\"state\":\"%s\",\"session_id\":\"%s\""
           ",\"lpcm_selected\":%s,\"keepalive_count\":%" PRIu64
           ",\"server_rtp_port\":%u}\n",
           (g_rtsp.state == LUME_WFD_RTSP_PLAYING) ? "true" : "false",
           lume_wfd_rtsp_state_str(g_rtsp.state),
           g_rtsp.session_id,
           g_rtsp.audio_lpcm_selected ? "true" : "false",
           g_rtsp.keepalive_count,
           (unsigned)g_rtsp.server_rtp_port);
}

static void cmd_send_teardown(void) {
    if (g_egress) {
        lume_miracast_egress_set_consent(g_egress, false);
    }
    if (!g_rtsp_init || g_rtsp_fd < 0) {
        printf("{\"ok\":false,\"error\":\"rtsp not active\"}\n");
        return;
    }
    char tx[LUME_WFD_RTSP_MAX_MESSAGE + 1u];
    size_t tx_len = 0u;
    int rc = lume_wfd_rtsp_build_teardown(&g_rtsp, tx, sizeof(tx), &tx_len);
    if (rc != 1 || tx_len == 0u || write_exact(g_rtsp_fd, tx, tx_len) != 0) {
        printf("{\"ok\":false,\"error\":\"teardown_send\",\"rc\":%d}\n", rc);
        return;
    }
    char rx[LUME_WFD_RTSP_MAX_MESSAGE + 1u];
    size_t rx_len = 0u;
    rc = read_rtsp_msg(g_rtsp_fd, rx, sizeof(rx), &rx_len, 2000);
    if (rc == 0) {
        size_t rep_len = 0u;
        rc = lume_wfd_rtsp_handle_incoming(&g_rtsp, rx, rx_len, lume_mc_mono_us(),
                                           tx, sizeof(tx), &rep_len);
    }
    printf("{\"ok\":%s,\"rc\":%d,\"state\":\"%s\"}\n",
           (rc == 0 && g_rtsp.state == LUME_WFD_RTSP_CLOSED) ? "true" : "false",
           rc, lume_wfd_rtsp_state_str(g_rtsp.state));
}

static void cmd_start_media(const char *args) {
    uint32_t tile_id = 0u;
    char bind_addr[64] = {0}, d2_sock[256] = {0}, laf1_sock[256] = {0};
    unsigned rtp_port = 0u;
    if (sscanf(args, "%" SCNu32 " %63s %u %255s %255s",
               &tile_id, bind_addr, &rtp_port, d2_sock, laf1_sock) != 5 ||
        tile_id == 0u) {
        printf("{\"ok\":false,\"error\":\"bad START_MEDIA\"}\n");
        return;
    }
    stop_media();

    int ufd = socket(AF_INET, SOCK_DGRAM, 0);
    if (ufd < 0) {
        printf("{\"ok\":false,\"error\":\"udp_socket\"}\n");
        return;
    }
    set_cloexec(ufd);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)rtp_port);
    if (inet_pton(AF_INET, bind_addr, &sa.sin_addr) != 1 ||
        bind(ufd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        int err = errno;
        close(ufd);
        printf("{\"ok\":false,\"error\":\"udp_bind\",\"errno\":%d}\n", err);
        return;
    }
    socklen_t slen = sizeof(sa);
    if (getsockname(ufd, (struct sockaddr *)&sa, &slen) == 0) {
        g_rtp_port = ntohs(sa.sin_port);
    }
    g_rtp_fd = ufd;

    LumeMiracastEgressConfig ecfg;
    memset(&ecfg, 0, sizeof(ecfg));
    ecfg.tile_id = tile_id;
    ecfg.stream_id = 1u;
    ecfg.codec = LUME_WFD_VIDEO_CODEC_H264;
    ecfg.d2_unix_path = d2_sock;
    ecfg.d2_ring_slots = 8u;
    ecfg.d2_slot_bytes = 256u * 1024u;
    ecfg.audio_unix_path = (strcmp(laf1_sock, "-") != 0) ? laf1_sock : NULL;

    int rc = lume_miracast_egress_open(&ecfg, &g_egress);
    if (rc != 0) {
        stop_media();
        printf("{\"ok\":false,\"error\":\"egress_open\",\"rc\":%d}\n", rc);
        return;
    }

    rc = lume_wfd_mpegts_create(tile_id, on_demux_video, on_demux_audio, NULL, &g_demux);
    if (rc != 0) {
        stop_media();
        printf("{\"ok\":false,\"error\":\"mpegts_create\",\"rc\":%d}\n", rc);
        return;
    }

    atomic_store(&g_rtp_stop, false);
    if (pthread_create(&g_rtp_th, NULL, rtp_recv_thread, NULL) != 0) {
        stop_media();
        printf("{\"ok\":false,\"error\":\"pthread_create\"}\n");
        return;
    }
    g_rtp_running = true;
    printf("{\"ok\":true,\"bound_rtp_port\":%u,\"consented\":%s}\n",
           (unsigned)g_rtp_port,
           lume_miracast_egress_is_consented(g_egress) ? "true" : "false");
}

static void cmd_set_consent(const char *args) {
    int val = 0;
    if (sscanf(args, "%d", &val) != 1 || !g_egress) {
        printf("{\"ok\":false,\"error\":\"bad SET_CONSENT\"}\n");
        return;
    }
    lume_miracast_egress_set_consent(g_egress, val != 0);
    printf("{\"ok\":true,\"consented\":%s}\n",
           lume_miracast_egress_is_consented(g_egress) ? "true" : "false");
}

static void cmd_media_stats(void) {
    LumeMiracastEgressStats es;
    memset(&es, 0, sizeof(es));
    if (g_egress) lume_miracast_egress_get_stats(g_egress, &es);
    LumeWfdMpegTsStats ds;
    memset(&ds, 0, sizeof(ds));
    if (g_demux) lume_wfd_mpegts_get_stats(g_demux, &ds);
    printf("{\"ok\":true,\"bound_rtp_port\":%u,\"consented\":%s"
           ",\"video_aus_sent\":%" PRIu64 ",\"video_gated_drops\":%" PRIu64
           ",\"video_send_errors\":%" PRIu64
           ",\"audio_frames_sent\":%" PRIu64 ",\"audio_gated_drops\":%" PRIu64
           ",\"audio_send_errors\":%" PRIu64
           ",\"rtp_packets_ok\":%" PRIu64 ",\"ts_packets_ok\":%" PRIu64
           ",\"demux_video_aus\":%" PRIu64 ",\"demux_audio_frames\":%" PRIu64
           ",\"expected_server_rtp_port\":%u,\"rtp_last_src_port\":%u"
           ",\"rtp_wrong_src_port_drops\":%" PRIu64
           ",\"rtsp_state\":\"%s\"}\n",
           (unsigned)g_rtp_port, es.consent_approved ? "true" : "false",
           es.video_aus_sent, es.video_gated_drops, es.video_send_errors,
           es.audio_frames_sent, es.audio_gated_drops, es.audio_send_errors,
           ds.rtp_packets_ok, ds.ts_packets_ok,
           ds.video_aus_emitted, ds.audio_frames_emitted,
           (unsigned)atomic_load(&g_expected_server_rtp_port),
           (unsigned)atomic_load(&g_rtp_last_src_port),
           (uint64_t)atomic_load(&g_rtp_wrong_src_port_drops),
           g_rtsp_init ? lume_wfd_rtsp_state_str(g_rtsp.state) : "none");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("{\"ready\":true,\"pid\":%d}\n", (int)getpid());

    char line[2048];
    while (fgets(line, sizeof(line), stdin) != NULL) {
        size_t n = strlen(line);
        while (n > 0u && (line[n - 1u] == '\n' || line[n - 1u] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0u) continue;

        if (strncmp(line, "START_MICE ", 11u) == 0) {
            cmd_start_mice(line + 11);
        } else if (strcmp(line, "MICE_STATS") == 0) {
            cmd_mice_stats();
        } else if (strncmp(line, "RUN_RTSP ", 9u) == 0) {
            cmd_run_rtsp(line + 9);
        } else if (strcmp(line, "SEND_TEARDOWN") == 0) {
            cmd_send_teardown();
        } else if (strncmp(line, "START_MEDIA ", 12u) == 0) {
            cmd_start_media(line + 12);
        } else if (strncmp(line, "SET_CONSENT ", 12u) == 0) {
            cmd_set_consent(line + 12);
        } else if (strcmp(line, "MEDIA_STATS") == 0) {
            cmd_media_stats();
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
