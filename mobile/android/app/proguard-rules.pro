# SPDX-License-Identifier: GPL-3.0-only
# Keep JNI bridge class and native entry points referenced by liblume_mobile_jni.so.
-keep class org.lumeworkspace.cast.MobileTouchBridge {
    native <methods>;
}
-keepclassmembers class org.lumeworkspace.cast.MobileTouchBridge$Companion {
    native <methods>;
}
