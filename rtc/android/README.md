# `rtc/android/`: `liblume_rtc.so` for the Android box

`liblume_rtc.so` decodes a tile in hardware (ADR-001 revision 6). One `LumeRtcTile` combines three things:
- a Contract 1 frame pool (≤3 frames);
- the AMediaCodec → AHardwareBuffer decode ingress;
- optionally, a video transport such as the LAU1 network receiver.

There are two ways in:

| Caller | API |
| :--- | :--- |
| Box renderer (native, same process) | C ABI: [`include/lume_rtc_android.h`](../include/lume_rtc_android.h), `lume_rtc_tile_*` |
| Java/Kotlin app shell | JNI: [`java/org/lumeworkspace/rtc/LumeRtc.java`](java/org/lumeworkspace/rtc/LumeRtc.java). Copy it into the app; the native side is [`src/lume_rtc_jni.c`](../src/lume_rtc_jni.c) |

The library uses public NDK APIs only. It exports the tile and scheduler C functions and 9 JNI entry points. Its system dependencies are `libmediandk`, `libnativewindow`, `libm`, `libdl` and `libc`. [Symbol map](liblume_rtc.map)

## Native multi-tile use

Create an optional scheduler and attach tiles before starting them. Use `lume_tile_scheduler_set_visibility` for checked tier changes. It returns `-ENOSPC` when the desired tier is full. Stop releases admission. Destroy the tiles before destroying the scheduler. [Scheduler API](../include/lume_tile_scheduler.h)

To supply a transport, call `lume_rtc_tile_create_with_transport` with `rx_transport` set to `LUME_AU_TRANSPORT_NONE`. The tile copies the callbacks and borrows their context until destroy. Pause delivery and upstream media when the visibility callback signals hidden. Keep the session available to send a fresh key frame on wake. [Transport API](../include/lume_video_transport.h)

Hidden tiles release their codec and park output. The renderer can release older frames through their original tokens. A visible tile asks for an IRAP after recoverable decoder errors. If recovery is exhausted, AU input returns `-EIO` until the tile is hidden and woken or recreated.

## Build (NDK r26 or newer, `arm64-v8a`, API 28)

From the repository root:

```sh
export ANDROID_NDK=/path/to/android-ndk        # r26+; checked with r28.2 and r29
cmake -S rtc -B build-android \
      -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake \
      -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 \
      -DCMAKE_BUILD_TYPE=Release -DLUME_RTC_BUILD_TESTS=OFF
cmake --build build-android --target lume_rtc_android lume-au-send
```

Outputs:
- `build-android/liblume_rtc.so`: for the app's `jniLibs/arm64-v8a/`, or use `add_subdirectory(rtc)` from the app's own CMake.
- `build-android/lume-au-send`: the bring-up sender, if you want to run it on the box itself.

NDK r28 and later align the library for 16 KB pages by default. With r26 or r27, add `-DCMAKE_SHARED_LINKER_FLAGS=-Wl,-z,max-page-size=16384` if the target uses 16 KB pages.

To check what the library links and exports:

```sh
$ANDROID_NDK/toolchains/llvm/prebuilt/*/bin/llvm-readelf -d build-android/liblume_rtc.so | grep NEEDED
$ANDROID_NDK/toolchains/llvm/prebuilt/*/bin/llvm-nm -D --defined-only build-android/liblume_rtc.so
```

## Use from Java

```java
long tile = LumeRtc.nativeCreate(/* tileId */ 0, LumeRtc.CODEC_H264, 1920, 1080, 0, 0,
        LumeRtc.VISIBILITY_FOCUS, LumeRtc.TRANSPORT_TCP, /* bind: loopback */ null, 5004);
int rc = LumeRtc.nativeStart(tile);              // -19 (ENODEV): no hardware decoder, no fallback
long[] f = new long[LumeRtc.FRAME_FIELDS];
if (LumeRtc.nativeConsumeLatest(tile, f) == 1) { // render thread
    // f[FRAME_AHARDWAREBUFFER] is an AHardwareBuffer* for the native renderer.
    // Once the GPU is done with it:
    LumeRtc.nativeReleaseFrame(tile, f[LumeRtc.FRAME_TOKEN]);
}
LumeRtc.nativeSetVisibility(tile, LumeRtc.VISIBILITY_HIDDEN); // Contract 3 tile.qos
LumeRtc.nativeStop(tile);
LumeRtc.nativeDestroy(tile);                     // -16 (EBUSY) while frames are still held
```

Handles are table slots plus a generation, not pointers. A stale, forged or destroyed handle gets -22 (EINVAL) and touches nothing. `nativeDestroy` returns -16 (EBUSY) while another call on that tile is in flight, or while the renderer still holds a frame: retry once they have finished. At most 16 tiles exist at once.

Threading:
- One control thread for create, start, visibility, stop and destroy.
- The render thread for consume and release.
- Without a receiver (`TRANSPORT_NONE`), AUs come in through `nativePushAu`, from one thread, as direct `ByteBuffer`s. Key-frame requests then show up as `STAT_IDR_REQUESTS` in `nativeGetStats`.

## Bring-up with a real stream

Bring-up uses the LAU1 receiver ([`include/lume_au_receiver.h`](../include/lume_au_receiver.h)), before MiniRTC is wired in. It has no authentication and no encryption. It binds to loopback unless you pass a bind address, so use it over `adb forward` or on a trusted LAN only.

```sh
rtc/tools/gen-test-streams.sh streams 30         # any machine with ffmpeg
cmake -S rtc -B build && cmake --build build --target lume-au-send
# The app on the box created its tile with TRANSPORT_TCP, port 5004 (see above).
adb forward tcp:5004 tcp:5004
build/lume-au-send --file streams/focus_1080p60.h264 --port 5004 --tcp
```

Notes:
- **UDP:** `adb forward` only carries TCP. For UDP, create the tile with `TRANSPORT_UDP` and bind address `"0.0.0.0"`, then run `lume-au-send --host <box-ip> --port 5004`.
- **Key frames:** the sender jumps to the next IRAP in the file whenever the box asks for a key frame. That happens at start, after a loss, and on hidden → visible.
- **Watching it.** Read the stats with `nativeGetStats`. For UDP, `STAT_READY_P99_US` includes any reorder wait as well as decode and handoff. Native callers can also read `lume_rtc_tile_get_pacing_stats`.
