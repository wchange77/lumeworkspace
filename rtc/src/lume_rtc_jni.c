/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * JNI wrapper of lume_rtc_android.h for org.lumeworkspace.rtc.LumeRtc
 * (rtc/android/java/org/lumeworkspace/rtc/LumeRtc.java). Public <jni.h> only;
 * no JNI_OnLoad, no calls back into Java, no threads attached to the VM.
 *
 * A tile handle is the LumeRtcTile* as a jlong (0 = none). Status codes are
 * the C API's (0 / 1 / -errno). The AHardwareBuffer* in a frame record is for
 * native code in this process (the box renderer); Java only passes it on.
 */

#include <jni.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>

#include "lume_rtc_android.h"

#define LUME_JNI(name) Java_org_lumeworkspace_rtc_LumeRtc_##name

/* Must match LumeRtc.FRAME_* and LumeRtc.STAT_*. */
enum { FRAME_FIELDS = 7 };
enum { STATS_FIELDS = 25 };

static LumeRtcTile* tile_of(jlong h) {
    return (LumeRtcTile*)(intptr_t)h;
}

static void throw_new(JNIEnv* env, const char* cls, const char* msg) {
    jclass c = (*env)->FindClass(env, cls);
    if (c != NULL) {
        (*env)->ThrowNew(env, c, msg);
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
    return (jlong)(intptr_t)t;
}

JNIEXPORT jint JNICALL LUME_JNI(nativeStart)(JNIEnv* env, jclass cls, jlong tile) {
    (void)env;
    (void)cls;
    return lume_rtc_tile_start(tile_of(tile));
}

/* au must be a direct ByteBuffer (ByteBuffer.allocateDirect): no copy, and
 * no JNI critical section around a call that can wait for the decoder. */
JNIEXPORT jint JNICALL LUME_JNI(nativePushAu)(JNIEnv* env, jclass cls, jlong tile, jlong seq, jlong captureTsUs,
                                              jobject au, jint offset, jint length) {
    (void)cls;
    if (au == NULL || offset < 0 || length <= 0) {
        return -EINVAL;
    }
    uint8_t* p = (*env)->GetDirectBufferAddress(env, au);
    jlong cap = (*env)->GetDirectBufferCapacity(env, au);
    if (p == NULL || cap < 0 || (jlong)offset + length > cap) {
        return -EINVAL;
    }
    return lume_rtc_tile_push_au(tile_of(tile), (uint64_t)seq, (uint64_t)captureTsUs, p + offset, (size_t)length);
}

JNIEXPORT void JNICALL LUME_JNI(nativeSetVisibility)(JNIEnv* env, jclass cls, jlong tile, jint visibility) {
    (void)env;
    (void)cls;
    lume_rtc_tile_set_visibility(tile_of(tile), (LumeTileVisibility)visibility);
}

JNIEXPORT jint JNICALL LUME_JNI(nativeConsumeLatest)(JNIEnv* env, jclass cls, jlong tile, jlongArray out) {
    (void)cls;
    if (out == NULL || (*env)->GetArrayLength(env, out) < FRAME_FIELDS) {
        return -EINVAL; /* checked before taking a frame, so none is lost */
    }
    LumeFrameDescriptor d;
    LumeFrameToken tok;
    int r = lume_rtc_tile_consume_latest_ahb(tile_of(tile), &d, &tok);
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
    return lume_rtc_tile_release_frame(tile_of(tile), (LumeFrameToken)token);
}

JNIEXPORT jint JNICALL LUME_JNI(nativeGetStats)(JNIEnv* env, jclass cls, jlong tile, jlongArray out) {
    (void)cls;
    if (tile == 0 || out == NULL) {
        return -EINVAL;
    }
    LumeRtcTileStats s;
    lume_rtc_tile_get_stats(tile_of(tile), &s);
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
    lume_rtc_tile_stop(tile_of(tile));
}

JNIEXPORT jint JNICALL LUME_JNI(nativeDestroy)(JNIEnv* env, jclass cls, jlong tile) {
    (void)env;
    (void)cls;
    return lume_rtc_tile_destroy(tile_of(tile));
}
