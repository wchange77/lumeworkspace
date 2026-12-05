/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Headless E2E same-host media sender: links real rtc/ local_media_transport
 * sender (Linux AF_UNIX SOCK_SEQPACKET + sealed memfd + SO_PEERCRED; macOS
 * AF_UNIX SOCK_STREAM + unlinked shm + getpeereid) to send real H.264/H.265
 * Annex-B AUs with decoupled media_pts_us.
 */

#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_au_receiver.h"
#include "lume_local_media_transport.h"
#include "lume_rtc_wire.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static const uint8_t k_h264_idr[] = {
    0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28,
    0, 0, 1, 0x68, 0xEE,
    0, 0, 1, 0x65, 0x88, 0xAA, 0xBB
};
static const uint8_t k_h264_p[] = {0, 0, 0, 1, 0x41, 0x9A, 0xCC, 0xDD};
static const uint8_t k_h264_nonref[] = {0, 0, 0, 1, 0x01, 0x9A, 0xEE, 0xFF};

static const uint8_t k_h265_idr[] = {
    0, 0, 0, 1, 0x40, 0x01, 0x0C,
    0, 0, 1, 0x42, 0x01, 0x01,
    0, 0, 1, 0x44, 0x01, 0xC1,
    0, 0, 1, 0x26, 0x01, 0xAF, 0x55
};
static const uint8_t k_h265_trail_r[] = {0, 0, 0, 1, 0x02, 0x01, 0xD0, 0x66};
static const uint8_t k_h265_trail_n[] = {0, 0, 0, 1, 0x00, 0x01, 0x80, 0x11};

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static uint8_t g_h264_idr_frag[3072];
static uint8_t g_h265_idr_frag[3072];

static void init_frag_payloads(void) {
    memset(g_h264_idr_frag, 0xAA, sizeof g_h264_idr_frag);
    memcpy(g_h264_idr_frag, k_h264_idr, sizeof k_h264_idr);
    memset(g_h265_idr_frag, 0xAA, sizeof g_h265_idr_frag);
    memcpy(g_h265_idr_frag, k_h265_idr, sizeof k_h265_idr);
}

static int connect_net_socket(LumeAuTransport transport, const char* host, uint16_t port, int* out_fd) {
    *out_fd = -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        return -EINVAL;
    }

    int sock_type = (transport == LUME_AU_TRANSPORT_TCP) ? SOCK_STREAM : SOCK_DGRAM;
    int fd = socket(AF_INET, sock_type, 0);
    if (fd < 0) {
        return -errno;
    }

    struct timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 500000;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    if (transport == LUME_AU_TRANSPORT_TCP) {
        int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
        int crc = connect(fd, (const struct sockaddr*)&addr, sizeof addr);
        if (crc != 0) {
            if (errno != EINPROGRESS) {
                int err = errno;
                close(fd);
                return -err;
            }
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int prc;
            do {
                prc = poll(&pfd, 1, 1500);
            } while (prc < 0 && errno == EINTR);
            if (prc <= 0) {
                int err = (prc == 0) ? ETIMEDOUT : errno;
                close(fd);
                return -err;
            }
            int so_err = 0;
            socklen_t so_len = (socklen_t)sizeof so_err;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
                int err = (so_err != 0) ? so_err : errno;
                close(fd);
                return -err;
            }
        }
        if (flags >= 0) {
            (void)fcntl(fd, F_SETFL, flags);
        }
    } else {
        if (connect(fd, (const struct sockaddr*)&addr, sizeof addr) != 0) {
            int err = errno;
            close(fd);
            return -err;
        }
    }

    *out_fd = fd;
    return 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    (void)signal(SIGPIPE, SIG_IGN);
    init_frag_payloads();

    LumeLocalMediaSender* tx = NULL;
    int net_fd = -1;
    LumeAuTransport net_transport = LUME_AU_TRANSPORT_NONE;
    uint32_t net_tile_id = 0;
    uint32_t net_codec = 0;
    uint32_t net_stream_id = 1;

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
        if (strncmp(line, "CONNECT ", 8) == 0) {
            char sock_path[256] = {0}, codec_s[16] = {0};
            uint32_t tile_id = 0;
            if (sscanf(line + 8, "%255s %" SCNu32 " %15s", sock_path, &tile_id, codec_s) != 3) {
                printf("{\"ok\":false,\"error\":\"bad CONNECT args\"}\n");
                continue;
            }
            uint32_t codec = 0;
            if (strcmp(codec_s, "h264") == 0) {
                codec = LUME_CODEC_H264;
            } else if (strcmp(codec_s, "h265") == 0) {
                codec = LUME_CODEC_H265;
            } else {
                printf("{\"ok\":false,\"error\":\"unknown codec\"}\n");
                continue;
            }
            if (tx != NULL) {
                lume_local_media_sender_close(tx);
                tx = NULL;
            }
            if (net_fd >= 0) {
                close(net_fd);
                net_fd = -1;
                net_transport = LUME_AU_TRANSPORT_NONE;
            }
            LumeLocalMediaSenderConfig cfg;
            memset(&cfg, 0, sizeof cfg);
            cfg.socket_path = sock_path;
            cfg.tile_id = tile_id;
            cfg.codec = codec;
            cfg.ring_slots = LUME_LOCAL_MEDIA_MAX_SLOTS;
            cfg.slot_bytes = 64u * 1024u;
            int rc = lume_local_media_sender_connect(&cfg, &tx);
            printf("{\"ok\":%s,\"rc\":%d}\n", rc == 0 ? "true" : "false", rc);
        } else if (strncmp(line, "CONNECT_NET ", 12) == 0) {
            char transport_s[16] = {0}, host[128] = {0}, codec_s[16] = {0};
            uint32_t port = 0, tile_id = 0, stream_id = 1;
            int matched = sscanf(line + 12, "%15s %127s %" SCNu32 " %" SCNu32 " %15s %" SCNu32,
                                 transport_s, host, &port, &tile_id, codec_s, &stream_id);
            if (matched < 5 || port == 0 || port > 65535u) {
                printf("{\"ok\":false,\"error\":\"bad CONNECT_NET args\"}\n");
                continue;
            }
            LumeAuTransport tr = LUME_AU_TRANSPORT_NONE;
            if (strcmp(transport_s, "tcp") == 0) {
                tr = LUME_AU_TRANSPORT_TCP;
            } else if (strcmp(transport_s, "udp") == 0) {
                tr = LUME_AU_TRANSPORT_UDP;
            } else {
                printf("{\"ok\":false,\"error\":\"unknown transport\"}\n");
                continue;
            }
            uint32_t codec = 0;
            if (strcmp(codec_s, "h264") == 0) {
                codec = LUME_CODEC_H264;
            } else if (strcmp(codec_s, "h265") == 0) {
                codec = LUME_CODEC_H265;
            } else {
                printf("{\"ok\":false,\"error\":\"unknown codec\"}\n");
                continue;
            }
            if (tx != NULL) {
                lume_local_media_sender_close(tx);
                tx = NULL;
            }
            if (net_fd >= 0) {
                close(net_fd);
                net_fd = -1;
                net_transport = LUME_AU_TRANSPORT_NONE;
            }
            int fd = -1;
            int rc = connect_net_socket(tr, host, (uint16_t)port, &fd);
            if (rc == 0) {
                net_fd = fd;
                net_transport = tr;
                net_tile_id = tile_id;
                net_codec = codec;
                net_stream_id = (stream_id != 0u) ? stream_id : 1u;
            }
            printf("{\"ok\":%s,\"rc\":%d,\"transport\":\"%s\"}\n", rc == 0 ? "true" : "false", rc, transport_s);
        } else if (strncmp(line, "SEND ", 5) == 0) {
            char kind[32] = {0};
            uint64_t seq = 0, cap_ts = 0, pts_us = 0;
            if ((tx == NULL && net_fd < 0) ||
                sscanf(line + 5, "%31s %" SCNu64 " %" SCNu64 " %" SCNu64,
                       kind, &seq, &cap_ts, &pts_us) != 4) {
                printf("{\"ok\":false,\"error\":\"not connected or bad SEND args\"}\n");
                continue;
            }
            const uint8_t* au = NULL;
            size_t len = 0;
            uint32_t flags = 0;
            bool is_key = false;
            if (strcmp(kind, "h264_idr") == 0) {
                au = k_h264_idr;
                len = sizeof k_h264_idr;
                flags = LUME_LOCAL_MEDIA_FLAG_KEY;
                is_key = true;
            } else if (strcmp(kind, "h264_idr_frag") == 0) {
                au = g_h264_idr_frag;
                len = sizeof g_h264_idr_frag;
                flags = LUME_LOCAL_MEDIA_FLAG_KEY;
                is_key = true;
            } else if (strcmp(kind, "h264_p") == 0) {
                au = k_h264_p;
                len = sizeof k_h264_p;
            } else if (strcmp(kind, "h264_nonref") == 0) {
                au = k_h264_nonref;
                len = sizeof k_h264_nonref;
            } else if (strcmp(kind, "h265_idr") == 0) {
                au = k_h265_idr;
                len = sizeof k_h265_idr;
                flags = LUME_LOCAL_MEDIA_FLAG_KEY;
                is_key = true;
            } else if (strcmp(kind, "h265_idr_frag") == 0) {
                au = g_h265_idr_frag;
                len = sizeof g_h265_idr_frag;
                flags = LUME_LOCAL_MEDIA_FLAG_KEY;
                is_key = true;
            } else if (strcmp(kind, "h265_trail_r") == 0) {
                au = k_h265_trail_r;
                len = sizeof k_h265_trail_r;
            } else if (strcmp(kind, "h265_trail_n") == 0) {
                au = k_h265_trail_n;
                len = sizeof k_h265_trail_n;
            } else {
                printf("{\"ok\":false,\"error\":\"unknown au kind\"}\n");
                continue;
            }
            if (cap_ts == 0) {
                cap_ts = now_us();
            }
            int rc = 0;
            if (tx != NULL) {
                rc = lume_local_media_sender_send_au(tx, seq, cap_ts, pts_us, au, len, flags);
            } else {
                LumeAuHeader h;
                memset(&h, 0, sizeof h);
                h.codec = (uint8_t)net_codec;
                h.flags = is_key ? LUME_AU_FLAG_KEY : 0u;
                h.tile_id = net_tile_id;
                h.stream_id = net_stream_id;
                h.seq = seq;
                h.capture_ts_us = cap_ts;
                rc = lume_au_send(net_fd, net_transport, &h, au, len, LUME_AU_DEFAULT_FRAG);
            }
            printf("{\"ok\":%s,\"rc\":%d,\"seq\":%" PRIu64 ",\"capture_ts_us\":%" PRIu64 "}\n",
                   rc == 0 ? "true" : "false", rc, seq, cap_ts);
        } else if (strncmp(line, "POLL_IDR ", 9) == 0) {
            int timeout_ms = 0;
            if ((tx == NULL && net_fd < 0) || sscanf(line + 9, "%d", &timeout_ms) != 1) {
                printf("{\"ok\":false,\"error\":\"not connected or bad POLL_IDR\"}\n");
                continue;
            }
            if (tx != NULL) {
                LumeLocalMediaKeyRequest kr;
                memset(&kr, 0, sizeof kr);
                int rc = lume_local_media_sender_poll_key_request(tx, &kr, timeout_ms);
                printf("{\"ok\":true,\"rc\":%d,\"tile_id\":%" PRIu32 ",\"reason\":%" PRIu32
                       ",\"attempt\":%" PRIu32 "}\n",
                       rc, kr.tile_id, kr.reason, kr.attempt);
            } else {
                struct pollfd pfd;
                pfd.fd = net_fd;
                pfd.events = POLLIN;
                pfd.revents = 0;
                int prc;
                do {
                    prc = poll(&pfd, 1, timeout_ms);
                } while (prc < 0 && errno == EINTR);
                if (prc <= 0) {
                    printf("{\"ok\":true,\"rc\":%d,\"tile_id\":0,\"reason\":0,\"attempt\":0}\n",
                           prc == 0 ? 0 : -errno);
                } else {
                    uint8_t buf[LUME_AU_HEADER_BYTES + 8u];
                    ssize_t got = recv(net_fd, buf, sizeof buf, 0);
                    LumeAuKeyRequest kr;
                    memset(&kr, 0, sizeof kr);
                    if (got == (ssize_t)sizeof buf &&
                        lume_au_parse_key_request(buf, (size_t)got, &kr) == 0) {
                        printf("{\"ok\":true,\"rc\":1,\"tile_id\":%" PRIu32 ",\"reason\":%" PRIu32
                               ",\"attempt\":%" PRIu32 "}\n",
                               kr.tile_id, kr.reason, kr.attempt);
                    } else {
                        int err = (got < 0) ? -errno : -EBADMSG;
                        printf("{\"ok\":true,\"rc\":%d,\"tile_id\":0,\"reason\":0,\"attempt\":0}\n", err);
                    }
                }
            }
        } else if (strcmp(line, "CLOSE") == 0) {
            if (tx != NULL) {
                lume_local_media_sender_close(tx);
                tx = NULL;
            }
            if (net_fd >= 0) {
                close(net_fd);
                net_fd = -1;
                net_transport = LUME_AU_TRANSPORT_NONE;
            }
            printf("{\"ok\":true}\n");
        } else if (strcmp(line, "QUIT") == 0) {
            if (tx != NULL) {
                lume_local_media_sender_close(tx);
                tx = NULL;
            }
            if (net_fd >= 0) {
                close(net_fd);
                net_fd = -1;
                net_transport = LUME_AU_TRANSPORT_NONE;
            }
            printf("{\"ok\":true,\"quit\":true}\n");
            return 0;
        } else {
            printf("{\"ok\":false,\"error\":\"unknown command\"}\n");
        }
    }

    if (tx != NULL) {
        lume_local_media_sender_close(tx);
    }
    if (net_fd >= 0) {
        close(net_fd);
    }
    return 0;
}
