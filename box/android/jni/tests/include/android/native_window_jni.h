/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef TEST_NATIVE_WINDOW_JNI_H
#define TEST_NATIVE_WINDOW_JNI_H

#include <jni.h>
typedef struct ANativeWindow ANativeWindow;
ANativeWindow* ANativeWindow_fromSurface(JNIEnv*, jobject);
void ANativeWindow_release(ANativeWindow*);

#endif
