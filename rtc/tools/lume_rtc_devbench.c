/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume-rtc-devbench: on-device bench for liblume_rtc.so on an Android box.
 *
 * Feeds recorded Annex-B files through lume_rtc_tile_push_au at the stream
 * frame rate (one feeder thread per tile, capture_ts = local CLOCK_MONOTONIC)
 * and consumes frames on one render-like thread, so every latency number is
 * on one clock. Tile 0 is the focus tile; the rest are peripheral tiles.
 *
 *   adb shell 'cd /data/local/tmp/lume && LD_LIBRARY_PATH=. ./lume-rtc-devbench \
 *       --focus focus_1080p60.h264 --periph periph_720p15.h264 --tiles 4 --seconds 60'
 *
 * Options:
 *   --focus F --focus-fps 60 --focus-size 1920x1080
 *   --periph F --periph-fps 15 --periph-size 1280x720 --tiles N (1..8)
 *   --h265               both files are H.265
 *   --seconds S          run time (default 30)
 *   --hide-every-ms M    toggle tile 0 hidden <-> focus every M ms (resume test)
 *   --render-hz H        consume rate (default 0 = poll every 1 ms)
 *
 * Prints one line per second and a final "RESULT" line with key=value pairs.
 * shortcut: no Vulkan import here; frames are released right after consume,
 * so GPU time is not included. Upgrade when box/ runs on the device.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lume_rtc_android.h"

#define MAX_TILES 8

typedef struct Au {
    size_t off, len;
    bool irap;
} Au;

typedef struct Stream {
    uint8_t* buf;
    size_t size;
    Au* aus;
    size_t n;
} Stream;

typedef struct Tile {
    int idx;
    LumeRtcTile* t;
    const Stream* s;
    uint32_t fps;
    atomic_bool want_idr;
    atomic_bool hidden;
    uint64_t consumed, lat_n, lat_sum, lat_max;
    uint64_t lat_hist[512]; /* 0.25 ms buckets up to 128 ms */
    uint64_t last_consumed;
    pthread_t th;
} Tile;

static atomic_bool g_run = true;

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void sleep_until(uint64_t t_us) {
    struct timespec ts = {.tv_sec = (time_t)(t_us / 1000000u), .tv_nsec = (long)(t_us % 1000000u) * 1000};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
}

/* Splits at access unit delimiters (the test streams carry aud=1). */
static int load_stream(const char* path, bool h265, Stream* s) {
    FILE* f = fopen(path, "rb");
    if (!f) return -errno;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    s->buf = malloc((size_t)sz);
    if (!s->buf || fread(s->buf, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        return -EIO;
    }
    fclose(f);
    s->size = (size_t)sz;
    size_t cap = 4096;
    s->aus = malloc(cap * sizeof(Au));
    s->n = 0;
    const uint8_t* b = s->buf;
    for (size_t i = 0; i + 4 < s->size; i++) {
        if (b[i] || b[i + 1] || b[i + 2] != 1) continue;
        size_t sc = (i > 0 && b[i - 1] == 0) ? i - 1 : i; /* 4-byte start code */
        uint8_t h = b[i + 3];
        int type = h265 ? (h >> 1) & 0x3f : h & 0x1f;
        bool aud = h265 ? type == 35 : type == 9;
        bool irap = h265 ? (type >= 16 && type <= 21) : type == 5;
        if (aud) {
            if (s->n) s->aus[s->n - 1].len = sc - s->aus[s->n - 1].off;
            if (s->n == cap) s->aus = realloc(s->aus, (cap *= 2) * sizeof(Au));
            s->aus[s->n++] = (Au){.off = sc, .len = 0, .irap = false};
        } else if (irap && s->n) {
            s->aus[s->n - 1].irap = true;
        }
        i += 2;
    }
    if (s->n) s->aus[s->n - 1].len = s->size - s->aus[s->n - 1].off;
    return s->n ? 0 : -EINVAL;
}

static void on_idr(void* ctx, uint32_t tile_id, uint32_t reason, uint32_t attempt) {
    (void)tile_id;
    (void)reason;
    (void)attempt;
    atomic_store(&((Tile*)ctx)->want_idr, true);
}

static void* feeder(void* arg) {
    Tile* tl = arg;
    const Stream* s = tl->s;
    uint64_t period = 1000000u / tl->fps, next = mono_us(), seq = 1;
    size_t i = 0;
    while (atomic_load(&g_run)) {
        if (atomic_exchange(&tl->want_idr, false)) { /* like lume-au-send: jump to the next IRAP */
            size_t j = i;
            do {
                j = (j + 1) % s->n;
            } while (!s->aus[j].irap && j != i);
            i = j;
        }
        if (!atomic_load(&tl->hidden)) { /* a real sender pauses while hidden */
            const Au* a = &s->aus[i];
            lume_rtc_tile_push_au(tl->t, seq++, mono_us(), s->buf + a->off, a->len);
        }
        i = (i + 1) % s->n;
        if (i == 0) atomic_store(&tl->want_idr, false); /* file loops at an IRAP */
        next += period;
        sleep_until(next);
    }
    return NULL;
}

static uint64_t hist_pct(const Tile* tl, double p) {
    uint64_t want = (uint64_t)(p * (double)tl->lat_n), acc = 0;
    for (int b = 0; b < 512; b++) {
        acc += tl->lat_hist[b];
        if (acc > want) return (uint64_t)(b + 1) * 250u;
    }
    return 128000u;
}

static long rss_kb(void) {
    FILE* f = fopen("/proc/self/status", "r");
    char line[256];
    long v = -1;
    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, "VmRSS: %ld", &v) == 1) break;
    if (f) fclose(f);
    return v;
}

static int parse_size(const char* s, uint32_t* w, uint32_t* h) {
    return sscanf(s, "%ux%u", w, h) == 2 ? 0 : -1;
}

int main(int argc, char** argv) {
    const char *focus = NULL, *periph = NULL;
    uint32_t ffps = 60, pfps = 15, fw = 1920, fh = 1080, pw = 1280, ph = 720, render_hz = 0;
    int ntiles = 1, seconds = 30, hide_ms = 0;
    bool h265 = false;
    for (int a = 1; a < argc; a++) {
        const char* k = argv[a];
        const char* v = a + 1 < argc ? argv[a + 1] : NULL;
        if (!strcmp(k, "--h265")) { h265 = true; continue; }
        if (!v) { fprintf(stderr, "missing value for %s\n", k); return 2; }
        a++;
        if (!strcmp(k, "--focus")) focus = v;
        else if (!strcmp(k, "--periph")) periph = v;
        else if (!strcmp(k, "--focus-fps")) ffps = (uint32_t)atoi(v);
        else if (!strcmp(k, "--periph-fps")) pfps = (uint32_t)atoi(v);
        else if (!strcmp(k, "--focus-size")) parse_size(v, &fw, &fh);
        else if (!strcmp(k, "--periph-size")) parse_size(v, &pw, &ph);
        else if (!strcmp(k, "--tiles")) ntiles = atoi(v);
        else if (!strcmp(k, "--seconds")) seconds = atoi(v);
        else if (!strcmp(k, "--hide-every-ms")) hide_ms = atoi(v);
        else if (!strcmp(k, "--render-hz")) render_hz = (uint32_t)atoi(v);
        else { fprintf(stderr, "unknown option %s\n", k); return 2; }
    }
    if (!focus || ntiles < 1 || ntiles > MAX_TILES || (ntiles > 1 && !periph)) {
        fprintf(stderr, "usage: see the header of lume_rtc_devbench.c\n");
        return 2;
    }
    Stream sf = {0}, sp = {0};
    int rc = load_stream(focus, h265, &sf);
    if (rc) { fprintf(stderr, "load %s: %d\n", focus, rc); return 1; }
    if (ntiles > 1 && (rc = load_stream(periph, h265, &sp))) { fprintf(stderr, "load %s: %d\n", periph, rc); return 1; }
    printf("streams: focus %zu AUs%s periph %zu AUs, codec %s, tiles %d\n", sf.n, "", sp.n, h265 ? "h265" : "h264", ntiles);

    static Tile tiles[MAX_TILES];
    for (int i = 0; i < ntiles; i++) {
        Tile* tl = &tiles[i];
        tl->idx = i;
        tl->s = i == 0 ? &sf : &sp;
        tl->fps = i == 0 ? ffps : pfps;
        LumeRtcTileConfig cfg = {
            .tile_id = (uint32_t)i,
            .codec = h265 ? LUME_CODEC_H265 : LUME_CODEC_H264,
            .width = i == 0 ? fw : pw,
            .height = i == 0 ? fh : ph,
            .initial = i == 0 ? LUME_TILE_FOCUS : LUME_TILE_PERIPHERAL,
            .rx_transport = LUME_AU_TRANSPORT_NONE,
            .request_idr = on_idr,
            .ctx = tl,
        };
        if ((rc = lume_rtc_tile_create(&cfg, &tl->t)) || (rc = lume_rtc_tile_start(tl->t))) {
            fprintf(stderr, "tile %d create/start: %d%s\n", i, rc, rc == -ENODEV ? " (no hardware decoder)" : "");
            return 1;
        }
    }
    long rss0 = rss_kb();
    uint64_t t0 = mono_us();
    for (int i = 0; i < ntiles; i++) pthread_create(&tiles[i].th, NULL, feeder, &tiles[i]);

    uint64_t next_print = t0 + 1000000u, next_hide = hide_ms ? t0 + (uint64_t)hide_ms * 1000u : UINT64_MAX;
    uint64_t end = t0 + (uint64_t)seconds * 1000000u, render_period = render_hz ? 1000000u / render_hz : 1000u;
    uint64_t next_render = t0;
    long rss_max = rss0;
    while (mono_us() < end) {
        uint64_t now = mono_us();
        for (int i = 0; i < ntiles; i++) {
            LumeFrameDescriptor d;
            LumeFrameToken tok;
            if (lume_rtc_tile_consume_latest_ahb(tiles[i].t, &d, &tok) == 1) {
                uint64_t lat = mono_us() - d.capture_ts_us;
                Tile* tl = &tiles[i];
                tl->consumed++;
                tl->lat_n++;
                tl->lat_sum += lat;
                if (lat > tl->lat_max) tl->lat_max = lat;
                uint64_t b = lat / 250u;
                tl->lat_hist[b < 511 ? b : 511]++;
                lume_rtc_tile_release_frame(tl->t, tok);
            }
        }
        if (now >= next_hide) {
            bool h = !atomic_load(&tiles[0].hidden);
            atomic_store(&tiles[0].hidden, h);
            lume_rtc_tile_set_visibility(tiles[0].t, h ? LUME_TILE_HIDDEN : LUME_TILE_FOCUS);
            next_hide += (uint64_t)hide_ms * 1000u;
        }
        if (now >= next_print) {
            long rss = rss_kb();
            if (rss > rss_max) rss_max = rss;
            printf("t=%3us rss=%ldKB", (unsigned)((now - t0) / 1000000u), rss);
            for (int i = 0; i < ntiles; i++) {
                LumeRtcTileStats st;
                lume_rtc_tile_get_stats(tiles[i].t, &st);
                Tile* tl = &tiles[i];
                printf(" | T%d fps=%llu p50=%.1fms p99=%.1fms err=%llu idr=%llu out=%u", i,
                       (unsigned long long)(tl->consumed - tl->last_consumed), st.ingress.ready_p50_us / 1000.0,
                       st.ingress.ready_p99_us / 1000.0, (unsigned long long)st.ingress.qos.decode_errors,
                       (unsigned long long)st.ingress.qos.idr_requests, st.ingress.outstanding);
                tl->last_consumed = tl->consumed;
            }
            printf("\n");
            fflush(stdout);
            next_print += 1000000u;
        }
        next_render += render_period;
        sleep_until(next_render);
    }
    atomic_store(&g_run, false);
    for (int i = 0; i < ntiles; i++) pthread_join(tiles[i].th, NULL);
    double secs = (mono_us() - t0) / 1e6;
    long rss1 = rss_kb();
    int fail = 0;
    for (int i = 0; i < ntiles; i++) {
        Tile* tl = &tiles[i];
        LumeRtcTileStats st;
        lume_rtc_tile_get_stats(tl->t, &st);
        const LumeTileQosStats* q = &st.ingress.qos;
        printf("RESULT tile=%d fps=%.2f consumed=%llu push_to_consume_p50_ms=%.2f p99_ms=%.2f max_ms=%.2f "
               "ready_p50_ms=%.2f ready_p99_ms=%.2f ready_max_ms=%.2f decode_errors=%llu idr_requests=%llu "
               "decoder_rejected=%llu dropped_full=%llu dropped_invalid=%llu resumes=%u resume_max_ms=%.1f "
               "resume_avg_ms=%.1f resumes_over_budget=%u\n",
               i, tl->consumed / secs, (unsigned long long)tl->consumed, hist_pct(tl, 0.50) / 1000.0,
               hist_pct(tl, 0.99) / 1000.0, tl->lat_max / 1000.0, st.ingress.ready_p50_us / 1000.0,
               st.ingress.ready_p99_us / 1000.0, st.ingress.ready_max_us / 1000.0,
               (unsigned long long)q->decode_errors, (unsigned long long)q->idr_requests,
               (unsigned long long)st.ingress.decoder_rejected, (unsigned long long)st.ingress.dropped_full,
               (unsigned long long)st.ingress.dropped_invalid, q->resumes, q->resume_max_us / 1000.0,
               q->resumes ? (double)q->resume_sum_us / q->resumes / 1000.0 : 0.0, q->resumes_over_budget);
        lume_rtc_tile_stop(tl->t);
        int d = lume_rtc_tile_destroy(tl->t);
        if (d) { printf("RESULT tile=%d destroy=%d\n", i, d); fail = 1; }
        if (q->decode_errors) fail = 1;
    }
    printf("RESULT rss_start_kb=%ld rss_max_kb=%ld rss_end_kb=%ld seconds=%.1f\n", rss0, rss_max, rss1, secs);
    return fail;
}
