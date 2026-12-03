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
 *   --swap-tiles         with --tiles >= 2 and --hide-every-ms, alternate hiding
 *                        tile 0 and tile 1 to exercise multi-tile warm reclamation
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
    atomic_uint_fast64_t seq;
    uint64_t consumed, lat_n, lat_max;
    uint64_t lat_hist[512]; /* 0.25 ms buckets up to 128 ms */
    uint64_t last_consumed;
    bool resume_armed;
    uint64_t resume_min_seq;
    uint64_t stale_after_resume;
    uint32_t last_resumes;
    uint64_t* resume_us;
    size_t resume_n, resume_cap;
    pthread_t th;
} Tile;

static atomic_bool g_run = true;

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void sleep_until(uint64_t t_us) {
    struct timespec ts = {.tv_sec = (time_t)(t_us / 1000000u), .tv_nsec = (long)(t_us % 1000000u) * 1000L};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
}

static void free_stream(Stream* s) {
    free(s->buf);
    free(s->aus);
    s->buf = NULL;
    s->aus = NULL;
    s->size = 0;
    s->n = 0;
}

/* Splits at access unit delimiters (the test streams carry aud=1). */
static int load_stream(const char* path, bool h265, Stream* s) {
    *s = (Stream){0};
    FILE* f = fopen(path, "rb");
    if (!f) {
        return errno ? -errno : -EIO;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -EIO;
    }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return sz == 0 ? -EINVAL : -EIO;
    }
    s->buf = malloc((size_t)sz);
    if (!s->buf) {
        fclose(f);
        return -ENOMEM;
    }
    if (fread(s->buf, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        free_stream(s);
        return -EIO;
    }
    fclose(f);
    s->size = (size_t)sz;
    size_t cap = 4096;
    s->aus = malloc(cap * sizeof(Au));
    if (!s->aus) {
        free_stream(s);
        return -ENOMEM;
    }
    const uint8_t* b = s->buf;
    for (size_t i = 0; i + 4 < s->size; i++) {
        if (b[i] || b[i + 1] || b[i + 2] != 1) {
            continue;
        }
        size_t sc = (i > 0 && b[i - 1] == 0) ? i - 1 : i; /* 4-byte start code */
        uint8_t h = b[i + 3];
        int type = h265 ? (h >> 1) & 0x3f : h & 0x1f;
        bool aud = h265 ? type == 35 : type == 9;
        bool irap = h265 ? (type >= 16 && type <= 21) : type == 5;
        if (aud) {
            if (s->n) {
                s->aus[s->n - 1].len = sc - s->aus[s->n - 1].off;
            }
            if (s->n == cap) {
                if (cap > SIZE_MAX / 2u / sizeof(Au)) {
                    free_stream(s);
                    return -ENOMEM;
                }
                size_t next_cap = cap * 2u;
                Au* grown = realloc(s->aus, next_cap * sizeof(Au));
                if (!grown) {
                    free_stream(s);
                    return -ENOMEM;
                }
                s->aus = grown;
                cap = next_cap;
            }
            s->aus[s->n++] = (Au){.off = sc, .len = 0, .irap = false};
        } else if (irap && s->n) {
            s->aus[s->n - 1].irap = true;
        }
        i += 2;
    }
    if (s->n == 0) {
        free_stream(s);
        return -EINVAL;
    }
    s->aus[s->n - 1].len = s->size - s->aus[s->n - 1].off;
    return 0;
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
    uint64_t period = 1000000u / tl->fps, next = mono_us();
    size_t i = 0;
    while (atomic_load(&g_run)) {
        if (!atomic_load(&tl->hidden)) { /* a real sender pauses while hidden */
            if (atomic_exchange(&tl->want_idr, false)) { /* like lume-au-send: jump to the next IRAP */
                size_t j = i;
                do {
                    j = (j + 1) % s->n;
                } while (!s->aus[j].irap && j != i);
                i = j;
            }
            const Au* a = &s->aus[i];
            uint64_t seq = atomic_fetch_add(&tl->seq, 1u) + 1u;
            lume_rtc_tile_push_au(tl->t, seq, mono_us(), s->buf + a->off, a->len);
            i = (i + 1) % s->n;
            if (i == 0) {
                atomic_store(&tl->want_idr, false); /* file loops at an IRAP */
            }
        }
        next += period;
        uint64_t now = mono_us();
        if (next < now) {
            next = now;
        }
        sleep_until(next);
    }
    return NULL;
}

static uint64_t hist_pct(const Tile* tl, double p) {
    if (tl->lat_n == 0) {
        return 0;
    }
    uint64_t want = (uint64_t)(p * (double)tl->lat_n), acc = 0;
    for (int b = 0; b < 512; b++) {
        acc += tl->lat_hist[b];
        if (acc > want) {
            return (uint64_t)(b + 1) * 250u;
        }
    }
    return 128000u;
}

static int cmp_u64(const void* a, const void* b) {
    uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return (x > y) - (x < y);
}

static uint64_t resume_pct(Tile* tl, double pct) {
    if (tl->resume_n == 0) {
        return 0;
    }
    qsort(tl->resume_us, tl->resume_n, sizeof tl->resume_us[0], cmp_u64);
    size_t idx = (size_t)((pct / 100.0) * (double)tl->resume_n + 0.999999999);
    if (idx == 0) {
        idx = 1;
    }
    if (idx > tl->resume_n) {
        idx = tl->resume_n;
    }
    return tl->resume_us[idx - 1];
}

static void sample_resume(Tile* tl) {
    LumeRtcTileStats st;
    lume_rtc_tile_get_stats(tl->t, &st);
    if (st.ingress.qos.resumes <= tl->last_resumes) {
        return;
    }
    tl->last_resumes = st.ingress.qos.resumes;
    tl->resume_armed = false;
    if (tl->resume_n == tl->resume_cap) {
        size_t next_cap = tl->resume_cap ? tl->resume_cap * 2u : 64u;
        if (next_cap > SIZE_MAX / sizeof tl->resume_us[0]) {
            return;
        }
        uint64_t* grown = realloc(tl->resume_us, next_cap * sizeof tl->resume_us[0]);
        if (!grown) {
            return;
        }
        tl->resume_us = grown;
        tl->resume_cap = next_cap;
    }
    tl->resume_us[tl->resume_n++] = st.ingress.qos.resume_last_us;
}

static long rss_kb(void) {
    FILE* f = fopen("/proc/self/status", "r");
    char line[256];
    long v = -1;
    while (f && fgets(line, sizeof line, f)) {
        if (sscanf(line, "VmRSS: %ld", &v) == 1) {
            break;
        }
    }
    if (f) {
        fclose(f);
    }
    return v;
}

static int parse_u32(const char* s, uint32_t min, uint32_t max, uint32_t* out) {
    if (s == NULL || s[0] < '0' || s[0] > '9') {
        return -1;
    }
    errno = 0;
    char* end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < min || v > max) {
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static int parse_size(const char* s, uint32_t* w, uint32_t* h) {
    if (s == NULL || s[0] < '0' || s[0] > '9') {
        return -1;
    }
    errno = 0;
    char* sep = NULL;
    unsigned long pw = strtoul(s, &sep, 10);
    if (errno != 0 || sep == s || *sep != 'x' || sep[1] < '0' || sep[1] > '9') {
        return -1;
    }
    char* end = NULL;
    unsigned long ph = strtoul(sep + 1, &end, 10);
    if (errno != 0 || end == sep + 1 || *end != '\0' || pw == 0 || ph == 0 || pw > INT32_MAX || ph > INT32_MAX) {
        return -1;
    }
    *w = (uint32_t)pw;
    *h = (uint32_t)ph;
    return 0;
}

int main(int argc, char** argv) {
    const char *focus = NULL, *periph = NULL;
    uint32_t ffps = 60, pfps = 15, fw = 1920, fh = 1080, pw = 1280, ph = 720, render_hz = 0;
    uint32_t ntiles_u = 1, seconds = 30, hide_ms = 0;
    bool h265 = false, swap_tiles = false;
    for (int a = 1; a < argc; a++) {
        const char* k = argv[a];
        const char* v = a + 1 < argc ? argv[a + 1] : NULL;
        if (!strcmp(k, "--h265")) {
            h265 = true;
            continue;
        }
        if (!strcmp(k, "--swap-tiles")) {
            swap_tiles = true;
            continue;
        }
        if (!v) {
            fprintf(stderr, "missing value for %s\n", k);
            return 2;
        }
        a++;
        int bad = 0;
        if (!strcmp(k, "--focus")) {
            focus = v;
        } else if (!strcmp(k, "--periph")) {
            periph = v;
        } else if (!strcmp(k, "--focus-fps")) {
            bad = parse_u32(v, 1u, 1000000u, &ffps);
        } else if (!strcmp(k, "--periph-fps")) {
            bad = parse_u32(v, 1u, 1000000u, &pfps);
        } else if (!strcmp(k, "--focus-size")) {
            bad = parse_size(v, &fw, &fh);
        } else if (!strcmp(k, "--periph-size")) {
            bad = parse_size(v, &pw, &ph);
        } else if (!strcmp(k, "--tiles")) {
            bad = parse_u32(v, 1u, MAX_TILES, &ntiles_u);
        } else if (!strcmp(k, "--seconds")) {
            bad = parse_u32(v, 1u, 86400u * 365u, &seconds);
        } else if (!strcmp(k, "--hide-every-ms")) {
            bad = parse_u32(v, 0u, 86400u * 1000u, &hide_ms);
        } else if (!strcmp(k, "--render-hz")) {
            bad = parse_u32(v, 0u, 1000000u, &render_hz);
        } else {
            fprintf(stderr, "unknown option %s\n", k);
            return 2;
        }
        if (bad != 0) {
            fprintf(stderr, "invalid value for %s: %s\n", k, v);
            return 2;
        }
    }
    int ntiles = (int)ntiles_u;
    if (!focus || (ntiles > 1 && !periph) || (swap_tiles && (ntiles < 2 || hide_ms == 0))) {
        fprintf(stderr, "usage: see the header of lume_rtc_devbench.c\n");
        return 2;
    }
    Stream sf = {0}, sp = {0};
    int rc = load_stream(focus, h265, &sf);
    if (rc) {
        fprintf(stderr, "load %s: %d\n", focus, rc);
        return 1;
    }
    if (ntiles > 1 && (rc = load_stream(periph, h265, &sp))) {
        fprintf(stderr, "load %s: %d\n", periph, rc);
        free_stream(&sf);
        return 1;
    }
    printf("streams: focus %zu AUs periph %zu AUs, codec %s, tiles %d\n", sf.n, sp.n, h265 ? "h265" : "h264", ntiles);

    static Tile tiles[MAX_TILES];
    int opened = 0;
    int started_threads = 0;
    for (int i = 0; i < ntiles; i++) {
        Tile* tl = &tiles[i];
        tl->idx = i;
        tl->s = i == 0 ? &sf : &sp;
        tl->fps = i == 0 ? ffps : pfps;
        LumeTileVisibility init_vis = i == 0 ? LUME_TILE_FOCUS : (swap_tiles && i == 1 ? LUME_TILE_HIDDEN : LUME_TILE_PERIPHERAL);
        atomic_store(&tl->hidden, init_vis == LUME_TILE_HIDDEN);
        LumeRtcTileConfig cfg = {
            .tile_id = (uint32_t)i,
            .codec = h265 ? LUME_CODEC_H265 : LUME_CODEC_H264,
            .width = i == 0 ? fw : pw,
            .height = i == 0 ? fh : ph,
            .initial = init_vis,
            .rx_transport = LUME_AU_TRANSPORT_NONE,
            .request_idr = on_idr,
            .ctx = tl,
        };
        if ((rc = lume_rtc_tile_create(&cfg, &tl->t)) != 0) {
            fprintf(stderr, "tile %d create: %d%s\n", i, rc, rc == -ENODEV ? " (no hardware decoder)" : "");
            goto cleanup_fail;
        }
        opened = i + 1;
        if ((rc = lume_rtc_tile_start(tl->t)) != 0) {
            fprintf(stderr, "tile %d start: %d%s\n", i, rc, rc == -ENODEV ? " (no hardware decoder)" : "");
            goto cleanup_fail;
        }
    }
    long rss0 = rss_kb();
    uint64_t t0 = mono_us();
    for (int i = 0; i < ntiles; i++) {
        int trc = pthread_create(&tiles[i].th, NULL, feeder, &tiles[i]);
        if (trc != 0) {
            fprintf(stderr, "tile %d pthread_create: %d\n", i, trc);
            goto cleanup_fail;
        }
        started_threads = i + 1;
    }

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
                uint64_t now_c = mono_us();
                uint64_t lat = now_c > d.capture_ts_us ? now_c - d.capture_ts_us : 0;
                Tile* tl = &tiles[i];
                tl->consumed++;
                tl->lat_n++;
                if (lat > tl->lat_max) {
                    tl->lat_max = lat;
                }
                uint64_t b = lat / 250u;
                tl->lat_hist[b < 511 ? b : 511]++;
                if (tl->resume_armed && d.frame_seq < tl->resume_min_seq) {
                    tl->stale_after_resume++;
                }
                lume_rtc_tile_release_frame(tl->t, tok);
                if (tl->resume_armed) {
                    sample_resume(tl);
                }
            }
        }
        if (hide_ms != 0 && now >= next_hide) {
            bool h = !atomic_load(&tiles[0].hidden);
            if (h) {
                if (tiles[0].resume_armed) {
                    sample_resume(&tiles[0]);
                }
                atomic_store(&tiles[0].hidden, true);
                lume_rtc_tile_set_visibility(tiles[0].t, LUME_TILE_HIDDEN);
                if (swap_tiles) {
                    tiles[1].resume_min_seq = atomic_load(&tiles[1].seq) + 1u;
                    lume_rtc_tile_set_visibility(tiles[1].t, LUME_TILE_PERIPHERAL);
                    tiles[1].resume_armed = true;
                    atomic_store(&tiles[1].hidden, false);
                }
            } else {
                if (swap_tiles) {
                    if (tiles[1].resume_armed) {
                        sample_resume(&tiles[1]);
                    }
                    atomic_store(&tiles[1].hidden, true);
                    lume_rtc_tile_set_visibility(tiles[1].t, LUME_TILE_HIDDEN);
                }
                tiles[0].resume_min_seq = atomic_load(&tiles[0].seq) + 1u;
                lume_rtc_tile_set_visibility(tiles[0].t, LUME_TILE_FOCUS);
                tiles[0].resume_armed = true;
                atomic_store(&tiles[0].hidden, false);
            }
            uint64_t after_hide = mono_us();
            next_hide += (uint64_t)hide_ms * 1000u;
            if (next_hide <= after_hide) {
                next_hide = after_hide + (uint64_t)hide_ms * 1000u;
            }
        }
        if (now >= next_print) {
            long rss = rss_kb();
            if (rss > rss_max) {
                rss_max = rss;
            }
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
            if (next_print <= now) {
                next_print = now + 1000000u;
            }
        }
        next_render += render_period;
        uint64_t after = mono_us();
        if (next_render < after) {
            next_render = after;
        }
        sleep_until(next_render);
    }
    atomic_store(&g_run, false);
    for (int i = 0; i < ntiles; i++) {
        pthread_join(tiles[i].th, NULL);
    }
    double secs = (mono_us() - t0) / 1e6;
    if (secs <= 0.0) {
        secs = 1e-6;
    }
    long rss1 = rss_kb();
    int fail = 0;
    for (int i = 0; i < ntiles; i++) {
        Tile* tl = &tiles[i];
        if (tl->resume_armed) {
            sample_resume(tl);
        }
        LumeRtcTileStats st;
        lume_rtc_tile_get_stats(tl->t, &st);
        const LumeTileQosStats* q = &st.ingress.qos;
        printf("RESULT tile=%d fps=%.2f consumed=%llu push_to_consume_p50_ms=%.2f p99_ms=%.2f max_ms=%.2f "
               "ready_p50_ms=%.2f ready_p99_ms=%.2f ready_max_ms=%.2f decode_errors=%llu idr_requests=%llu "
               "decoder_rejected=%llu dropped_full=%llu dropped_invalid=%llu resumes=%u resume_p50_ms=%.1f "
               "resume_p95_ms=%.1f resume_max_ms=%.1f resume_avg_ms=%.1f resumes_over_budget=%u "
               "stale_after_resume=%llu\n",
               i, tl->consumed / secs, (unsigned long long)tl->consumed, hist_pct(tl, 0.50) / 1000.0,
               hist_pct(tl, 0.99) / 1000.0, tl->lat_max / 1000.0, st.ingress.ready_p50_us / 1000.0,
               st.ingress.ready_p99_us / 1000.0, st.ingress.ready_max_us / 1000.0,
               (unsigned long long)q->decode_errors, (unsigned long long)q->idr_requests,
               (unsigned long long)st.ingress.decoder_rejected, (unsigned long long)st.ingress.dropped_full,
               (unsigned long long)st.ingress.dropped_invalid, q->resumes, resume_pct(tl, 50.0) / 1000.0,
               resume_pct(tl, 95.0) / 1000.0, q->resume_max_us / 1000.0,
               q->resumes ? (double)q->resume_sum_us / q->resumes / 1000.0 : 0.0, q->resumes_over_budget,
               (unsigned long long)tl->stale_after_resume);
        free(tl->resume_us);
        tl->resume_us = NULL;
        lume_rtc_tile_stop(tl->t);
        int d = lume_rtc_tile_destroy(tl->t);
        if (d) {
            printf("RESULT tile=%d destroy=%d\n", i, d);
            fail = 1;
        }
        if (q->decode_errors || tl->stale_after_resume) {
            fail = 1;
        }
    }
    printf("RESULT rss_start_kb=%ld rss_max_kb=%ld rss_end_kb=%ld seconds=%.1f\n", rss0, rss_max, rss1, secs);
    free_stream(&sp);
    free_stream(&sf);
    return fail;

cleanup_fail:
    atomic_store(&g_run, false);
    for (int i = 0; i < started_threads; i++) {
        pthread_join(tiles[i].th, NULL);
    }
    for (int i = 0; i < opened; i++) {
        free(tiles[i].resume_us);
        tiles[i].resume_us = NULL;
        lume_rtc_tile_stop(tiles[i].t);
        (void)lume_rtc_tile_destroy(tiles[i].t);
        tiles[i].t = NULL;
    }
    free_stream(&sp);
    free_stream(&sf);
    return 1;
}
