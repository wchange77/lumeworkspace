/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * JNI wrapper of lume_rtc_android.h for org.lumeworkspace.rtc.LumeRtc
 * (rtc/android/java/org/lumeworkspace/rtc/LumeRtc.java). Public <jni.h> only;
 * no JNI_OnLoad, no calls back into Java, no threads attached to the VM.
 *
 * Handles: Java never holds a pointer. A handle names a slot in a small fixed
 * table plus that slot's generation, so a stale, forged or already destroyed
 * handle gets -EINVAL instead of a dangling pointer. Each call pins the tile
 * for its duration; nativeDestroy returns -EBUSY while any other call on the
 * same tile is in flight, and other calls get -EBUSY while it runs.
 *
 * Control calls (nativeStart, nativeSetVisibility, nativeStop) on one tile are
 * serialized here: a second one waits for the first. The C API wants them on
 * one control thread (lume_rtc_android.h); Java does not promise that.
 *
 * Status codes are the C API's (0 / 1 / -errno). The AHardwareBuffer* in a
 * frame record is for native code in this process (the box renderer).
 */

#include <jni.h>

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "lume_rtc_android.h"

#define LUME_JNI(name) Java_org_lumeworkspace_rtc_LumeRtc_##name

/* Must match LumeRtc.FRAME_* and LumeRtc.STAT_*. */
enum { FRAME_FIELDS = 7 };
enum { STATS_FIELDS = 25 };
enum { MAX_TILES = 16 }; /* focus + peripherals, with room to spare */

typedef struct HandleSlot {
    LumeRtcTile* tile; /* NULL: free */
    uint32_t gen;      /* changes every time the slot is freed */
    uint32_t calls;    /* JNI calls in flight on this tile */
    bool closing;      /* nativeDestroy in progress */
    bool retired;      /* exhausted the generation space */
    bool ctl_busy;     /* a control call is running on this tile */
} HandleSlot;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ctl_cv = PTHREAD_COND_INITIALIZER; /* a ctl_busy cleared */
static HandleSlot g_slots[MAX_TILES];

/* handle = generation << 32 | (slot + 1); never 0. */
static bool decode_handle(jlong h, uint32_t* idx, uint32_t* gen) {
    uint64_t v = (uint64_t)h;
    uint32_t low = (uint32_t)v;
    *gen = (uint32_t)(v >> 32);
    *idx = low - 1u;
    return low != 0 && low <= MAX_TILES && *gen != 0;
}

/* Pins the tile for one call: 0, -EINVAL (unknown, stale or destroyed handle)
 * or -EBUSY (being destroyed). Pair with unpin(). */
static int pin(jlong h, uint32_t* idx, LumeRtcTile** out) {
    uint32_t gen;
    if (!decode_handle(h, idx, &gen)) {
        return -EINVAL;
    }
    int rc = -EINVAL;
    pthread_mutex_lock(&g_mu);
    HandleSlot* s = &g_slots[*idx];
    if (s->tile != NULL && s->gen == gen) {
        if (s->closing) {
            rc = -EBUSY;
        } else {
            s->calls++;
            *out = s->tile;
            rc = 0;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return rc;
}

static void unpin(uint32_t idx) {
    pthread_mutex_lock(&g_mu);
    g_slots[idx].calls--;
    pthread_mutex_unlock(&g_mu);
}

/* pin() for a control call, which then waits its turn behind any other
 * control call on the tile. The pin keeps nativeDestroy out meanwhile.
 * Pair with unpin_control(). */
static int pin_control(jlong h, uint32_t* idx, LumeRtcTile** out) {
    int rc = pin(h, idx, out);
    if (rc != 0) {
        return rc;
    }
    pthread_mutex_lock(&g_mu);
    while (g_slots[*idx].ctl_busy) {
        pthread_cond_wait(&g_ctl_cv, &g_mu);
    }
    g_slots[*idx].ctl_busy = true;
    pthread_mutex_unlock(&g_mu);
    return 0;
}

static void unpin_control(uint32_t idx) {
    pthread_mutex_lock(&g_mu);
    g_slots[idx].ctl_busy = false;
    g_slots[idx].calls--;
    pthread_cond_broadcast(&g_ctl_cv);
    pthread_mutex_unlock(&g_mu);
}

static void throw_new(JNIEnv* env, const char* cls, const char* msg) {
    jclass c = (*env)->FindClass(env, cls);
    if (c != NULL) {
        (*env)->ThrowNew(env, c, msg);
        (*env)->DeleteLocalRef(env, c);
    }
}

JNIEXPORT jlong JNICALL LUME_JNI(nativeCreate)(JNIEnv* env, jclass cls, jint tileId, jint codec, jint width,
                                               jint height, jint maxWidth, jint maxHeight, jint visibility,
                                               jint rxTransport, jstring rxBindAddr, jint rxPort) {
    (void)cls;
    if (tileId < 0 || width <= 0 || height <= 0 || maxWidth < 0 || maxHeight < 0 || rxPort < 0 || rxPort > 65535) {
        throw_new(env, "java/lang/IllegalArgumentException", "lume_rtc: bad tile configuration");
        return 0;
    }
    const char* bind = NULL;
    if (rxBindAddr != NULL && (bind = (*env)->GetStringUTFChars(env, rxBindAddr, NULL)) == NULL) {
        return 0; /* OutOfMemoryError pending */
    }
    LumeRtcTileConfig cfg = {
        .tile_id = (uint32_t)tileId,
        .codec = (uint32_t)codec,
        .width = (uint32_t)width,
        .height = (uint32_t)height,
        .max_width = (uint32_t)maxWidth,
        .max_height = (uint32_t)maxHeight,
        .initial = (LumeTileVisibility)visibility,
        .rx_transport = (LumeAuTransport)rxTransport,
        .rx_bind_addr = bind,
        .rx_port = (uint16_t)rxPort,
    };
    LumeRtcTile* t = NULL;
    int rc = lume_rtc_tile_create(&cfg, &t);
    if (bind != NULL) {
        (*env)->ReleaseStringUTFChars(env, rxBindAddr, bind);
    }
    if (rc != 0) {
        char msg[64];
        snprintf(msg, sizeof msg, "lume_rtc: create failed (%d)", rc);
        throw_new(env, "java/lang/IllegalStateException", msg);
        return 0;
    }
    jlong h = 0;
    pthread_mutex_lock(&g_mu);
    for (uint32_t i = 0; i < MAX_TILES && h == 0; ++i) {
        HandleSlot* s = &g_slots[i];
        if (s->tile == NULL && !s->closing && !s->retired) {
            s->gen = s->gen != 0 ? s->gen : 1u;
            s->tile = t;
            s->calls = 0;
            s->ctl_busy = false;
            h = (jlong)(((uint64_t)s->gen << 32) | (i + 1u));
        }
    }
    pthread_mutex_unlock(&g_mu);
    if (h == 0) {
        lume_rtc_tile_destroy(t); /* never started: nothing held */
        throw_new(env, "java/lang/IllegalStateException", "lume_rtc: too many tiles");
    }
    return h;
}

JNIEXPORT jint JNICALL LUME_JNI(nativeStart)(JNIEnv* env, jclass cls, jlong tile) {
    (void)env;
    (void)cls;
    uint32_t idx;
    LumeRtcTile* t;
    int rc = pin_control(tile, &idx, &t);
    if (rc != 0) {
        return rc;
    }
    rc = lume_rtc_tile_start(t);
    unpin_control(idx);
    return rc;
}

/* au must be a direct ByteBuffer (ByteBuffer.allocateDirect): no copy, and
 * no JNI critical section around a call that can wait for the decoder. */
JNIEXPORT jint JNICALL LUME_JNI(nativePushAu)(JNIEnv* env, jclass cls, jlong tile, jlong seq, jlong captureTsUs,
                                              jobject au, jint offset, jint length) {
    (void)cls;
    if (seq < 0 || captureTsUs < 0 || au == NULL || offset < 0 || length <= 0) {
        return -EINVAL;
    }
    uint8_t* p = (*env)->GetDirectBufferAddress(env, au);
    jlong cap = (*env)->GetDirectBufferCapacity(env, au);
    if (p == NULL || cap < 0 || (jlong)offset + length > cap) {
        return -EINVAL;
    }
    uint32_t idx;
    LumeRtcTile* t;
    int rc = pin(tile, &idx, &t);
    if (rc != 0) {
        return rc;
    }
    rc = lume_rtc_tile_push_au(t, (uint64_t)seq, (uint64_t)captureTsUs, p + offset, (size_t)length);
    unpin(idx);
    return rc;
}

JNIEXPORT void JNICALL LUME_JNI(nativeSetVisibility)(JNIEnv* env, jclass cls, jlong tile, jint visibility) {
    (void)env;
    (void)cls;
    uint32_t idx;
    LumeRtcTile* t;
    if (pin_control(tile, &idx, &t) == 0) {
        lume_rtc_tile_set_visibility(t, (LumeTileVisibility)visibility);
        unpin_control(idx);
    }
}

JNIEXPORT jint JNICALL LUME_JNI(nativeConsumeLatest)(JNIEnv* env, jclass cls, jlong tile, jlongArray out) {
    (void)cls;
    if (out == NULL || (*env)->GetArrayLength(env, out) < FRAME_FIELDS) {
        return -EINVAL; /* checked before taking a frame, so none is lost */
    }
    uint32_t idx;
    LumeRtcTile* t;
    int r = pin(tile, &idx, &t);
    if (r != 0) {
        return r;
    }
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    r = lume_rtc_tile_consume_latest_ahb(t, &d, &tok);
    unpin(idx);
    if (r != 1) {
        return r;
    }
    jlong v[FRAME_FIELDS] = {
        (jlong)tok, d.native_handle, (jlong)d.frame_seq, d.width, d.height, (jlong)d.capture_ts_us,
        (jlong)d.decode_done_ts_us,
    };
    (*env)->SetLongArrayRegion(env, out, 0, FRAME_FIELDS, v);
    return 1;
}

JNIEXPORT jint JNICALL LUME_JNI(nativeReleaseFrame)(JNIEnv* env, jclass cls, jlong tile, jlong token) {
    (void)env;
    (void)cls;
    uint32_t idx;
    LumeRtcTile* t;
    int rc = pin(tile, &idx, &t);
    if (rc != 0) {
        return rc;
    }
    rc = lume_rtc_tile_release_frame(t, (LumeFrameToken)token);
    unpin(idx);
    return rc;
}

JNIEXPORT jint JNICALL LUME_JNI(nativeGetStats)(JNIEnv* env, jclass cls, jlong tile, jlongArray out) {
    (void)cls;
    if (out == NULL) {
        return -EINVAL;
    }
    uint32_t idx;
    LumeRtcTile* t;
    int rc = pin(tile, &idx, &t);
    if (rc != 0) {
        return rc;
    }
    LumeRtcTileStats s;
    lume_rtc_tile_get_stats(t, &s);
    unpin(idx);
    const LumeTileQosStats* q = &s.ingress.qos;
    jlong v[STATS_FIELDS] = {
        s.started,
        (jlong)s.ingress.frames_submitted,
        (jlong)s.ingress.dropped_full,
        (jlong)s.ingress.dropped_paused,
        s.ingress.outstanding,
        (jlong)s.ingress.ready_p50_us,
        (jlong)s.ingress.ready_p99_us,
        (jlong)s.ingress.ready_max_us,
        (jlong)q->idr_requests,
        (jlong)q->decode_errors,
        q->resumes,
        (jlong)q->resume_max_us,
        q->resumes_over_budget,
        (jlong)q->aus_decoded,
        (jlong)q->aus_hidden,
        (jlong)q->aus_gated,
        s.pool.in_flight,
        s.pool.consumed,
        s.rx_port,
        (jlong)s.rx.packets,
        (jlong)s.rx.aus_delivered,
        (jlong)s.rx.aus_incomplete,
        (jlong)s.rx.late_packets,
        (jlong)(s.rx.rejected_malformed + s.rx.rejected_oversize + s.rx.rejected_mismatch),
        (jlong)s.rx.key_requests_sent,
    };
    jsize n = (*env)->GetArrayLength(env, out);
    n = n < STATS_FIELDS ? n : STATS_FIELDS;
    (*env)->SetLongArrayRegion(env, out, 0, n, v);
    return n;
}

JNIEXPORT void JNICALL LUME_JNI(nativeStop)(JNIEnv* env, jclass cls, jlong tile) {
    (void)env;
    (void)cls;
    uint32_t idx;
    LumeRtcTile* t;
    if (pin_control(tile, &idx, &t) == 0) {
        lume_rtc_tile_stop(t);
        unpin_control(idx);
    }
}

JNIEXPORT jint JNICALL LUME_JNI(nativeDestroy)(JNIEnv* env, jclass cls, jlong tile) {
    (void)env;
    (void)cls;
    uint32_t idx, gen;
    if (!decode_handle(tile, &idx, &gen)) {
        return -EINVAL;
    }
    pthread_mutex_lock(&g_mu);
    HandleSlot* s = &g_slots[idx];
    if (s->tile == NULL || s->gen != gen) {
        pthread_mutex_unlock(&g_mu);
        return -EINVAL; /* stale or already destroyed */
    }
    if (s->closing || s->calls != 0) {
        pthread_mutex_unlock(&g_mu);
        return -EBUSY; /* another call on this tile is in flight */
    }
    s->closing = true;
    LumeRtcTile* t = s->tile;
    pthread_mutex_unlock(&g_mu);

    int rc = lume_rtc_tile_destroy(t); /* -EBUSY: frames still held; the handle stays valid */

    pthread_mutex_lock(&g_mu);
    s->closing = false;
    if (rc == 0) {
        s->tile = NULL;
        if (s->gen == UINT32_MAX) {
            s->retired = true;
        } else {
            s->gen++;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return rc;
}
