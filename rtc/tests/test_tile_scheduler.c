/* SPDX-License-Identifier: GPL-3.0-only */
/* Six concurrent decoders driven through the public transport seam. */
#define _POSIX_C_SOURCE 200809L
#include "fake_ndk.h"
#include "lume_hist.h"
#include "lume_rtc_wire.h"
#include "lume_tile_scheduler.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

enum { TILES = LUME_TILE_SCHEDULER_MAX_TILES, STORM_TILES = 4 };
static const uint8_t key_au[] = {0, 0, 0, 1, 0x67, 0x64, 0x28, 0xAC, 0, 0, 1, 0x68, 0xEE,
                                 0, 0, 1, 0x65, 0x88};
static const uint8_t delta_au[] = {0, 0, 0, 1, 0x41, 0x9A};

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void sleep_us(uint64_t us) {
    struct timespec ts = {(time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static FakeNdkStats fake_stats(void) {
    FakeNdkStats s;
    fake_ndk_get_stats(&s);
    return s;
}

typedef struct Source {
    LumeRtcTile* tile;
    uint32_t id;
    LumeVideoAuSinkFn sink;
    void* sink_ctx;
    LumeTileVisibility tier;
    bool fail_start;
    unsigned stops;
    uint64_t key_due; /* feedback_mu */
    uint64_t last_feedback; /* feedback_mu */
    uint64_t seq, next_frame, last_shown, shown;
    uint64_t recover_since, recovery_key;
    LumeHist ready;
} Source;

static pthread_mutex_t feedback_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t last_feedback, min_gap = UINT64_MAX, feedback_count;

static int source_start(void* ctx, LumeVideoAuSinkFn sink, void* sink_ctx) {
    Source* s = ctx;
    s->sink = sink;
    s->sink_ctx = sink_ctx;
    if (s->fail_start) {
        CHECK(sink(sink_ctx, 1, now_us(), key_au, sizeof key_au) == 0);
        return -EIO;
    }
    return 0;
}

static void source_stop(void* ctx) {
    Source* s = ctx;
    s->sink = NULL;
    s->sink_ctx = NULL;
    s->stops++;
}

static void source_visibility(void* ctx, LumeTileVisibility v) {
    Source* s = ctx;
    pthread_mutex_lock(&feedback_mu);
    s->tier = v;
    if (v == LUME_TILE_HIDDEN) {
        s->key_due = 0;
    }
    pthread_mutex_unlock(&feedback_mu);
}

static void source_idr(void* ctx, uint32_t id, uint32_t reason, uint32_t attempt) {
    Source* s = ctx;
    CHECK(id == s->id && reason >= LUME_QOS_IDR_START && reason <= LUME_QOS_IDR_DECODE_ERROR && attempt >= 1);
    pthread_mutex_lock(&feedback_mu);
    uint64_t now = now_us();
    if (s->tier != LUME_TILE_HIDDEN) {
        if (last_feedback != 0 && now - last_feedback < min_gap) {
            min_gap = now - last_feedback;
        }
        CHECK(s->last_feedback == 0 || now - s->last_feedback >= 40000u);
        last_feedback = s->last_feedback = now;
        feedback_count++;
        if (s->key_due == 0) {
            s->key_due = now + 10000u; /* simulated sender encode and network */
        }
    }
    pthread_mutex_unlock(&feedback_mu);
}

static void create_source(Source* s, uint32_t id) {
    LumeRtcTileConfig cfg = {
        .tile_id = id, .codec = LUME_CODEC_H264, .width = id == 1 ? 1920 : 1280,
        .height = id == 1 ? 1080 : 720, .initial = LUME_TILE_HIDDEN,
    };
    s->id = id;
    LumeVideoTransport video = {
        .ctx = s, .start = source_start, .set_visibility = source_visibility,
        .request_idr = source_idr, .stop = source_stop, .start_pts = NULL,
    };
    CHECK(lume_rtc_tile_create_with_transport(&cfg, &video, &s->tile) == 0);
}

static void set_tier(LumeTileScheduler* sched, Source* s, LumeTileVisibility v) {
    CHECK(lume_tile_scheduler_set_visibility(sched, s->tile, v) == 0);
    CHECK(s->tier == v);
    s->next_frame = now_us();
}

static void push(Source* s, bool key) {
    int rc = s->sink(s->sink_ctx, ++s->seq, now_us(), key ? key_au : delta_au,
                      key ? sizeof key_au : sizeof delta_au);
    CHECK(rc == 0 || (!key && rc == LUME_QOS_AU_GATED));
    if (key && s->recover_since != 0) {
        s->recovery_key = s->seq;
    }
}

static void pump(Source* s, uint64_t now, LumeHist* focus_window, LumeHist* recovery) {
    if (s->tier == LUME_TILE_HIDDEN) {
        return;
    }
    pthread_mutex_lock(&feedback_mu);
    bool key = s->key_due != 0 && s->key_due <= now;
    if (key) {
        s->key_due = 0;
    }
    pthread_mutex_unlock(&feedback_mu);
    if (key || s->next_frame <= now) {
        push(s, key);
        s->next_frame = now + (s->tier == LUME_TILE_FOCUS ? 16667u : 66667u);
    }

    LumeFrameDescriptor d;
    LumeFrameToken token;
    if (lume_rtc_tile_consume_latest_ahb(s->tile, &d, &token) == 1) {
        FakeAhbInfo info;
        CHECK(d.tile_id == s->id && d.frame_seq > s->last_shown && d.handle_kind == LUME_HANDLE_AHARDWAREBUFFER);
        CHECK(fake_ndk_ahb_info((void*)(uintptr_t)d.native_handle, &info));
        CHECK(!info.corrupt && info.refs > 0 && info.seq == d.frame_seq);
        uint64_t latency = now_us() - d.capture_ts_us;
        lume_hist_add(&s->ready, latency);
        if (s->id == 1) {
            lume_hist_add(focus_window, latency);
        }
        s->last_shown = d.frame_seq;
        s->shown++;
        if (s->recover_since != 0 && s->recovery_key != 0 && d.frame_seq >= s->recovery_key) {
            lume_hist_add(recovery, d.decode_done_ts_us - s->recover_since);
            s->recover_since = s->recovery_key = 0;
        }
        CHECK(lume_rtc_tile_release_frame(s->tile, token) == 0);
    }
    CHECK(s->recover_since == 0 || now - s->recover_since <= LUME_QOS_RESUME_BUDGET_US);
}

static void check_dormant(Source* sources) {
    FakeNdkStats before = fake_stats();
    CHECK(before.codecs_live == 0 && before.ahb_live == 0 && before.images_live == 0);
    for (unsigned i = 0; i < TILES; ++i) {
        Source* s = &sources[i];
        CHECK(s->sink(s->sink_ctx, ++s->seq, now_us(), key_au, sizeof key_au) == LUME_QOS_AU_HIDDEN);
    }
    sleep_us(25000); /* observe that a dormant output thread does no polling */
    FakeNdkStats after = fake_stats();
    CHECK(after.dequeue_output_calls == before.dequeue_output_calls);
    CHECK(after.dequeue_input_calls == before.dequeue_input_calls && after.inputs_decoded == before.inputs_decoded);
}

static void check_start_rollback(void) {
    Source s = {.fail_start = true};
    create_source(&s, 1);
    lume_rtc_tile_set_visibility(s.tile, LUME_TILE_FOCUS);
    CHECK(lume_rtc_tile_start(s.tile) == -EIO && s.sink == NULL && s.stops == 1 && s.tier == LUME_TILE_HIDDEN);
    CHECK(fake_stats().codecs_live == 0 && fake_stats().readers_live == 0);
    s.fail_start = false;
    s.last_feedback = s.key_due = 0;
    CHECK(lume_rtc_tile_start(s.tile) == 0);
    CHECK(lume_rtc_tile_destroy(s.tile) == 0 && s.stops == 2);
    fake_ndk_reset();
    last_feedback = feedback_count = 0;
    min_gap = UINT64_MAX;
}

static void check_admission(LumeTileScheduler* sched, Source* sources) {
    Source extra = {0}, duplicate = {0};
    create_source(&extra, 99);
    create_source(&duplicate, sources[0].id);
    CHECK(lume_tile_scheduler_attach(sched, extra.tile) == -ENOSPC);
    CHECK(lume_tile_scheduler_attach(sched, duplicate.tile) == -EEXIST);
    CHECK(lume_rtc_tile_destroy(duplicate.tile) == 0);
    CHECK(lume_rtc_tile_destroy(extra.tile) == 0);
    CHECK(lume_tile_scheduler_destroy(sched) == -EBUSY);
    for (unsigned i = 1; i < TILES; ++i) {
        set_tier(sched, &sources[i], LUME_TILE_PERIPHERAL);
    }
    CHECK(lume_tile_scheduler_set_visibility(sched, sources[0].tile, LUME_TILE_PERIPHERAL) == -ENOSPC);
    fake_ndk_inject(FAKE_FAULT_CONFIGURE, 1);
    CHECK(lume_tile_scheduler_set_visibility(sched, sources[0].tile, LUME_TILE_FOCUS) == -EIO);
    CHECK(sources[0].tier == LUME_TILE_HIDDEN && fake_stats().codecs_live == 5);
    set_tier(sched, &sources[0], LUME_TILE_FOCUS);
    CHECK(lume_tile_scheduler_set_visibility(sched, sources[1].tile, LUME_TILE_FOCUS) == -ENOSPC);
    CHECK(sources[1].tier == LUME_TILE_PERIPHERAL && fake_stats().codecs_live == TILES);
}

static void report(const char* name, const LumeHist* h) {
    printf("%s n=%llu p50=%llu p95=%llu p99=%llu max=%llu us\n", name,
           (unsigned long long)h->count, (unsigned long long)lume_hist_pct(h, 50),
           (unsigned long long)lume_hist_pct(h, 95), (unsigned long long)lume_hist_pct(h, 99),
           (unsigned long long)h->max_us);
}

static void soak(unsigned seconds) {
    static Source sources[TILES];
    static LumeHist focus_steady, focus_storms, recovery;
    LumeTileScheduler* sched = NULL;
    CHECK(lume_tile_scheduler_create(&sched) == 0);
    for (unsigned i = 0; i < TILES; ++i) {
        create_source(&sources[i], i + 1u);
        CHECK(lume_tile_scheduler_attach(sched, sources[i].tile) == 0);
        CHECK(lume_rtc_tile_start(sources[i].tile) == 0);
    }
    check_dormant(sources);
    fake_ndk_set_decode_us(2000);
    check_admission(sched, sources);

    uint64_t start = now_us(), cycle = start + 1000000u, end = start + seconds * 1000000ull;
    unsigned phase = 0, gaps = 0, resumes = 0;
    for (uint64_t now = now_us(); now < end; now = now_us()) {
        if (phase == 0 && now >= cycle && now + 800000u < end) {
            for (unsigned i = 0; i < STORM_TILES; ++i) {
                Source* s = &sources[i];
                s->recover_since = now;
                s->seq++; /* model loss on four active sources at once */
                push(s, false);
            }
            gaps += STORM_TILES;
            phase++;
        }
        if (phase == 1 && now >= cycle + 400000u) {
            for (unsigned i = 1; i <= STORM_TILES; ++i) {
                set_tier(sched, &sources[i], LUME_TILE_HIDDEN);
            }
            CHECK(fake_stats().codecs_live == 2);
            phase++;
        }
        if (phase == 2 && now >= cycle + 550000u) {
            for (unsigned i = 1; i <= STORM_TILES; ++i) {
                set_tier(sched, &sources[i], LUME_TILE_PERIPHERAL);
                sources[i].recover_since = now;
            }
            resumes += STORM_TILES;
            phase = 0;
            cycle += 1000000u;
        }
        for (unsigned i = 0; i < TILES; ++i) {
            pump(&sources[i], now, now < start + 1000000u ? &focus_steady : &focus_storms, &recovery);
        }
        sleep_us(500);
    }

    CHECK(recovery.count == gaps + resumes && gaps >= 4 && resumes >= 4);
    CHECK(recovery.max_us <= LUME_QOS_RESUME_BUDGET_US);
    CHECK(lume_hist_pct(&focus_storms, 99) <= 10000u);
    CHECK(lume_hist_pct(&focus_storms, 99) <= lume_hist_pct(&focus_steady, 99) + 5000u);
    report("focus steady", &focus_steady);
    report("focus with storms", &focus_storms);
    report("gap/resume recovery", &recovery);
    uint64_t shown = 0;
    for (unsigned i = 0; i < TILES; ++i) {
        CHECK(sources[i].shown > 10);
        shown += sources[i].shown;
        if (i != 0) {
            report("peripheral", &sources[i].ready);
        }
        set_tier(sched, &sources[i], LUME_TILE_HIDDEN);
    }
    check_dormant(sources);
    for (unsigned i = 0; i < TILES; ++i) {
        CHECK(lume_rtc_tile_destroy(sources[i].tile) == 0 && sources[i].stops == 1);
    }
    CHECK(lume_tile_scheduler_destroy(sched) == 0);
    CHECK(min_gap >= LUME_TILE_SCHEDULER_IDR_SPACING_US);
    FakeNdkStats f = fake_stats();
    CHECK(f.corrupt_rendered == 0 && f.bad_calls == 0 && f.ahb_live == 0 && f.images_live == 0);
    CHECK(f.codecs_live == 0 && f.readers_live == 0 && f.ahb_acquire_calls == f.ahb_release_calls);
    printf("soak %u s: %llu shown, %llu IDR requests, min spacing %llu us, zero corrupt frames and live objects\n",
           seconds, (unsigned long long)shown, (unsigned long long)feedback_count, (unsigned long long)min_gap);
}

int main(int argc, char** argv) {
    unsigned long seconds = 5;
    if (argc == 2) {
        char* end;
        seconds = strtoul(argv[1], &end, 10);
        CHECK(*end == '\0' && seconds >= 3 && seconds <= 86400);
    }
    CHECK(argc <= 2);
    check_start_rollback();
    soak((unsigned)seconds);
    fake_ndk_reset();
    return 0;
}
