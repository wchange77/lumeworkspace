/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Public-NDK JNI bridge wrapping mobile/bridge/src/lume_mobile_touch.c for
 * org.lumeworkspace.cast.MobileTouchBridge.
 *
 * Safety invariants:
 * - Public <jni.h>, POSIX pthreads, and C11 math only; zero private NDK APIs.
 * - Java never holds raw native pointers. Each handle encodes
 *   (generation << 32) | (slot + 1) in a fixed table so forged, stale, or
 *   destroyed handles fail closed with LUME_MOBILE_ERR_INVALID_ARG.
 * - Clipboard payloads are validated by length only and never logged.
 */

#include <jni.h>

#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "lume_mobile_touch.h"

#define LUME_JNI(name) Java_org_lumeworkspace_cast_MobileTouchBridge_##name

enum {
    /* shortcut: fixed 16-slot session table; upgrade to dynamic table if concurrent mobile tiles exceed 16 */
    MAX_TOUCH_SESSIONS = 16,
    EVENT_FIELDS = 5,
    POINT_FIELDS = 2,
    WIRE_EVENT_BYTES = 40
};

typedef struct TouchSlot {
    bool active;
    bool retired;
    uint32_t gen;
    LumeMobileTouchMachine machine;
} TouchSlot;

static pthread_mutex_t g_table_mu = PTHREAD_MUTEX_INITIALIZER;
static TouchSlot g_slots[MAX_TOUCH_SESSIONS];

static bool decode_handle(jlong handle, uint32_t* out_idx, uint32_t* out_gen)
{
    uint64_t raw = (uint64_t)handle;
    uint32_t low = (uint32_t)raw;
    uint32_t gen = (uint32_t)(raw >> 32);
    if (low == 0u || low > MAX_TOUCH_SESSIONS || gen == 0u) {
        return false;
    }
    *out_idx = low - 1u;
    *out_gen = gen;
    return true;
}

static bool build_viewport(jint display_width,
                           jint display_height,
                           jint rotation,
                           jdouble x0,
                           jdouble y0,
                           jdouble x1,
                           jdouble y1,
                           LumeMobileViewport* out_vp)
{
    if (out_vp == NULL || display_width <= 0 || display_height <= 0) {
        return false;
    }
    if (rotation != LUME_ROT_0 && rotation != LUME_ROT_90 &&
        rotation != LUME_ROT_180 && rotation != LUME_ROT_270) {
        return false;
    }
    out_vp->display_width = (uint32_t)display_width;
    out_vp->display_height = (uint32_t)display_height;
    out_vp->rotation = (LumeMobileRotation)rotation;
    out_vp->content_x0 = (double)x0;
    out_vp->content_y0 = (double)y0;
    out_vp->content_x1 = (double)x1;
    out_vp->content_y1 = (double)y1;
    return true;
}

static bool write_event_array(JNIEnv* env, jdoubleArray out_event, const LumeMobileTouchEvent* ev)
{
    if (out_event == NULL || (*env)->GetArrayLength(env, out_event) < EVENT_FIELDS) {
        return false;
    }
    jdouble values[EVENT_FIELDS] = {
        (jdouble)ev->action,
        (jdouble)ev->px,
        (jdouble)ev->py,
        (jdouble)ev->scroll_dy,
        (jdouble)ev->sys_action
    };
    (*env)->SetDoubleArrayRegion(env, out_event, 0, EVENT_FIELDS, values);
    return true;
}

static uint32_t read_le32(const uint8_t* p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t* p)
{
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

static double read_le_f64(const uint8_t* p)
{
    uint64_t bits = read_le64(p);
    double out = 0.0;
    memcpy(&out, &bits, sizeof(out));
    return out;
}

static bool valid_wire_event(const LumeMobileTouchEvent* ev)
{
    if (!isfinite(ev->px) || !isfinite(ev->py) || !isfinite(ev->scroll_dy) ||
        ev->px < 0.0 || ev->py < 0.0 ||
        ev->px > (double)UINT32_MAX || ev->py > (double)UINT32_MAX) {
        return false;
    }
    switch (ev->action) {
    case LUME_TOUCH_NONE:
        return ev->px == 0.0 && ev->py == 0.0 &&
               ev->scroll_dy == 0.0 && ev->sys_action == LUME_SYS_NONE;
    case LUME_TOUCH_DOWN:
    case LUME_TOUCH_MOVE:
    case LUME_TOUCH_UP:
    case LUME_TOUCH_CANCEL:
        return ev->scroll_dy == 0.0 && ev->sys_action == LUME_SYS_NONE;
    case LUME_TOUCH_SCROLL:
        return ev->scroll_dy != 0.0 &&
               fabs(ev->scroll_dy) <= LUME_MOBILE_SCROLL_CLAMP &&
               ev->sys_action == LUME_SYS_NONE;
    case LUME_TOUCH_SYS_ACTION:
        return ev->px == 0.0 && ev->py == 0.0 && ev->scroll_dy == 0.0 &&
               (ev->sys_action == LUME_SYS_BACK ||
                ev->sys_action == LUME_SYS_HOME ||
                ev->sys_action == LUME_SYS_RECENTS ||
                ev->sys_action == LUME_SYS_NOTIFICATIONS);
    default:
        return false;
    }
}

JNIEXPORT jlong JNICALL LUME_JNI(nativeCreate)(JNIEnv* env,
                                               jclass cls,
                                               jint display_width,
                                               jint display_height,
                                               jint rotation,
                                               jdouble x0,
                                               jdouble y0,
                                               jdouble x1,
                                               jdouble y1)
{
    (void)env;
    (void)cls;

    LumeMobileViewport vp;
    if (!build_viewport(display_width, display_height, rotation, x0, y0, x1, y1, &vp)) {
        return 0;
    }
    LumeMobileTouchMachine init_machine;
    if (lume_mobile_touch_init(&init_machine, &vp) != LUME_MOBILE_OK) {
        return 0;
    }

    jlong handle = 0;
    pthread_mutex_lock(&g_table_mu);
    for (uint32_t i = 0; i < MAX_TOUCH_SESSIONS; ++i) {
        TouchSlot* slot = &g_slots[i];
        if (!slot->active && !slot->retired) {
            if (slot->gen == 0u) {
                slot->gen = 1u;
            }
            slot->machine = init_machine;
            slot->active = true;
            handle = (jlong)(((uint64_t)slot->gen << 32) | (uint64_t)(i + 1u));
            break;
        }
    }
    pthread_mutex_unlock(&g_table_mu);
    return handle;
}

JNIEXPORT jint JNICALL LUME_JNI(nativeDestroy)(JNIEnv* env, jclass cls, jlong handle)
{
    (void)env;
    (void)cls;

    uint32_t idx = 0u;
    uint32_t gen = 0u;
    if (!decode_handle(handle, &idx, &gen)) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }

    jint rc = (jint)LUME_MOBILE_ERR_INVALID_ARG;
    pthread_mutex_lock(&g_table_mu);
    TouchSlot* slot = &g_slots[idx];
    if (slot->active && slot->gen == gen) {
        memset(&slot->machine, 0, sizeof(slot->machine));
        slot->active = false;
        if (slot->gen == UINT32_MAX) {
            slot->retired = true;
        } else {
            slot->gen++;
        }
        rc = (jint)LUME_MOBILE_OK;
    }
    pthread_mutex_unlock(&g_table_mu);
    return rc;
}

JNIEXPORT jint JNICALL LUME_JNI(nativeMapPoint)(JNIEnv* env,
                                                jclass cls,
                                                jint display_width,
                                                jint display_height,
                                                jint rotation,
                                                jdouble x0,
                                                jdouble y0,
                                                jdouble x1,
                                                jdouble y1,
                                                jdouble nx,
                                                jdouble ny,
                                                jdoubleArray out_px_py)
{
    (void)cls;

    if (out_px_py == NULL || (*env)->GetArrayLength(env, out_px_py) < POINT_FIELDS) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }
    LumeMobileViewport vp;
    if (!build_viewport(display_width, display_height, rotation, x0, y0, x1, y1, &vp)) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }
    double px = 0.0;
    double py = 0.0;
    LumeMobileTouchStatus st = lume_mobile_map_point(&vp, (double)nx, (double)ny, &px, &py);
    if (st != LUME_MOBILE_OK) {
        return (jint)st;
    }
    jdouble pair[POINT_FIELDS] = { (jdouble)px, (jdouble)py };
    (*env)->SetDoubleArrayRegion(env, out_px_py, 0, POINT_FIELDS, pair);
    return (jint)LUME_MOBILE_OK;
}

JNIEXPORT jint JNICALL LUME_JNI(nativeSetViewport)(JNIEnv* env,
                                                   jclass cls,
                                                   jlong handle,
                                                   jint display_width,
                                                   jint display_height,
                                                   jint rotation,
                                                   jdouble x0,
                                                   jdouble y0,
                                                   jdouble x1,
                                                   jdouble y1,
                                                   jdoubleArray out_event)
{
    (void)cls;

    if (out_event == NULL || (*env)->GetArrayLength(env, out_event) < EVENT_FIELDS) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }
    uint32_t idx = 0u;
    uint32_t gen = 0u;
    if (!decode_handle(handle, &idx, &gen)) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }
    LumeMobileViewport vp;
    if (!build_viewport(display_width, display_height, rotation, x0, y0, x1, y1, &vp)) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }

    LumeMobileTouchEvent ev;
    memset(&ev, 0, sizeof(ev));
    LumeMobileTouchStatus st = LUME_MOBILE_ERR_INVALID_ARG;

    pthread_mutex_lock(&g_table_mu);
    TouchSlot* slot = &g_slots[idx];
    if (slot->active && slot->gen == gen) {
        st = lume_mobile_touch_set_viewport(&slot->machine, &vp, &ev);
    }
    pthread_mutex_unlock(&g_table_mu);

    if (st != LUME_MOBILE_OK) {
        return (jint)st;
    }
    return write_event_array(env, out_event, &ev) ? (jint)LUME_MOBILE_OK
                                                  : (jint)LUME_MOBILE_ERR_INVALID_ARG;
}

JNIEXPORT jint JNICALL LUME_JNI(nativeOnPointerAbs)(JNIEnv* env,
                                                    jclass cls,
                                                    jlong handle,
                                                    jdouble nx,
                                                    jdouble ny,
                                                    jdoubleArray out_event)
{
    (void)cls;

    if (out_event == NULL || (*env)->GetArrayLength(env, out_event) < EVENT_FIELDS) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }
    uint32_t idx = 0u;
    uint32_t gen = 0u;
    if (!decode_handle(handle, &idx, &gen)) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }

    LumeMobileTouchEvent ev;
    memset(&ev, 0, sizeof(ev));
    LumeMobileTouchStatus st = LUME_MOBILE_ERR_INVALID_ARG;

    pthread_mutex_lock(&g_table_mu);
    TouchSlot* slot = &g_slots[idx];
    if (slot->active && slot->gen == gen) {
        st = lume_mobile_touch_on_pointer_abs(&slot->machine, (double)nx, (double)ny, &ev);
    }
    pthread_mutex_unlock(&g_table_mu);

    if (st != LUME_MOBILE_OK) {
        return (jint)st;
    }
    return write_event_array(env, out_event, &ev) ? (jint)LUME_MOBILE_OK
                                                  : (jint)LUME_MOBILE_ERR_INVALID_ARG;
}

JNIEXPORT jint JNICALL LUME_JNI(nativeOnButton)(JNIEnv* env,
                                                jclass cls,
                                                jlong handle,
                                                jint button,
                                                jboolean down,
                                                jdoubleArray out_event)
{
    (void)cls;

    if (out_event == NULL || (*env)->GetArrayLength(env, out_event) < EVENT_FIELDS) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }
    if (button < 0) {
        return (jint)LUME_MOBILE_ERR_OUT_OF_RANGE;
    }
    uint32_t idx = 0u;
    uint32_t gen = 0u;
    if (!decode_handle(handle, &idx, &gen)) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }

    LumeMobileTouchEvent ev;
    memset(&ev, 0, sizeof(ev));
    LumeMobileTouchStatus st = LUME_MOBILE_ERR_INVALID_ARG;

    pthread_mutex_lock(&g_table_mu);
    TouchSlot* slot = &g_slots[idx];
    if (slot->active && slot->gen == gen) {
        st = lume_mobile_touch_on_button(&slot->machine, (uint32_t)button, down != JNI_FALSE, &ev);
    }
    pthread_mutex_unlock(&g_table_mu);

    if (st != LUME_MOBILE_OK) {
        return (jint)st;
    }
    return write_event_array(env, out_event, &ev) ? (jint)LUME_MOBILE_OK
                                                  : (jint)LUME_MOBILE_ERR_INVALID_ARG;
}

JNIEXPORT jint JNICALL LUME_JNI(nativeOnWheel)(JNIEnv* env,
                                               jclass cls,
                                               jlong handle,
                                               jdouble dy,
                                               jdoubleArray out_event)
{
    (void)cls;

    if (out_event == NULL || (*env)->GetArrayLength(env, out_event) < EVENT_FIELDS) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }
    uint32_t idx = 0u;
    uint32_t gen = 0u;
    if (!decode_handle(handle, &idx, &gen)) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }

    LumeMobileTouchEvent ev;
    memset(&ev, 0, sizeof(ev));
    LumeMobileTouchStatus st = LUME_MOBILE_ERR_INVALID_ARG;

    pthread_mutex_lock(&g_table_mu);
    TouchSlot* slot = &g_slots[idx];
    if (slot->active && slot->gen == gen) {
        st = lume_mobile_touch_on_wheel(&slot->machine, (double)dy, &ev);
    }
    pthread_mutex_unlock(&g_table_mu);

    if (st != LUME_MOBILE_OK) {
        return (jint)st;
    }
    return write_event_array(env, out_event, &ev) ? (jint)LUME_MOBILE_OK
                                                  : (jint)LUME_MOBILE_ERR_INVALID_ARG;
}

JNIEXPORT jint JNICALL LUME_JNI(nativeCancel)(JNIEnv* env,
                                              jclass cls,
                                              jlong handle,
                                              jdoubleArray out_event)
{
    (void)cls;

    if (out_event == NULL || (*env)->GetArrayLength(env, out_event) < EVENT_FIELDS) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }
    uint32_t idx = 0u;
    uint32_t gen = 0u;
    if (!decode_handle(handle, &idx, &gen)) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }

    LumeMobileTouchEvent ev;
    memset(&ev, 0, sizeof(ev));
    LumeMobileTouchStatus st = LUME_MOBILE_ERR_INVALID_ARG;

    pthread_mutex_lock(&g_table_mu);
    TouchSlot* slot = &g_slots[idx];
    if (slot->active && slot->gen == gen) {
        st = lume_mobile_touch_cancel(&slot->machine, &ev);
    }
    pthread_mutex_unlock(&g_table_mu);

    if (st != LUME_MOBILE_OK) {
        return (jint)st;
    }
    return write_event_array(env, out_event, &ev) ? (jint)LUME_MOBILE_OK
                                                  : (jint)LUME_MOBILE_ERR_INVALID_ARG;
}

JNIEXPORT jint JNICALL LUME_JNI(nativeValidateClipboard)(JNIEnv* env,
                                                         jclass cls,
                                                         jbyteArray utf8_bytes,
                                                         jboolean sensitive)
{
    (void)cls;

    if (utf8_bytes == NULL) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }
    jsize len = (*env)->GetArrayLength(env, utf8_bytes);
    if (len <= 0) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }
    if ((size_t)len > LUME_MOBILE_MAX_CLIPBOARD_BYTES) {
        return (jint)LUME_MOBILE_ERR_OUT_OF_RANGE;
    }
    /* Pin actual byte array for bounds-clean C11 validation; release with JNI_ABORT (no write-back, never logged). */
    jbyte* raw = (*env)->GetByteArrayElements(env, utf8_bytes, NULL);
    if (raw == NULL) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }
    LumeMobileTouchStatus st =
        lume_mobile_validate_clipboard((const char*)raw, (size_t)len, sensitive != JNI_FALSE);
    (*env)->ReleaseByteArrayElements(env, utf8_bytes, raw, JNI_ABORT);
    return (jint)st;
}

JNIEXPORT jint JNICALL LUME_JNI(nativeDecodeWireEvent)(JNIEnv* env,
                                                       jclass cls,
                                                       jbyteArray wire_bytes,
                                                       jdoubleArray out_event)
{
    (void)cls;

    if (wire_bytes == NULL || out_event == NULL ||
        (*env)->GetArrayLength(env, out_event) < EVENT_FIELDS) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }
    if ((*env)->GetArrayLength(env, wire_bytes) != WIRE_EVENT_BYTES) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }

    jbyte raw_jbytes[WIRE_EVENT_BYTES];
    (*env)->GetByteArrayRegion(env, wire_bytes, 0, WIRE_EVENT_BYTES, raw_jbytes);
    uint8_t buf[WIRE_EVENT_BYTES];
    memcpy(buf, raw_jbytes, WIRE_EVENT_BYTES);

    /* Both ABI padding words (bytes 4..7 and 36..39) must be zero on the wire. */
    if (read_le32(buf + 4) != 0u || read_le32(buf + 36) != 0u) {
        return (jint)LUME_MOBILE_ERR_INVALID_ARG;
    }

    LumeMobileTouchEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.action = (LumeMobileTouchAction)read_le32(buf + 0);
    ev.px = read_le_f64(buf + 8);
    ev.py = read_le_f64(buf + 16);
    ev.scroll_dy = read_le_f64(buf + 24);
    ev.sys_action = (LumeMobileSysAction)read_le32(buf + 32);

    if (!valid_wire_event(&ev)) {
        return (jint)LUME_MOBILE_ERR_OUT_OF_RANGE;
    }
    return write_event_array(env, out_event, &ev) ? (jint)LUME_MOBILE_OK
                                                  : (jint)LUME_MOBILE_ERR_INVALID_ARG;
}
