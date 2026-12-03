/* SPDX-License-Identifier: GPL-3.0-only */
/* Unit tests for the per-tile QoS controller (virtual clock, portable). */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "lume_tile_qos.h"

static int g_failures;

#define CHECK(expr)                                                                \
    do {                                                                           \
        if (!(expr)) {                                                             \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

#define MS 1000u

static LumeQosAuVerdict au(LumeTileQos* q, uint64_t seq, int irap, uint64_t now, LumeQosActions* act) {
    return lume_tile_qos_on_au(q, seq, irap != 0, now, act);
}

/* A decoded frame that is shown whenever the controller wants it. */
static bool frame(LumeTileQos* q, uint64_t seq, uint64_t now) {
    bool want = lume_tile_qos_frame_wanted(q, seq);
    lume_tile_qos_frame_done(q, want, now);
    return want;
}

static void test_start_gate_and_retries(void) {
    LumeTileQos q;
    LumeQosActions a = lume_tile_qos_init(&q, LUME_TILE_FOCUS, 0);
    CHECK(a.idr_reason == LUME_QOS_IDR_START && a.idr_attempt == 1);
    CHECK(!a.pause_pool && !a.resume_pool);

    /* Retries: +60 ms, +120 ms, then every 1 s. */
    CHECK(lume_tile_qos_deadline_us(&q) == 60 * MS);
    CHECK(lume_tile_qos_poll(&q, 59 * MS).idr_reason == 0);
    a = lume_tile_qos_poll(&q, 60 * MS);
    CHECK(a.idr_reason == LUME_QOS_IDR_START && a.idr_attempt == 2);
    a = lume_tile_qos_poll(&q, 120 * MS);
    CHECK(a.idr_attempt == 3);
    CHECK(lume_tile_qos_deadline_us(&q) == 1120 * MS);
    a = lume_tile_qos_poll(&q, 1120 * MS);
    CHECK(a.idr_attempt == 4);

    LumeQosActions act;
    CHECK(au(&q, 1, 0, 1200 * MS, &act) == LUME_QOS_AU_GATED); /* not an IRAP */
    CHECK(act.idr_reason == 0);                                 /* outage already being retried */
    CHECK(au(&q, 2, 1, 1210 * MS, &act) == LUME_QOS_AU_DECODE);
    CHECK(lume_tile_qos_deadline_us(&q) == UINT64_MAX); /* gate open: no more retries */
    CHECK(au(&q, 3, 0, 1220 * MS, &act) == LUME_QOS_AU_DECODE);
    CHECK(!frame(&q, 1, 1230 * MS)); /* from before the gate opened */
    CHECK(frame(&q, 2, 1230 * MS));
    CHECK(frame(&q, 3, 1240 * MS));
    CHECK(q.st.idr_requests == 4 && q.st.aus_gated == 1 && q.st.aus_decoded == 2);
    CHECK(q.st.resumes == 0); /* startup is not a resume */
}

static void test_gap_and_stale(void) {
    LumeTileQos q;
    LumeQosActions act;
    lume_tile_qos_init(&q, LUME_TILE_PERIPHERAL, 0);
    CHECK(au(&q, 10, 1, 1 * MS, &act) == LUME_QOS_AU_DECODE);
    CHECK(au(&q, 11, 0, 2 * MS, &act) == LUME_QOS_AU_DECODE);
    CHECK(au(&q, 11, 0, 3 * MS, &act) == LUME_QOS_AU_STALE); /* repeat */
    CHECK(au(&q, 5, 1, 3 * MS, &act) == LUME_QOS_AU_STALE);  /* step back, even an IRAP */
    CHECK(act.idr_reason == 0);

    CHECK(au(&q, 13, 0, 4 * MS, &act) == LUME_QOS_AU_GATED); /* 12 lost */
    CHECK(act.idr_reason == LUME_QOS_IDR_GAP && act.idr_attempt == 1);
    CHECK(au(&q, 14, 0, 5 * MS, &act) == LUME_QOS_AU_GATED);
    CHECK(act.idr_reason == 0);
    CHECK(frame(&q, 11, 6 * MS)); /* decoded before the loss: still fine */
    CHECK(au(&q, 15, 1, 7 * MS, &act) == LUME_QOS_AU_DECODE);
    CHECK(!frame(&q, 14, 8 * MS));
    CHECK(frame(&q, 15, 8 * MS));
    CHECK(q.st.aus_stale == 2 && q.st.aus_gated == 2);
}

static void test_hidden_and_resume(void) {
    LumeTileQos q;
    LumeQosActions act;
    lume_tile_qos_init(&q, LUME_TILE_FOCUS, 0);
    au(&q, 1, 1, 1 * MS, &act);
    au(&q, 2, 0, 2 * MS, &act);

    LumeQosActions a = lume_tile_qos_set_visibility(&q, LUME_TILE_HIDDEN, 10 * MS);
    CHECK(a.pause_pool && !a.resume_pool && a.idr_reason == 0);
    CHECK(!frame(&q, 2, 11 * MS)); /* decoded before the pause */
    /* 0 decode work while hidden, and no key-frame requests, even on loss or errors. */
    CHECK(au(&q, 3, 1, 12 * MS, &act) == LUME_QOS_AU_HIDDEN && act.idr_reason == 0);
    CHECK(au(&q, 9, 0, 13 * MS, &act) == LUME_QOS_AU_HIDDEN && act.idr_reason == 0);
    CHECK(lume_tile_qos_on_decode_error(&q, 14 * MS).idr_reason == 0);
    CHECK(lume_tile_qos_deadline_us(&q) == UINT64_MAX);
    CHECK(lume_tile_qos_set_visibility(&q, LUME_TILE_HIDDEN, 15 * MS).pause_pool == false); /* idempotent */

    /* hidden -> focus: resume the pool and ask for an IDR at once. */
    a = lume_tile_qos_set_visibility(&q, LUME_TILE_FOCUS, 100 * MS);
    CHECK(a.resume_pool && a.idr_reason == LUME_QOS_IDR_RESUME && a.idr_attempt == 1);
    CHECK(au(&q, 10, 0, 110 * MS, &act) == LUME_QOS_AU_GATED); /* encoder still sending P frames */
    CHECK(au(&q, 11, 1, 140 * MS, &act) == LUME_QOS_AU_DECODE);
    CHECK(!frame(&q, 10, 150 * MS));
    CHECK(frame(&q, 11, 152 * MS));
    CHECK(q.st.resumes == 1 && q.st.resume_last_us == 52 * MS && q.st.resumes_over_budget == 0);

    /* A resume whose first frame comes too late is counted against the budget. */
    lume_tile_qos_set_visibility(&q, LUME_TILE_HIDDEN, 200 * MS);
    lume_tile_qos_set_visibility(&q, LUME_TILE_PERIPHERAL, 300 * MS);
    au(&q, 12, 1, 400 * MS, &act);
    CHECK(frame(&q, 12, 500 * MS));
    CHECK(q.st.resumes == 2 && q.st.resume_max_us == 200 * MS && q.st.resumes_over_budget == 1);

    /* Hidden again before any frame: abandoned, not a success. */
    lume_tile_qos_set_visibility(&q, LUME_TILE_HIDDEN, 600 * MS);
    lume_tile_qos_set_visibility(&q, LUME_TILE_FOCUS, 700 * MS);
    lume_tile_qos_set_visibility(&q, LUME_TILE_HIDDEN, 720 * MS);
    CHECK(q.st.resumes == 2 && q.st.resumes_abandoned == 1);
}

static void test_tier_change_and_errors(void) {
    LumeTileQos q;
    LumeQosActions act;
    lume_tile_qos_init(&q, LUME_TILE_PERIPHERAL, 0);
    au(&q, 1, 1, 1 * MS, &act);
    LumeQosActions a = lume_tile_qos_set_visibility(&q, LUME_TILE_FOCUS, 2 * MS);
    CHECK(a.idr_reason == 0 && !a.pause_pool && !a.resume_pool); /* no gate on promotion */
    CHECK(au(&q, 2, 0, 3 * MS, &act) == LUME_QOS_AU_DECODE);

    /* Decoder error: gate, IDR, and frames still in the pipeline are dropped. */
    au(&q, 3, 0, 4 * MS, &act);
    a = lume_tile_qos_on_decode_error(&q, 5 * MS);
    CHECK(a.idr_reason == LUME_QOS_IDR_DECODE_ERROR && a.idr_attempt == 1);
    CHECK(!frame(&q, 3, 6 * MS));
    CHECK(lume_tile_qos_on_decode_error(&q, 7 * MS).idr_reason == 0); /* same outage */
    CHECK(au(&q, 4, 1, 8 * MS, &act) == LUME_QOS_AU_DECODE);
    CHECK(frame(&q, 4, 9 * MS));
    CHECK(q.st.decode_errors == 2 && q.st.idr_requests == 2); /* START + DECODE_ERROR */

    CHECK(lume_tile_qos_set_visibility(&q, (LumeTileVisibility)7, 10 * MS).idr_reason == 0);
    CHECK(q.vis == LUME_TILE_FOCUS);
}

static void test_gap_on_irap(void) {
    LumeTileQos q;
    LumeQosActions act;
    lume_tile_qos_init(&q, LUME_TILE_FOCUS, 0);
    au(&q, 1, 1, 1 * MS, &act);
    au(&q, 2, 0, 2 * MS, &act);
    /* 3 lost, but 4 is an IRAP: it repairs the stream, so no key-frame request. */
    CHECK(au(&q, 4, 1, 3 * MS, &act) == LUME_QOS_AU_DECODE);
    CHECK(act.idr_reason == 0);
    CHECK(lume_tile_qos_deadline_us(&q) == UINT64_MAX);
    CHECK(au(&q, 5, 0, 4 * MS, &act) == LUME_QOS_AU_DECODE);
    CHECK(q.st.idr_requests == 1); /* START only */
}

static void test_resume_counts_only_shown(void) {
    LumeTileQos q;
    LumeQosActions act;
    lume_tile_qos_init(&q, LUME_TILE_FOCUS, 0);
    au(&q, 1, 1, 1 * MS, &act);
    lume_tile_qos_set_visibility(&q, LUME_TILE_HIDDEN, 10 * MS);
    lume_tile_qos_set_visibility(&q, LUME_TILE_FOCUS, 20 * MS);
    au(&q, 2, 1, 40 * MS, &act);
    CHECK(lume_tile_qos_frame_wanted(&q, 2));
    lume_tile_qos_frame_done(&q, false, 45 * MS); /* e.g. the pool was full: nothing reached the screen */
    CHECK(q.st.resumes == 0 && q.st.frames_dropped == 1);
    au(&q, 3, 0, 50 * MS, &act);
    CHECK(frame(&q, 3, 55 * MS));
    CHECK(q.st.resumes == 1 && q.st.resume_last_us == 35 * MS);
}

static void test_start_hidden_and_parse(void) {
    LumeTileQos q;
    LumeQosActions act;
    LumeQosActions a = lume_tile_qos_init(&q, LUME_TILE_HIDDEN, 0);
    CHECK(a.pause_pool && a.idr_reason == 0);
    CHECK(au(&q, 1, 1, 1 * MS, &act) == LUME_QOS_AU_HIDDEN);

    LumeTileVisibility v = LUME_TILE_HIDDEN;
    CHECK(lume_tile_visibility_parse("focus", &v) && v == LUME_TILE_FOCUS);
    CHECK(lume_tile_visibility_parse("peripheral", &v) && v == LUME_TILE_PERIPHERAL);
    CHECK(lume_tile_visibility_parse("hidden", &v) && v == LUME_TILE_HIDDEN);
    CHECK(!lume_tile_visibility_parse("Focus", &v));
    CHECK(!lume_tile_visibility_parse(NULL, &v));
}

static void test_paced_feedback(void) {
    LumeTileQos q;
    LumeQosActions a = lume_tile_qos_init_paced(&q, LUME_TILE_FOCUS, 0, 40 * MS);
    CHECK(a.idr_reason == 0);
    a = lume_tile_qos_poll(&q, 0);
    CHECK(a.idr_reason == LUME_QOS_IDR_START && a.idr_attempt == 1);
    CHECK(lume_tile_qos_poll(&q, 44 * MS).idr_reason == 0);
    CHECK(lume_tile_qos_poll(&q, 45 * MS).idr_attempt == 2);
    CHECK(au(&q, 1, 1, 46 * MS, &a) == LUME_QOS_AU_DECODE);
    CHECK(au(&q, 3, 0, 47 * MS, &a) == LUME_QOS_AU_GATED && a.idr_reason == 0);
    CHECK(lume_tile_qos_poll(&q, 84 * MS).idr_reason == 0);
    a = lume_tile_qos_poll(&q, 85 * MS);
    CHECK(a.idr_reason == LUME_QOS_IDR_GAP && a.idr_attempt == 1);
    lume_tile_qos_set_visibility(&q, LUME_TILE_HIDDEN, 86 * MS);
    CHECK(lume_tile_qos_poll(&q, 150 * MS).idr_reason == 0);
    a = lume_tile_qos_set_visibility(&q, LUME_TILE_PERIPHERAL, 151 * MS);
    CHECK(a.resume_pool && a.idr_reason == 0);
    CHECK(au(&q, 4, 1, 152 * MS, &a) == LUME_QOS_AU_DECODE);
    CHECK(lume_tile_qos_poll(&q, 153 * MS).idr_reason == 0); /* IRAP cancels unsent feedback */
}

int main(void) {
    test_start_gate_and_retries();
    test_gap_and_stale();
    test_hidden_and_resume();
    test_tier_change_and_errors();
    test_gap_on_irap();
    test_resume_counts_only_shown();
    test_start_hidden_and_parse();
    test_paced_feedback();
    if (g_failures != 0) {
        fprintf(stderr, "test_tile_qos: %d check(s) failed\n", g_failures);
        return 1;
    }
    printf("test_tile_qos: all checks passed\n");
    return 0;
}
