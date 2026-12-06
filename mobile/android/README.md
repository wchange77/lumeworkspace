# LumeCast Android — Lume Companion App (`mobile/android`)

Installable GPL-3.0-only Android **Lume Companion App** APK for LumeWorkspace (`kind: "android"`).

> **Lightweight Companion Role (D4)**: `mobile/android` is converged as the lightweight **Lume Companion App** (QR/6-digit pairing, wireless touchpad/keyboard remote, stream URL / Wi-Fi credential push, and lightweight fallback `MediaProjection` casting when ADB `box/scrcpy` is unavailable). Heavy off-screen single-app virtual-display casting and UHID input are handled exclusively by `box/scrcpy/` — do not duplicate those features here.

## Architecture

| Layer | Package / Path | Responsibility |
| :--- | :--- | :--- |
| **Native JNI Bridge** | `app/src/main/cpp/` (`liblume_mobile_jni.so`) | Compiles `mobile/bridge/src/lume_mobile_touch.c` (C11, public NDK only, `arm64-v8a` + `armeabi-v7a`, 16 KB page-aligned, version-script symbol visibility) for `org.lumeworkspace.cast.MobileTouchBridge`. |
| **Zero-Trust Pairing & Control** | `org.lumeworkspace.cast.net` | Manual 6-digit code + host/port or Hub-emitted multi-`addr` `lume://pair?...` URI (strictly aligned with `hub/internal/pairing/uri.go`), Ed25519 self-signed X.509 v3 device identity, strict TLS 1.3 mTLS with pinned Hub Ed25519 SHA-256 fingerprint (zero plaintext fallback), app-private Keystore-sealed storage (`dataExtractionRules` disables cloud backup and D2D transfer), Contract 3 `TileControlBus` NDJSON v1 lifecycle (`source.attach`, live in-place geometry/rotation via `source.ping` ack, `tile.qos` pause/IDR, 64 KiB `EXTRA_IS_SENSITIVE` clipboard). |
| **Hardware Capture & LAU1** | `org.lumeworkspace.cast.capture` | Foreground `MediaProjection` service (`FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION`) + public `MediaCodec` hardware H.264 (opt-in H.265) encoder streaming Annex-B AUs and reverse IDR keyframe requests over the paired Hub's pinned TLS 1.3 mTLS `/v1/media` (`Upgrade: lume-media-v1`) tunnel by default (zero plaintext fallback on LAN; optional loopback-only diagnostic override), with `hidden` -> 0 bps pause, pre-IDR frame gating on resume/reconnect, pre-encode `target_fps` capping (`KEY_MAX_FPS_TO_ENCODER`), lock-screen privacy gate (`ACTION_SCREEN_OFF` / `ACTION_USER_PRESENT`), and bounded backoff / immediate 401/403 teardown. |
| **Opt-in Accessibility Input** | `org.lumeworkspace.cast.input` | Strictly opt-in `AccessibilityService` consuming decoded `MobileTouchBridge` actions (`DOWN/MOVE/UP/CANCEL`, `BACK`, `HOME`, `RECENTS`, `NOTIFICATIONS`, bounded scroll/fling). Clean view-only fallback when disabled; no root or external hardware required. |

## Pair and cast

The app follows the phone's language (English or Simplified Chinese).

1. On the box, open the panel and tap **Show pairing code**.
2. Scan the QR code with the phone's camera. Android opens the `lume://pair` link in LumeCast.
3. Check that the 6 digits LumeCast shows match the box, then tap **Pair**.

Once paired, LumeCast opens on **Cast to the box**: tap **Start casting**. The **Touch control** card says whether the optional Accessibility service is on; casting works without it (view only), and turning it on lets the AR cursor control the phone without root. The card updates when you come back from Settings.

Got the pairing link as text instead? Copy it on the phone and tap **Paste pairing link**; the same check-the-code dialog appears. **Manual entry and advanced options** holds the address, port, 64-character fingerprint, code and the loopback diagnostics.

## Build Requirements (CI & Local)

- **JDK**: 17 or 21 (`JavaVersion.VERSION_17` bytecode; Gradle 8.7 + AGP 8.5.2).
- **Android SDK**: `platforms;android-35`, `build-tools;35.0.0` (or newer, required for `zipalign -P 16`), `cmake;3.22.1+`, and NDK r26+ (verified with NDK r28 `28.2.13676358`).
- **Gradle**: `8.7..8.x` (`gradle/wrapper/gradle-wrapper.properties` pins Gradle 8.7 & SHA-256; AGP 8.5.2 does not support Gradle 9.x).

### Non-Interactive APK Build (GitHub Actions `ubuntu-24.04` or Local)

```bash
export JAVA_HOME=/usr/lib/jvm/java-17-openjdk-amd64
export ANDROID_HOME=/usr/local/lib/android/sdk
bash mobile/android/scripts/build_apk.sh
```

Outputs:
- `mobile/android/dist/lumecast-android-debug.apk`
- `mobile/android/dist/lumecast-android-release-unsigned.apk`
- `mobile/android/dist/lumecast-android-release.apk`: the release variant signed through `box/android/scripts/sign_apk.sh`. With `LUME_RELEASE_KEYSTORE`, `LUME_RELEASE_KEY_ALIAS` and `LUME_RELEASE_KEYSTORE_PASSWORD` set it carries the release key; otherwise a throwaway key whose certificate says "NOT FOR RELEASE". Published releases ship this file, signed with the release key.

### Standalone Native NDK Verification (`arm64-v8a` + `armeabi-v7a`)

```bash
for ABI in arm64-v8a armeabi-v7a; do
  cmake -S mobile/android/app/src/main/cpp -B "build-android-$ABI" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="$ABI" -DANDROID_PLATFORM=android-33 -DCMAKE_BUILD_TYPE=Release
  cmake --build "build-android-$ABI"
done
```

### Host C11 JNI Tests (ASan + UBSan)

```bash
cmake -S mobile/android/app/src/main/cpp -B build-host-jni \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
cmake --build build-host-jni
ctest --test-dir build-host-jni --output-on-failure -V
```

## Platform Support

- `minSdk = 33` (Android 13+), aligned with native platform JCA `Ed25519` TLS 1.3 mTLS client certificates, `ClipDescription.EXTRA_IS_SENSITIVE`, and `Context.RECEIVER_NOT_EXPORTED`.
