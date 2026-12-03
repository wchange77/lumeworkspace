/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Host C11 test harness for lume_mobile_jni.c using a minimal fake JNIEnv.
 * Exercises handle-table safety, 4-way rotation + letterbox un-mapping,
 * drag/back/scroll/cancel flows, clipboard bounds, and 40-byte wire decoding.
 */

#include <jni.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lume_mobile_touch.h"

/* Non-strippable assertion macro so Release/RelWithDebInfo (-DNDEBUG) runs all checks under -Werror. */
#define CHECK(expr)                                                                  \
    do {                                                                             \
        if (!(expr)) {                                                               \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);          \
            abort();                                                                 \
        }                                                                            \
    } while (0)

/* Declarations for the JNI entry points compiled alongside this test. */
JNIEXPORT jlong JNICALL Java_org_lumeworkspace_cast_MobileTouchBridge_nativeCreate(
    JNIEnv*, jclass, jint, jint, jint, jdouble, jdouble, jdouble, jdouble);
JNIEXPORT jint JNICALL Java_org_lumeworkspace_cast_MobileTouchBridge_nativeDestroy(
    JNIEnv*, jclass, jlong);
JNIEXPORT jint JNICALL Java_org_lumeworkspace_cast_MobileTouchBridge_nativeMapPoint(
    JNIEnv*, jclass, jint, jint, jint, jdouble, jdouble, jdouble, jdouble, jdouble, jdouble, jdoubleArray);
JNIEXPORT jint JNICALL Java_org_lumeworkspace_cast_MobileTouchBridge_nativeSetViewport(
    JNIEnv*, jclass, jlong, jint, jint, jint, jdouble, jdouble, jdouble, jdouble, jdoubleArray);
JNIEXPORT jint JNICALL Java_org_lumeworkspace_cast_MobileTouchBridge_nativeOnPointerAbs(
    JNIEnv*, jclass, jlong, jdouble, jdouble, jdoubleArray);
JNIEXPORT jint JNICALL Java_org_lumeworkspace_cast_MobileTouchBridge_nativeOnButton(
    JNIEnv*, jclass, jlong, jint, jboolean, jdoubleArray);
JNIEXPORT jint JNICALL Java_org_lumeworkspace_cast_MobileTouchBridge_nativeOnWheel(
    JNIEnv*, jclass, jlong, jdouble, jdoubleArray);
JNIEXPORT jint JNICALL Java_org_lumeworkspace_cast_MobileTouchBridge_nativeCancel(
    JNIEnv*, jclass, jlong, jdoubleArray);
JNIEXPORT jint JNICALL Java_org_lumeworkspace_cast_MobileTouchBridge_nativeValidateClipboard(
    JNIEnv*, jclass, jbyteArray, jboolean);
JNIEXPORT jint JNICALL Java_org_lumeworkspace_cast_MobileTouchBridge_nativeDecodeWireEvent(
    JNIEnv*, jclass, jbyteArray, jdoubleArray);

typedef struct FakeArray {
    jsize length;
    void* data;
} FakeArray;

static jsize JNICALL fake_get_array_length(JNIEnv* env, jarray array)
{
    (void)env;
    const FakeArray* fa = (const FakeArray*)array;
    return fa != NULL ? fa->length : 0;
}

static void JNICALL fake_set_double_region(JNIEnv* env,
                                           jdoubleArray array,
                                           jsize start,
                                           jsize len,
                                           const jdouble* buf)
{
    (void)env;
    FakeArray* fa = (FakeArray*)array;
    CHECK(fa != NULL && start >= 0 && len >= 0 && start + len <= fa->length);
    memcpy(((jdouble*)fa->data) + start, buf, (size_t)len * sizeof(jdouble));
}

static void JNICALL fake_get_byte_region(JNIEnv* env,
                                         jbyteArray array,
                                         jsize start,
                                         jsize len,
                                         jbyte* buf)
{
    (void)env;
    const FakeArray* fa = (const FakeArray*)array;
    CHECK(fa != NULL && start >= 0 && len >= 0 && start + len <= fa->length);
    memcpy(buf, ((const jbyte*)fa->data) + start, (size_t)len);
}

static jbyte* JNICALL fake_get_byte_elements(JNIEnv* env, jbyteArray array, jboolean* is_copy)
{
    (void)env;
    if (is_copy != NULL) {
        *is_copy = JNI_FALSE;
    }
    FakeArray* fa = (FakeArray*)array;
    return fa != NULL ? (jbyte*)fa->data : NULL;
}

static void JNICALL fake_release_byte_elements(JNIEnv* env, jbyteArray array, jbyte* elems, jint mode)
{
    (void)env;
    (void)array;
    (void)elems;
    CHECK(mode == JNI_ABORT);
}

static bool near(double a, double b)
{
    return fabs(a - b) < 1e-6;
}

static void put_le32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put_le_f64(uint8_t* p, double v)
{
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    put_le32(p, (uint32_t)(bits & 0xffffffffu));
    put_le32(p + 4, (uint32_t)(bits >> 32));
}

static void test_handle_lifecycle_and_forged_handles(JNIEnv* env)
{
    jdouble ev_buf[5] = {0};
    FakeArray ev_arr = { 5, ev_buf };

    /* Invalid viewport arguments fail closed with handle == 0. */
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeCreate(
               env, NULL, 0, 2400, 0, 0.0, 0.0, 1.0, 1.0) == 0);
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeCreate(
               env, NULL, 1080, 2400, 45, 0.0, 0.0, 1.0, 1.0) == 0);
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeCreate(
               env, NULL, 1080, 2400, 0, 0.8, 0.0, 0.2, 1.0) == 0);

    jlong h1 = Java_org_lumeworkspace_cast_MobileTouchBridge_nativeCreate(
        env, NULL, 1080, 2400, 0, 0.0, 0.0, 1.0, 1.0);
    CHECK(h1 != 0);

    /* Destroy succeeds once, then stale handle is rejected even after slot reuse. */
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeDestroy(env, NULL, h1) ==
           LUME_MOBILE_OK);
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeDestroy(env, NULL, h1) ==
           LUME_MOBILE_ERR_INVALID_ARG);
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeCancel(
               env, NULL, h1, (jdoubleArray)&ev_arr) == LUME_MOBILE_ERR_INVALID_ARG);

    jlong h2 = Java_org_lumeworkspace_cast_MobileTouchBridge_nativeCreate(
        env, NULL, 1080, 2400, 90, 0.0, 0.0, 1.0, 1.0);
    CHECK(h2 != 0 && h2 != h1);
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeCancel(
               env, NULL, h1, (jdoubleArray)&ev_arr) == LUME_MOBILE_ERR_INVALID_ARG);

    /* Forged handles (0, out-of-range slot, zero generation) are rejected. */
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeDestroy(env, NULL, 0) ==
           LUME_MOBILE_ERR_INVALID_ARG);
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeDestroy(env, NULL, 0x0000000100000099LL) ==
           LUME_MOBILE_ERR_INVALID_ARG);
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeDestroy(env, NULL, h2) ==
           LUME_MOBILE_OK);
}

static void test_rotations_drag_back_scroll_and_cancel(JNIEnv* env)
{
    jdouble pt_buf[2] = {0};
    FakeArray pt_arr = { 2, pt_buf };

    /* Verify all 4 clockwise rotations at (0, 0) on 1080x2400 display. */
    const int rots[4] = { 0, 90, 180, 270 };
    const double exp_x[4] = { 0.0, 1079.0, 1079.0, 0.0 };
    const double exp_y[4] = { 0.0, 0.0, 2399.0, 2399.0 };
    for (int i = 0; i < 4; ++i) {
        CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeMapPoint(
                   env, NULL, 1080, 2400, rots[i], 0.0, 0.0, 1.0, 1.0,
                   0.0, 0.0, (jdoubleArray)&pt_arr) == LUME_MOBILE_OK);
        CHECK(near(pt_buf[0], exp_x[i]) && near(pt_buf[1], exp_y[i]));
    }

    /* Pillarboxed active video [0.25, 0.75] x [0, 1] rotated 90 deg (matches hub mobile_e2e_test). */
    jlong h = Java_org_lumeworkspace_cast_MobileTouchBridge_nativeCreate(
        env, NULL, 1001, 2001, 90, 0.25, 0.0, 0.75, 1.0);
    CHECK(h != 0);

    jdouble ev[5] = {0};
    FakeArray ev_arr = { 5, ev };

    /* Hover in left pillarbox clamps to u=0; with rot 90 -> px=750, py=0 at ny=0.25. */
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeOnPointerAbs(
               env, NULL, h, 0.1, 0.25, (jdoubleArray)&ev_arr) == LUME_MOBILE_OK);
    CHECK((int)ev[0] == LUME_TOUCH_NONE);

    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeOnButton(
               env, NULL, h, 0, JNI_TRUE, (jdoubleArray)&ev_arr) == LUME_MOBILE_OK);
    CHECK((int)ev[0] == LUME_TOUCH_DOWN && near(ev[1], 750.0) && near(ev[2], 0.0));

    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeOnPointerAbs(
               env, NULL, h, 0.5, 0.5, (jdoubleArray)&ev_arr) == LUME_MOBILE_OK);
    CHECK((int)ev[0] == LUME_TOUCH_MOVE && near(ev[1], 500.0) && near(ev[2], 1000.0));

    /* Scroll clamps to 12.0. */
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeOnWheel(
               env, NULL, h, 99.0, (jdoubleArray)&ev_arr) == LUME_MOBILE_OK);
    CHECK((int)ev[0] == LUME_TOUCH_SCROLL && near(ev[3], LUME_MOBILE_SCROLL_CLAMP));

    /* Right click down -> BACK. */
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeOnButton(
               env, NULL, h, 1, JNI_TRUE, (jdoubleArray)&ev_arr) == LUME_MOBILE_OK);
    CHECK((int)ev[0] == LUME_TOUCH_SYS_ACTION && (int)ev[4] == LUME_SYS_BACK);

    /* Mid-drag rotation emits mandatory LUME_TOUCH_CANCEL. */
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeSetViewport(
               env, NULL, h, 1001, 2001, 180, 0.25, 0.0, 0.75, 1.0,
               (jdoubleArray)&ev_arr) == LUME_MOBILE_OK);
    CHECK((int)ev[0] == LUME_TOUCH_CANCEL && near(ev[1], 500.0) && near(ev[2], 1000.0));

    /* Subsequent cancel is idempotent (NONE). */
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeCancel(
               env, NULL, h, (jdoubleArray)&ev_arr) == LUME_MOBILE_OK);
    CHECK((int)ev[0] == LUME_TOUCH_NONE);

    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeDestroy(env, NULL, h) ==
           LUME_MOBILE_OK);
}

static void test_clipboard_and_wire_decode(JNIEnv* env)
{
    static uint8_t max_clip[LUME_MOBILE_MAX_CLIPBOARD_BYTES + 1u];
    memset(max_clip, 'a', sizeof(max_clip));
    uint8_t small_clip[8] = "secret!";
    FakeArray small_arr = { 7, small_clip };
    FakeArray empty_arr = { 0, small_clip };
    FakeArray max_arr = { (jsize)LUME_MOBILE_MAX_CLIPBOARD_BYTES, max_clip };
    FakeArray over_arr = { (jsize)(LUME_MOBILE_MAX_CLIPBOARD_BYTES + 1u), max_clip };

    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeValidateClipboard(
               env, NULL, (jbyteArray)&small_arr, JNI_TRUE) == LUME_MOBILE_OK);
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeValidateClipboard(
               env, NULL, (jbyteArray)&max_arr, JNI_FALSE) == LUME_MOBILE_OK);
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeValidateClipboard(
               env, NULL, (jbyteArray)&empty_arr, JNI_FALSE) == LUME_MOBILE_ERR_INVALID_ARG);
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeValidateClipboard(
               env, NULL, (jbyteArray)&over_arr, JNI_FALSE) == LUME_MOBILE_ERR_OUT_OF_RANGE);

    /* Valid 40-byte Hub mobile.touch wire frame (TouchDown at 500, 1000). */
    uint8_t wire[40];
    memset(wire, 0, sizeof(wire));
    put_le32(wire + 0, (uint32_t)LUME_TOUCH_DOWN);
    put_le_f64(wire + 8, 500.0);
    put_le_f64(wire + 16, 1000.0);

    FakeArray wire_arr = { 40, wire };
    jdouble ev[5] = {0};
    FakeArray ev_arr = { 5, ev };

    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeDecodeWireEvent(
               env, NULL, (jbyteArray)&wire_arr, (jdoubleArray)&ev_arr) == LUME_MOBILE_OK);
    CHECK((int)ev[0] == LUME_TOUCH_DOWN && near(ev[1], 500.0) && near(ev[2], 1000.0));

    /* Non-zero padding must fail closed. */
    wire[4] = 1;
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeDecodeWireEvent(
               env, NULL, (jbyteArray)&wire_arr, (jdoubleArray)&ev_arr) == LUME_MOBILE_ERR_INVALID_ARG);
    wire[4] = 0;

    /* Valid SYSTEM BACK event. */
    memset(wire, 0, sizeof(wire));
    put_le32(wire + 0, (uint32_t)LUME_TOUCH_SYS_ACTION);
    put_le32(wire + 32, (uint32_t)LUME_SYS_BACK);
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeDecodeWireEvent(
               env, NULL, (jbyteArray)&wire_arr, (jdoubleArray)&ev_arr) == LUME_MOBILE_OK);
    CHECK((int)ev[0] == LUME_TOUCH_SYS_ACTION && (int)ev[4] == LUME_SYS_BACK);

    /* Out-of-bounds scroll must fail closed. */
    memset(wire, 0, sizeof(wire));
    put_le32(wire + 0, (uint32_t)LUME_TOUCH_SCROLL);
    put_le_f64(wire + 24, 13.0);
    CHECK(Java_org_lumeworkspace_cast_MobileTouchBridge_nativeDecodeWireEvent(
               env, NULL, (jbyteArray)&wire_arr, (jdoubleArray)&ev_arr) == LUME_MOBILE_ERR_OUT_OF_RANGE);
}

int main(void)
{
    struct JNINativeInterface_ table;
    memset(&table, 0, sizeof(table));
    table.GetArrayLength = fake_get_array_length;
    table.SetDoubleArrayRegion = fake_set_double_region;
    table.GetByteArrayRegion = fake_get_byte_region;
    table.GetByteArrayElements = fake_get_byte_elements;
    table.ReleaseByteArrayElements = fake_release_byte_elements;
    JNIEnv env = &table;

    test_handle_lifecycle_and_forged_handles(&env);
    test_rotations_drag_back_scroll_and_cancel(&env);
    test_clipboard_and_wire_decode(&env);

    printf("[mobile/android/cpp] ALL 3 JNI suites passed.\n");
    return 0;
}
