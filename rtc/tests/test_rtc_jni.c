/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The JNI layer (src/lume_rtc_jni.c) on the host: a minimal fake JNIEnv over
 * a JDK's <jni.h>, and the real tile, ingress and backend on the fake NDK.
 * Covers the handle table (forged, stale and destroyed handles; destroy while
 * another call is in flight; a call racing destroy; a full table), argument
 * checks, local-reference hygiene and the frame and stats records.
 */

#define _POSIX_C_SOURCE 200809L
#include "lume_rtc_jni.c" /* the unit under test, statics included */

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fake_ndk.h"
#include "lume_rtc_wire.h" /* LUME_CODEC_* */
#include "wait_for.h"

static int g_failures;

#define CHECK(expr)                                                                \
    do {                                                                           \
        if (!(expr)) {                                                             \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void sleep_us(uint64_t us) {
    struct timespec ts = {(time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L};
    nanosleep(&ts, NULL);
}

/* ---- fake JNIEnv ------------------------------------------------------------------ */

typedef struct FakeBuf {
    uint8_t* p; /* NULL: not a direct buffer */
    jlong cap;
} FakeBuf;

typedef struct FakeLongs {
    jlong* v;
    jsize n;
} FakeLongs;

static int g_throws, g_local_refs, g_bad_region;
static char g_thrown[96];

static jclass JNICALL f_FindClass(JNIEnv* e, const char* name) {
    (void)e;
    g_local_refs++;
    snprintf(g_thrown, sizeof g_thrown, "%s", name);
    return (jclass)(void*)&g_thrown; /* any non-NULL reference */
}

static jint JNICALL f_ThrowNew(JNIEnv* e, jclass c, const char* msg) {
    (void)e;
    (void)c;
    (void)msg;
    g_throws++;
    return 0;
}

static void JNICALL f_DeleteLocalRef(JNIEnv* e, jobject o) {
    (void)e;
    (void)o;
    g_local_refs--;
}

static const char* JNICALL f_GetStringUTFChars(JNIEnv* e, jstring s, jboolean* copy) {
    (void)e;
    (void)copy;
    return (const char*)(void*)s;
}

static void JNICALL f_ReleaseStringUTFChars(JNIEnv* e, jstring s, const char* chars) {
    (void)e;
    (void)s;
    (void)chars;
}

static void* JNICALL f_GetDirectBufferAddress(JNIEnv* e, jobject b) {
    (void)e;
    return ((FakeBuf*)(void*)b)->p;
}

static jlong JNICALL f_GetDirectBufferCapacity(JNIEnv* e, jobject b) {
    (void)e;
    return ((FakeBuf*)(void*)b)->p != NULL ? ((FakeBuf*)(void*)b)->cap : -1;
}

static jsize JNICALL f_GetArrayLength(JNIEnv* e, jarray a) {
    (void)e;
    return ((FakeLongs*)(void*)a)->n;
}

static void JNICALL f_SetLongArrayRegion(JNIEnv* e, jlongArray a, jsize start, jsize len, const jlong* buf) {
    (void)e;
    FakeLongs* l = (FakeLongs*)(void*)a;
    if (start < 0 || len < 0 || start + len > l->n) {
        g_bad_region++;
        return;
    }
    memcpy(l->v + start, buf, (size_t)len * sizeof *buf);
}

static struct JNINativeInterface_ g_fns;
static JNIEnv g_envp;
static JNIEnv* g_env;

static void init_env(void) {
    memset(&g_fns, 0, sizeof g_fns);
    g_fns.FindClass = f_FindClass;
    g_fns.ThrowNew = f_ThrowNew;
    g_fns.DeleteLocalRef = f_DeleteLocalRef;
    g_fns.GetStringUTFChars = f_GetStringUTFChars;
    g_fns.ReleaseStringUTFChars = f_ReleaseStringUTFChars;
    g_fns.GetDirectBufferAddress = f_GetDirectBufferAddress;
    g_fns.GetDirectBufferCapacity = f_GetDirectBufferCapacity;
    g_fns.GetArrayLength = f_GetArrayLength;
    g_fns.SetLongArrayRegion = f_SetLongArrayRegion;
    g_envp = &g_fns;
    g_env = &g_envp;
}

#define JLONGS(arr) ((jlongArray)(void*)&(arr))
#define JBUF(b) ((jobject)(void*)&(b))

/* ---- helpers ----------------------------------------------------------------------- */

static jlong create_tile(void) {
    return LUME_JNI(nativeCreate)(g_env, NULL, 3, LUME_CODEC_H264, 1920, 1080, 0, 0, LUME_TILE_FOCUS,
                                  LUME_AU_TRANSPORT_NONE, NULL, 0);
}

static uint8_t g_key[1200];

static void build_key(void) {
    static const uint8_t ps[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0xAC, 0, 0, 0, 1, 0x68, 0xEE, 0x3C,
                                 0x80, 0, 0, 0, 1, 0x65, 0x88};
    memcpy(g_key, ps, sizeof ps);
    memset(g_key + sizeof ps, 0x5A, sizeof g_key - sizeof ps);
}

static void check_no_leaks(const char* when) {
    FakeNdkStats f;
    fake_ndk_get_stats(&f);
    if (f.ahb_live != 0 || f.images_live != 0 || f.codecs_live != 0 || f.readers_live != 0 || f.bad_calls != 0 ||
        f.ahb_acquire_calls != f.ahb_release_calls) {
        fprintf(stderr, "%s: ahb_live=%lld images_live=%lld codecs=%lld readers=%lld bad=%llu\n", when,
                (long long)f.ahb_live, (long long)f.images_live, (long long)f.codecs_live, (long long)f.readers_live,
                (unsigned long long)f.bad_calls);
        g_failures++;
    }
}

typedef struct Call {
    jlong h;
    jlong token;
    jint rc;
} Call;

static void* push_main(void* arg) {
    Call* c = arg;
    FakeBuf direct = {g_key, (jlong)sizeof g_key};
    c->rc = LUME_JNI(nativePushAu)(g_env, NULL, c->h, c->token, (jlong)now_us(), JBUF(direct), 0, (jint)sizeof g_key);
    return NULL;
}

static void* release_main(void* arg) {
    Call* c = arg;
    c->rc = LUME_JNI(nativeReleaseFrame)(g_env, NULL, c->h, c->token);
    return NULL;
}

typedef struct Hammer {
    jlong h;
    uint64_t ok, busy;
    jint last;
    atomic_bool entered;
} Hammer;

/* Calls into the tile until its handle goes stale under it. */
static void* hammer_main(void* arg) {
    Hammer* x = arg;
    jlong v[STATS_FIELDS];
    FakeLongs arr = {v, STATS_FIELDS};
    uint64_t end = now_us() + 5000000u;
    while (now_us() < end) {
        jint r = LUME_JNI(nativeGetStats)(g_env, NULL, x->h, JLONGS(arr));
        x->last = r;
        atomic_store(&x->entered, true);
        if (r == -EINVAL) {
            break;
        }
        x->ok += r == STATS_FIELDS;
        x->busy += r == -EBUSY;
        sleep_us(100);
    }
    return NULL;
}

/* ---- tests ------------------------------------------------------------------------- */

static void test_create_errors(void) {
    g_throws = g_local_refs = 0;
    CHECK(LUME_JNI(nativeCreate)(g_env, NULL, -1, 1, 1920, 1080, 0, 0, 2, 0, NULL, 0) == 0);
    CHECK(g_throws == 1 && strcmp(g_thrown, "java/lang/IllegalArgumentException") == 0);
    CHECK(LUME_JNI(nativeCreate)(g_env, NULL, 1, 9 /* codec */, 1920, 1080, 0, 0, 2, 0, NULL, 0) == 0);
    CHECK(g_throws == 2 && strcmp(g_thrown, "java/lang/IllegalStateException") == 0);
    char bad_addr[] = "not-an-address";
    CHECK(LUME_JNI(nativeCreate)(g_env, NULL, 1, 1, 1920, 1080, 0, 0, 2, LUME_AU_TRANSPORT_UDP,
                                 (jstring)(void*)bad_addr, 0) == 0);
    CHECK(g_throws == 3);
    CHECK(g_local_refs == 0); /* every FindClass reference was deleted */
}

static void test_handles_and_records(void) {
    fake_ndk_reset();
    jlong h = create_tile();
    CHECK(h != 0);

    /* Forged and stale handles touch nothing. */
    const jlong forged[] = {0, -1, h + 1, h ^ (1ll << 32), (jlong)(MAX_TILES + 1), (jlong)1};
    for (size_t i = 0; i < sizeof forged / sizeof forged[0]; ++i) {
        CHECK(LUME_JNI(nativeStart)(g_env, NULL, forged[i]) == -EINVAL);
        CHECK(LUME_JNI(nativeDestroy)(g_env, NULL, forged[i]) == -EINVAL);
    }
    CHECK(LUME_JNI(nativeStart)(g_env, NULL, h) == 0);
    CHECK(LUME_JNI(nativeStart)(g_env, NULL, h) == -EALREADY);

    /* Arguments. */
    FakeBuf direct = {g_key, (jlong)sizeof g_key}, heap = {NULL, 0};
    CHECK(LUME_JNI(nativePushAu)(g_env, NULL, h, -1, 0, JBUF(direct), 0, 100) == -EINVAL);
    CHECK(LUME_JNI(nativePushAu)(g_env, NULL, h, 1, -5, JBUF(direct), 0, 100) == -EINVAL);
    CHECK(LUME_JNI(nativePushAu)(g_env, NULL, h, 1, 0, JBUF(heap), 0, 100) == -EINVAL);
    CHECK(LUME_JNI(nativePushAu)(g_env, NULL, h, 1, 0, JBUF(direct), 1, (jint)sizeof g_key) == -EINVAL);
    CHECK(LUME_JNI(nativePushAu)(g_env, NULL, h, 1ll << 53, 0, JBUF(direct), 0, (jint)sizeof g_key) == -ERANGE);
    CHECK(LUME_JNI(nativePushAu)(g_env, NULL, h, 1, (jlong)now_us(), JBUF(direct), 0, (jint)sizeof g_key) == 0);

    /* The frame record. */
    jlong fr[FRAME_FIELDS], shortv[3];
    FakeLongs frame = {fr, FRAME_FIELDS}, too_short = {shortv, 3};
    CHECK(LUME_JNI(nativeConsumeLatest)(g_env, NULL, h, JLONGS(too_short)) == -EINVAL);
    jint got = 0;
    for (uint64_t end = now_us() + 2000000u; got != 1 && now_us() < end;) {
        got = LUME_JNI(nativeConsumeLatest)(g_env, NULL, h, JLONGS(frame));
        sleep_us(1000);
    }
    CHECK(got == 1);
    CHECK(fr[0] != 0 && fr[1] != 0 && fr[2] == 1 && fr[3] == 1920 && fr[4] == 1080 && fr[6] >= fr[5]);
    FakeAhbInfo info;
    CHECK(fake_ndk_ahb_info((const void*)(uintptr_t)fr[1], &info) && info.refs >= 1 && info.seq == 1);

    /* The stats record, whole and cut short. */
    jlong st[STATS_FIELDS];
    FakeLongs stats = {st, STATS_FIELDS}, three = {shortv, 3};
    CHECK(LUME_JNI(nativeGetStats)(g_env, NULL, h, JLONGS(stats)) == STATS_FIELDS);
    CHECK(st[0] == 1 && st[1] == 1 && st[17] == 1); /* started, submitted, consumed */
    CHECK(LUME_JNI(nativeGetStats)(g_env, NULL, h, JLONGS(three)) == 3);

    /* Destroy while another call on the tile is in flight: -EBUSY. */
    fake_ndk_hold(FAKE_CALL_RELEASE, true);
    Call rel = {h, fr[0], -1};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, release_main, &rel) == 0);
    WAIT_FOR(fake_ndk_held(FAKE_CALL_RELEASE));
    CHECK(LUME_JNI(nativeDestroy)(g_env, NULL, h) == -EBUSY);
    fake_ndk_hold(FAKE_CALL_RELEASE, false);
    pthread_join(th, NULL);
    CHECK(rel.rc == 0);
    CHECK(LUME_JNI(nativeReleaseFrame)(g_env, NULL, h, fr[0]) == -EINVAL); /* already released */

    /* The same with a push held inside the decoder. Here the tile itself would
     * allow destroy (no frame out), so only the handle table stands between
     * that push and a freed codec. */
    fake_ndk_hold(FAKE_CALL_QUEUE, true);
    Call push = {h, 2 /* seq */, -1};
    CHECK(pthread_create(&th, NULL, push_main, &push) == 0);
    WAIT_FOR(fake_ndk_held(FAKE_CALL_QUEUE));
    CHECK(LUME_JNI(nativeDestroy)(g_env, NULL, h) == -EBUSY);
    fake_ndk_hold(FAKE_CALL_QUEUE, false);
    pthread_join(th, NULL);
    CHECK(push.rc == 0);

    /* A thread keeps calling while the control thread destroys: every call
     * either runs on a live tile or is refused; none touches freed memory. */
    Hammer hm = {.h = h};
    CHECK(pthread_create(&th, NULL, hammer_main, &hm) == 0);
    WAIT_FOR(atomic_load(&hm.entered));
    LUME_JNI(nativeStop)(g_env, NULL, h);
    jint rc = -EBUSY;
    for (uint64_t end = now_us() + 2000000u; rc == -EBUSY && now_us() < end;) {
        rc = LUME_JNI(nativeDestroy)(g_env, NULL, h);
        sleep_us(500);
    }
    pthread_join(th, NULL);
    CHECK(rc == 0);
    CHECK(hm.ok > 0 && hm.last == -EINVAL);

    /* The handle is dead for good; the slot's next tile gets a new one. */
    CHECK(LUME_JNI(nativeDestroy)(g_env, NULL, h) == -EINVAL);
    CHECK(LUME_JNI(nativeStart)(g_env, NULL, h) == -EINVAL);
    CHECK(LUME_JNI(nativeGetStats)(g_env, NULL, h, JLONGS(stats)) == -EINVAL);
    LUME_JNI(nativeSetVisibility)(g_env, NULL, h, LUME_TILE_HIDDEN);
    LUME_JNI(nativeStop)(g_env, NULL, h);
    jlong h2 = create_tile();
    CHECK(h2 != 0 && h2 != h);
    CHECK(LUME_JNI(nativeStart)(g_env, NULL, h) == -EINVAL);
    CHECK(LUME_JNI(nativeDestroy)(g_env, NULL, h2) == 0);
    CHECK(g_bad_region == 0);
    check_no_leaks("handles");
}

/* ---- control calls from many threads (PR #24 P1-2) -------------------------------- */

typedef struct Ctl {
    jlong h;
    unsigned seed;
    atomic_bool* go;
} Ctl;

static void* flipper_main(void* arg) {
    Ctl* c = arg;
    while (!atomic_load(c->go)) {
        sleep_us(100);
    }
    for (unsigned i = 0; i < 200; ++i) {
        c->seed = c->seed * 1103515245u + 12345u;
        jint v = (jint)((c->seed >> 16) % 3u); /* hidden, peripheral, focus */
        LUME_JNI(nativeSetVisibility)(g_env, NULL, c->h, v);
        if ((c->seed >> 8) % 4u == 0) {
            sleep_us(500); /* let a hide reach its wait for the output thread */
        }
    }
    return NULL;
}

typedef struct SetVis {
    jlong h;
    jint v;
    atomic_bool done;
} SetVis;

static void* set_vis_main(void* arg) {
    SetVis* s = arg;
    LUME_JNI(nativeSetVisibility)(g_env, NULL, s->h, s->v);
    atomic_store(&s->done, true);
    return NULL;
}

static void test_concurrent_control(void) {
    fake_ndk_reset();
    jlong h = create_tile();
    CHECK(h != 0);
    CHECK(LUME_JNI(nativeStart)(g_env, NULL, h) == 0);

    /* A control call waits for the one in flight on the same tile. */
    uint32_t idx, gen;
    CHECK(decode_handle(h, &idx, &gen));
    pthread_mutex_lock(&g_mu);
    g_slots[idx].ctl_busy = true; /* stands in for a control call in progress */
    pthread_mutex_unlock(&g_mu);
    SetVis sv = {.h = h, .v = LUME_TILE_HIDDEN};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, set_vis_main, &sv) == 0);
    sleep_us(50000);
    CHECK(!atomic_load(&sv.done));
    CHECK(LUME_JNI(nativeDestroy)(g_env, NULL, h) == -EBUSY); /* the waiter holds a pin */
    pthread_mutex_lock(&g_mu);
    g_slots[idx].ctl_busy = false;
    pthread_cond_broadcast(&g_ctl_cv);
    pthread_mutex_unlock(&g_mu);
    pthread_join(th, NULL);
    CHECK(atomic_load(&sv.done));

    /* Rapid hide / wake from four threads while frames flow. */
    atomic_bool go = false;
    Ctl c[4];
    pthread_t ths[4];
    for (unsigned i = 0; i < 4; ++i) {
        c[i] = (Ctl){h, 0x9e3779b9u * (i + 1u), &go};
        CHECK(pthread_create(&ths[i], NULL, flipper_main, &c[i]) == 0);
    }
    atomic_store(&go, true);
    FakeBuf direct = {g_key, (jlong)sizeof g_key};
    jlong fr[FRAME_FIELDS];
    FakeLongs frame = {fr, FRAME_FIELDS};
    jlong seq = 1;
    for (uint64_t end = now_us() + 400000u; now_us() < end;) {
        (void)LUME_JNI(nativePushAu)(g_env, NULL, h, seq++, (jlong)now_us(), JBUF(direct), 0, (jint)sizeof g_key);
        if (LUME_JNI(nativeConsumeLatest)(g_env, NULL, h, JLONGS(frame)) == 1) {
            CHECK(LUME_JNI(nativeReleaseFrame)(g_env, NULL, h, fr[0]) == 0);
        }
        sleep_us(2000);
    }
    for (unsigned i = 0; i < 4; ++i) {
        pthread_join(ths[i], NULL);
    }

    /* Visible again, it still decodes. */
    LUME_JNI(nativeSetVisibility)(g_env, NULL, h, LUME_TILE_FOCUS);
    jint got = 0;
    for (uint64_t end = now_us() + 2000000u; got != 1 && now_us() < end;) {
        (void)LUME_JNI(nativePushAu)(g_env, NULL, h, seq++, (jlong)now_us(), JBUF(direct), 0, (jint)sizeof g_key);
        got = LUME_JNI(nativeConsumeLatest)(g_env, NULL, h, JLONGS(frame));
        sleep_us(5000);
    }
    CHECK(got == 1);
    if (got == 1) {
        CHECK(LUME_JNI(nativeReleaseFrame)(g_env, NULL, h, fr[0]) == 0);
    }
    LUME_JNI(nativeStop)(g_env, NULL, h);
    CHECK(LUME_JNI(nativeDestroy)(g_env, NULL, h) == 0);
    check_no_leaks("concurrent control");
}

static void test_table_full(void) {
    fake_ndk_reset();
    jlong h[MAX_TILES];
    for (int i = 0; i < MAX_TILES; ++i) {
        h[i] = create_tile();
        CHECK(h[i] != 0);
    }
    g_throws = g_local_refs = 0;
    CHECK(create_tile() == 0);
    CHECK(g_throws == 1 && strcmp(g_thrown, "java/lang/IllegalStateException") == 0 && g_local_refs == 0);
    for (int i = 0; i < MAX_TILES; ++i) {
        CHECK(LUME_JNI(nativeDestroy)(g_env, NULL, h[i]) == 0);
    }
    check_no_leaks("table full");
}

static void test_handle_corpus(void) {
    uint64_t state = 0x271bd15d6213d3a5ull;
    jlong stale = 0;
    jlong st[STATS_FIELDS];
    FakeLongs stats = {st, STATS_FIELDS};
    for (unsigned round = 0; round < 512; ++round) {
        jlong live = create_tile();
        CHECK(live != 0 && live != stale);
        CHECK(LUME_JNI(nativeGetStats)(g_env, NULL, live, JLONGS(stats)) == STATS_FIELDS);
        CHECK(LUME_JNI(nativeDestroy)(g_env, NULL, stale) == -EINVAL);
        for (unsigned i = 0; i < 32; ++i) {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            /* A mix of invalid slot numbers and well-formed, wrong generations. */
            uint64_t bits = i % 2 == 0 ? state : (state & 0xffffffff00000000ull) | (uint32_t)live;
            if (bits != (uint64_t)live) {
                CHECK(LUME_JNI(nativeGetStats)(g_env, NULL, (jlong)bits, JLONGS(stats)) == -EINVAL);
            }
        }
        CHECK(LUME_JNI(nativeDestroy)(g_env, NULL, live) == 0);
        stale = live;
    }

    /* Model the last generation in an exhausted slot. Ancient handles must
     * stay invalid even if all 32 generation bits have been used. */
    uint32_t idx, gen;
    CHECK(decode_handle(stale, &idx, &gen));
    pthread_mutex_lock(&g_mu);
    g_slots[idx].gen = UINT32_MAX;
    pthread_mutex_unlock(&g_mu);
    jlong ancient = (jlong)((1ull << 32) | (idx + 1u));
    jlong last = create_tile();
    CHECK((uint64_t)last >> 32 == UINT32_MAX);
    CHECK(LUME_JNI(nativeDestroy)(g_env, NULL, last) == 0);
    jlong live = create_tile();
    CHECK(live != 0 && (uint32_t)live != (uint32_t)last);
    CHECK(LUME_JNI(nativeDestroy)(g_env, NULL, ancient) == -EINVAL);
    CHECK(LUME_JNI(nativeDestroy)(g_env, NULL, live) == 0);
    check_no_leaks("handle corpus");
}

int main(void) {
    init_env();
    build_key();
    test_create_errors();
    test_handles_and_records();
    test_concurrent_control();
    test_table_full();
    test_handle_corpus();
    if (g_failures != 0) {
        fprintf(stderr, "test_rtc_jni: %d check(s) failed\n", g_failures);
        return 1;
    }
    printf("test_rtc_jni: all checks passed\n");
    return 0;
}
