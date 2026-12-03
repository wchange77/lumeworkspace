# `rtc/` — Real-Time Media Transport & ARM64 Hardware Decode

Tracks upstream [MiniRTC](https://github.com/kunkundi/minirtc) (`LGPL-3.0-only`). Provides the `FrameIngress` boundary (Contract 1, v0.1) and the zero-copy hardware decode path for the ARM64 box in LumeWorkspace (`GPL-3.0-only`).

Android box (primary): in-process decode ingress, hardware codec via the public NDK, packaged as `liblume_rtc.so` ([android/](android/README.md))

```
Video transport ── Annex-B AU ──▶ LumeRtcTile ──▶ AMediaCodec ──▶ AHardwareBuffer
                ◀── key request ──    │ scheduler / QoS                   │
                  renderer ◀───── FrameIngress pool (≤3) ◀───────────────┘
```

Linux RK356x boards (optional): isolated RKMPP worker process per tile

```
MiniRTC (export shim) ──AU channel──▶ lume-decode-worker (1 per tile, RKMPP, lume_tile_qos)
                      ◀─IDR request─        │ frame channel: 1 DMA-BUF fd per frame
                                            ▼
                         renderer: ingress bridge ─▶ FrameIngress pool (≤3) ─▶ Vulkan
```

## Documents

- [ADR-001](ADR-001-rkmpp-zerocopy-pipeline.md): the Android path (MediaCodec → AHardwareBuffer), A1 (isolated decode worker, Linux), A2 (DMA-BUF → Vulkan, bounded pools, Linux), A3 (QoS tiers, IDR and jitter policy, ≤150 ms recovery, both paths).
- [BENCHMARKS.md](BENCHMARKS.md): measured numbers, and the on-box procedure.
- [../docs/CONTRACTS.md](../docs/CONTRACTS.md): frozen contracts.

## Layout

| Path | What |
| :--- | :--- |
| `include/lume_frame_ingress.h`, `src/frame_pool.c` | Contract 1 ABI + bounded per-tile pool (portable) |
| `include/lume_tile_qos.h`, `src/tile_qos.c` | Per-tile QoS controller: Contract 3 visibility → pool pause/resume, IDR gate and retries, resume latency (portable) |
| `include/lume_video_transport.h` | Transport adapter for AU delivery, visibility and key-frame feedback |
| `include/lume_tile_scheduler.h` | Android native admission and shared key-frame pacing for up to six tiles |
| `include/lume_decode_ingress.h`, `src/decode_ingress.c`, `src/backend_mediacodec.c` | Android: AUs in, `AHARDWAREBUFFER` frames into the pool; AMediaCodec + AImageReader backend (NDK, API 28+) |
| `include/lume_rtc_android.h`, `src/rtc_android.c`, `src/lume_rtc_jni.c`, `android/` | Android: `liblume_rtc.so`, one tile = pool + ingress + optional receiver; C ABI for the renderer, JNI (`LumeRtc.java`) for the app |
| `include/lume_au_receiver.h`, `src/au_receiver.c`, `tools/lume_au_send.c` | LAU1 bring-up transport (UDP/TCP): AU reassembly into `push_au`, key-frame requests back to the sender; file sender (portable) |
| `include/lume_rtc_wire.h`, `src/wire.c` | Local IPC protocol v1 between RTC, worker and renderer (Linux) |
| `include/lume_ingress_bridge.h`, `src/ingress_bridge.c` | Renderer side: worker frames → pool; `release_cb` → worker |
| `src/decode_worker.c`, `src/backend_rkmpp.c`, `src/backend_null.c` | Linux `lume-decode-worker`: `rkmpp` backend (`null` is for tests only) |
| `src/annexb.c` | H.264/H.265 access-unit splitter and IRAP detection |
| `tests/` | Unit tests (pool, Annex-B, QoS, IPC edge cases), the Android path on a fake NDK (`test_mediacodec_ingress.c`, `fake_ndk/`), the receiver and tile over loopback sockets (`test_au_receiver.c`), the JNI layer with a fake `JNIEnv` (`test_rtc_jni.c`, needs a JDK's headers) and `lume-rtc-selftest` (offline end-to-end harness and benchmark, Linux) |
| `tools/gen-test-streams.sh`, `tools/box-bench.sh` | Synthetic test bitstreams; on-box acceptance run |

## Build & test

```sh
cmake -S . -B build -DLUME_RTC_ENABLE_SANITIZERS=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

On macOS this builds and tests the portable parts (pool, Annex-B, QoS) and the Android path against the fake NDK. On Linux it also builds the worker, the bridge, the IPC unit tests and the self-test. The self-test runs four tiles through real worker processes with the null backend. Its checks are listed in [BENCHMARKS.md](BENCHMARKS.md).

The host Android tests include a seeded UDP impairment lab, parser and JNI corpora, and a six-tile soak. Run `build/test_tile_scheduler 180` for the extended soak. The benchmark report describes the sanitizer builds and gate results. [BENCHMARKS.md](BENCHMARKS.md)

For the Android box, cross-compile with the NDK (API 28+). This builds `liblume_rtc.so`, which links only `libmediandk`, `libnativewindow` and libc; the commands and the Java side are in [android/README.md](android/README.md):

```sh
cmake -S . -B build-android -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake \
      -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 -DCMAKE_BUILD_TYPE=Release
cmake --build build-android
```

On Linux boards, the RKMPP backend is enabled automatically when `rockchip/rk_mpi.h` and `librockchip_mpp.so` are present. Pass `-DLUME_RTC_WITH_RKMPP=ON` to make a missing MPP a configure error. Only the shared library is ever linked.

## On-box acceptance run (Linux RKMPP boards)

The RK3566 box runs Android; for its path (`liblume_rtc.so` fed by `lume-au-send`), see [android/README.md](android/README.md). The procedure below is for boards that run Linux with MPP.

```sh
tools/gen-test-streams.sh streams 30          # any machine with ffmpeg (libx264/libx265)
cmake -S . -B build -DLUME_RTC_WITH_RKMPP=ON -DCMAKE_BUILD_TYPE=Release && cmake --build build
tools/box-bench.sh build streams results 30   # focus, resume, 30 min soak, Vulkan caps
```
