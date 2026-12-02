/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume-au-send: streams an Annex-B file to a LAU1 receiver (lume_au_receiver.h),
 * for bring-up before MiniRTC: from a PC to the box (adb forward, or a trusted
 * LAN), or on the box itself.
 *
 * AUs go out at --fps from the file's first IRAP, with seq +1 per AU. A
 * key-frame request from the receiver makes it jump to the next IRAP in the
 * file, as an encoder forces one. The file loops. Test streams:
 * tools/gen-test-streams.sh.
 *
 * usage: lume-au-send --file F --port N [--host 127.0.0.1] [--tcp] [--h265]
 *                     [--tile 0] [--fps 60] [--seconds 0 = forever] [--frag 1200]
 */

#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "lume_annexb.h"
#include "lume_au_receiver.h"

#define KEY_REQUEST_BYTES (LUME_AU_HEADER_BYTES + 8u)

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void sleep_until(uint64_t t) {
    uint64_t now = mono_us();
    if (t > now) {
        struct timespec ts = {(time_t)((t - now) / 1000000u), (long)((t - now) % 1000000u) * 1000L};
        nanosleep(&ts, NULL);
    }
}

static int usage(void) {
    fprintf(stderr, "usage: lume-au-send --file F --port N [--host 127.0.0.1] [--tcp] [--h265] [--tile 0]\n"
                    "                    [--fps 60] [--seconds 0] [--frag %u]\n",
            LUME_AU_DEFAULT_FRAG);
    return 2;
}

static uint8_t* read_file(const char* path, size_t* len) {
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    size_t cap = 1u << 20, n = 0;
    uint8_t* buf = malloc(cap);
    while (buf != NULL) {
        n += fread(buf + n, 1, cap - n, f);
        if (n < cap) {
            break;
        }
        uint8_t* bigger = cap < (1u << 30) ? realloc(buf, cap * 2) : NULL;
        if (bigger == NULL) {
            free(buf);
            buf = NULL;
        }
        buf = bigger;
        cap *= 2;
    }
    fclose(f);
    *len = n;
    return buf;
}

static int connect_to(const char* host, const char* port, bool tcp) {
    struct addrinfo hints, *ai = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = tcp ? SOCK_STREAM : SOCK_DGRAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
    if (getaddrinfo(host, port, &hints, &ai) != 0 || ai == NULL) {
        return -1;
    }
    int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd >= 0 && connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
        close(fd);
        fd = -1;
    }
    freeaddrinfo(ai);
    return fd;
}

/* Reads whatever key-frame requests have arrived; returns how many. */
static int poll_key_requests(int fd, bool tcp, uint8_t* acc, size_t* acc_len) {
    int got = 0;
    for (;;) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 0) <= 0) {
            return got;
        }
        uint8_t buf[256];
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n <= 0) {
            return tcp && n == 0 ? -1 : got; /* TCP: the receiver hung up */
        }
        if (!tcp) {
            LumeAuKeyRequest kr;
            got += lume_au_parse_key_request(buf, (size_t)n, &kr) == 0;
            continue;
        }
        for (ssize_t i = 0; i < n; ++i) { /* TCP: 52-byte messages in a byte stream */
            acc[(*acc_len)++] = buf[i];
            if (*acc_len == KEY_REQUEST_BYTES) {
                LumeAuKeyRequest kr;
                got += lume_au_parse_key_request(acc, *acc_len, &kr) == 0;
                *acc_len = 0;
            }
        }
    }
}

int main(int argc, char** argv) {
    const char *file = NULL, *host = "127.0.0.1", *port = NULL;
    bool tcp = false;
    uint32_t codec = LUME_CODEC_H264, tile = 0, fps = 60, seconds = 0, frag = LUME_AU_DEFAULT_FRAG;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : NULL;
        if (strcmp(a, "--tcp") == 0) {
            tcp = true;
        } else if (strcmp(a, "--h265") == 0) {
            codec = LUME_CODEC_H265;
        } else if (v == NULL) {
            return usage();
        } else if (strcmp(a, "--file") == 0) {
            file = v, ++i;
        } else if (strcmp(a, "--host") == 0) {
            host = v, ++i;
        } else if (strcmp(a, "--port") == 0) {
            port = v, ++i;
        } else if (strcmp(a, "--tile") == 0) {
            tile = (uint32_t)strtoul(v, NULL, 10), ++i;
        } else if (strcmp(a, "--fps") == 0) {
            fps = (uint32_t)strtoul(v, NULL, 10), ++i;
        } else if (strcmp(a, "--seconds") == 0) {
            seconds = (uint32_t)strtoul(v, NULL, 10), ++i;
        } else if (strcmp(a, "--frag") == 0) {
            frag = (uint32_t)strtoul(v, NULL, 10), ++i;
        } else {
            return usage();
        }
    }
    if (file == NULL || port == NULL || fps == 0 || fps > 1000) {
        return usage();
    }
    signal(SIGPIPE, SIG_IGN);

    size_t len = 0;
    uint8_t* data = read_file(file, &len);
    LumeAu* aus = NULL;
    long n = data != NULL ? lume_annexb_split(data, len, codec, &aus) : -1;
    long first_key = -1;
    for (long i = 0; i < n && first_key < 0; ++i) {
        first_key = aus[i].key ? i : -1;
    }
    if (n <= 0 || first_key < 0) {
        fprintf(stderr, "lume-au-send: %s: no access units with an IRAP\n", file);
        return 1;
    }
    int fd = connect_to(host, port, tcp);
    if (fd < 0) {
        fprintf(stderr, "lume-au-send: cannot reach %s:%s (numeric address and port)\n", host, port);
        return 1;
    }
    printf("lume-au-send: %ld AUs from %s -> %s:%s over %s, tile %u, %u fps\n", n, file, host, port,
           tcp ? "tcp" : "udp", tile, fps);

    uint32_t stream = (uint32_t)(mono_us() ^ ((uint64_t)getpid() << 16));
    uint64_t seq = 1, sent = 0, keys = 0, requests = 0, refused = 0;
    uint64_t start = mono_us(), next = start, report = start + 1000000u;
    uint64_t end = seconds != 0 ? start + (uint64_t)seconds * 1000000u : UINT64_MAX;
    uint8_t acc[KEY_REQUEST_BYTES];
    size_t acc_len = 0;
    long i = first_key;
    int rc = 0;
    while (mono_us() < end) {
        int req = poll_key_requests(fd, tcp, acc, &acc_len);
        if (req < 0) {
            fprintf(stderr, "lume-au-send: receiver closed the connection\n");
            rc = 1;
            break;
        }
        requests += (uint64_t)req;
        if (req > 0 && !aus[i].key) { /* "force" an IDR: skip ahead to the next one */
            do {
                i = i + 1 < n ? i + 1 : first_key;
            } while (!aus[i].key);
        }
        LumeAuHeader h;
        memset(&h, 0, sizeof h);
        h.codec = (uint8_t)codec;
        h.flags = aus[i].key ? LUME_AU_FLAG_KEY : 0;
        h.tile_id = tile;
        h.stream_id = stream;
        h.seq = seq++;
        h.capture_ts_us = mono_us();
        int r = lume_au_send(fd, tcp ? LUME_AU_TRANSPORT_TCP : LUME_AU_TRANSPORT_UDP, &h, data + aus[i].off,
                             aus[i].len, frag);
        if (r == -ECONNREFUSED && !tcp) {
            refused++; /* UDP: nobody listening yet (or the app restarted); keep going */
        } else if (r != 0) {
            fprintf(stderr, "lume-au-send: send failed (%d)\n", r);
            rc = 1;
            break;
        } else {
            sent++;
            keys += aus[i].key;
        }
        i = i + 1 < n ? i + 1 : first_key;
        if (mono_us() >= report) {
            printf("sent %llu AUs (%llu IRAP), key-frame requests %llu\n", (unsigned long long)sent,
                   (unsigned long long)keys, (unsigned long long)requests);
            fflush(stdout);
            report += 1000000u;
        }
        next += 1000000u / fps;
        sleep_until(next);
    }
    printf("done: sent %llu AUs (%llu IRAP), key-frame requests %llu, refused %llu\n", (unsigned long long)sent,
           (unsigned long long)keys, (unsigned long long)requests, (unsigned long long)refused);
    close(fd);
    free(aus);
    free(data);
    return rc;
}
