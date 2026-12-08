# LumeBox for Android

LumeBox runs on ARM64 Android 9 or later. The workspace uses Vulkan 1.1 and the Box stereo and warp shaders. Hardware video also needs MediaCodec and Vulkan Android hardware-buffer import. The Hub controls and license screen are available on devices without Vulkan.

## Build the APK on Ubuntu 24.04

Use JDK 17, Gradle 8.7, stable Rust, Go 1.22 or later, CMake, Ninja and Python 3. Set `ANDROID_HOME` to the Android SDK and place `sdkmanager`, `gradle` and the language tools on `PATH`. On a disposable GitHub Actions runner, use `actions/setup-java` for JDK 17 and `gradle/actions/setup-gradle` with `gradle-version: '8.7'`.

From the repository root:

```sh
sdkmanager 'platforms;android-35' 'build-tools;34.0.0' 'ndk;26.3.11579264'
rustup target add aarch64-linux-android
bash ./tools/audit-public.sh
bash box/android/scripts/stage_native.sh --apk
```

`--apk` builds the debug variant and signs it with the local debug key; it is for development and supports sideloading with `adb install -r`. To reuse an existing debug signing key, set `ANDROID_USER_HOME` to the directory containing it.

`--apk --release` builds the non-debuggable release variant and signs it through `scripts/sign_apk.sh`: with the release key when `LUME_RELEASE_KEYSTORE`, `LUME_RELEASE_KEY_ALIAS` and `LUME_RELEASE_KEYSTORE_PASSWORD` are set, otherwise with a throwaway key whose certificate says "NOT FOR RELEASE". With `LUME_RELEASE_CERT_SHA256` set to the release certificate's SHA-256 digest, a package signed by any other certificate is deleted and the build fails; the release workflow requires it for tags. The aligned, unsigned package is kept as `build/lumebox-android-arm64-unsigned.apk`: the release workflow builds without any key and signs that file in a job of its own, the only one that can read the release key (the key is kept in a GitHub environment that admits `v*` tags only), so no build tool runs in a job that holds the key. CI's emulator job installs this release variant too. `LUME_VERSION_NAME=major.minor.patch` sets the version the APK and the Hub inside it report; without it both report the default in `app/build.gradle.kts`. Published releases are signed with the release key, so one release installs over another with `adb install -r`; a package signed with any other key (a debug build, a dry run, or the debug-signed v0.5.0 package) has to be uninstalled first, which clears the box's pairing data.

Omit `--apk` to stage just the four native files under `app/build/generated/lumeNative/jniLibs/arm64-v8a/`. Pass `--ndk DIR` to choose an NDK or supply `--box-so FILE`, `--rtc-so FILE` and `--lumehub-bin FILE` to reuse individual Android ARM64 builds. The script builds omitted inputs with `-Wl,-z,max-page-size=16384` (16 KB ELF `PT_LOAD` alignment for Android 15/16) and always compiles the JNI host, linking in `box/audio` (built by `box/audio/build_android_arm64.sh`) for sound. It checks the Box C and JNI exports against the header and the Java and Kotlin declarations (`LumeBox.java`, `RustHudBridge.kt`, `BoxAudio.kt`), verifies every staged `.so` via `verify_16kb_alignment.py`, and when `--apk` is passed repacks `.so` entries uncompressed on 16 KB ZIP boundaries while keeping `android:extractNativeLibs="true"` so Android extracts PIE `liblumehub.so` (and optional `liblumeairplay.so`) into the read-only native library directory, then signs and verifies with `apksigner`.

## Run the workspace

1. Open LumeBox for a calibration-free stereo preview. The panel follows the system language (English or Simplified Chinese). Under **Advanced options**, use **Open profile** to choose a UTF-8 `GlassesProfile` JSON file up to 4 KiB. The profile controls panel geometry, eye offsets and any supplied distortion. Use **Reset profile** to return to the preview. See the [profile schema](../README.md#runtime-display-profiles).
2. Use **Layout** to switch between Theater Arc and Dual Row. **Recenter** brings the tiles back to your current direction. The app uses an Android dynamic gyro when the system exposes one and otherwise uses the built-in gyro or rotation vector. A device without motion sensors shows a fixed view. Host sensor integrations can feed generic timestamped samples through `LumeBox.pushImu`.
3. Pairing sits at the top of the panel. **Show pairing code** opens a Hub pairing window and shows the 6-digit code, a countdown bar and a QR code of the `lume://pair` link, which carries the Hub's address and public key pin. The QR code needs a LAN address; it keeps the first three addresses so it stays coarse enough to scan, and the full link is under **Advanced options**. In 3D SBS the overlay copies the panel into both eyes, so each eye shows the same square code. **Screens** lists each paired source with its Hub state: connecting, in focus, in view, paused (out of view) or offline. The app starts the Hub in the foreground and stops it on leaving the activity.
4. While a source is streaming and nobody touches a control for 8 seconds, the panel folds into a translucent capsule at the top right that shows the screen count. **Hide** in the panel header and the capsule fold and unfold it by hand. The panel never folds while a pairing code is on show.
5. A paired source coming online opens its H.264 receiver on loopback. A Hub supporting `bind-media` forwards the paired stream to that port. The Box enrolls its app-private Ed25519 scene key through the owner socket. Head movement then sends focus, peripheral and hidden QoS over the authenticated scene connection. When the last source leaves, the stereo preview returns.
6. AirPlay sound plays on the box's media output through `box/audio` (AAudio, low latency, 48 kHz stereo). The **Audio** button sets what is heard: *Follow focus* plays only the focused screen, *Mix all* plays every screen, *Lock* keeps one screen. The volume keys set the system media volume. The receiver sends its decoded audio to an owner-only socket in the app's private files (`app_audio/airplay.sock`); the app refuses packets for any other screen and connections from other users. If the box has no audio output, AirPlay still mirrors the picture without sound. When the output device goes away (HDMI or USB audio unplugged), the app reopens the output once it is back. Leaving the activity stops the sound and logs one `LumeBoxAudio` line with what played, for checking a session with `adb logcat -s LumeBoxAudio`.
7. **Local video via ADB**, under **Advanced options**, shows the receiver ports and display counters. Use a displayed port to test over USB, including with an older Hub that lacks media forwarding.

```sh
adb forward "tcp:$PORT" "tcp:$PORT"
build/lume-au-send --file "$STREAM" --port "$PORT" --tile "$TILE_ID" --tcp
```

## Presentation measurements

`LumeBox.getPresentationStats` counts scene submissions, present requests accepted by Vulkan, and display ticks ending without an accepted request. A tick can present an earlier completed scene. A skipped acquisition, an out-of-date swapchain, or a failed final pass counts as one skipped tick.

Enable `setStageTiming(true)` or the diagnostic switch to sample the latest accepted present. Read the stats after each frame to collect samples. Decode readiness comes from the freshest new local decoder frame in that scene, identified by tile and sequence. Scene submit and present request are sampled immediately before their Vulkan queue calls. All three timestamps are nanoseconds on Android `CLOCK_MONOTONIC` (the `System.nanoTime()` clock). A missing stage reads zero. Measuring when the display emits light requires an external sensor.

## Check without a device

```sh
cargo test --manifest-path box/Cargo.toml --all-features
cargo check --manifest-path box/Cargo.toml --target aarch64-linux-android --features native-vulkan
bash box/android/jni/tests/run.sh
python3 ./tools/verify_contracts.py
bash ./tools/audit-public.sh
```

The C11 host test uses JDK 17 JNI headers, a fake window and the Rust host library. It checks generational handles, wrong-thread and stale access, and the Contract 1 `1/0/error` translation and frame return. The same script runs the audio test against a fake AAudio: AirPlay packets on the socket are heard only when focus or the audio route allows, a lost output device is reopened, and stopping removes the socket.

## Check the sound on a device

```sh
box/android/jni/tests/run_device_audio.sh --ndk "$ANDROID_HOME/ndk/26.3.11579264" --serial "$SERIAL"
```

This builds the app's audio engine with the AirPlay receiver's audio module into one command-line program, runs it over `adb` and plays a quiet 440 Hz tone for about 15 seconds. It needs no APK and leaves nothing on the device. It passes when AAudio opens at 48 kHz stereo, every packet reaches the mixer, AAudio pulls audio in real time and a stop and second start work. It also prints, for audio stamped to play now, 100, 250 and 500 ms ahead, and 400 ms late, how far from its play time the mixer played it (`skew_mid_ms`, positive is late), how often it held or dropped audio (`resyncs`) and how much it queued. To see that the sound reaches the audio driver, compare `Frames written` in `adb shell dumpsys media.audio_flinger` before and during a run. Write that dump to a file and read the file: on the RK3566 box, a reader that stops early, such as `grep -m1`, kills the vendor audio service, and the system's sound restarts.

Run `gradle -p box/android :app:testDebugUnitTest` to check the IMU axis mapping, the QR encoder (each test code is read back through Reed-Solomon syndromes), the panel state rules and how the audio output follows the route and focus on the JVM.
