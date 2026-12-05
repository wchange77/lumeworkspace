# `rtc/` Benchmarks & Acceptance

Host runs measure transport, decode orchestration and frame handoff. The Linux harness uses real worker processes and IPC with a null decoder. The Android tests drive the real ingress and MediaCodec backend against a fake NDK.

## v0.2 transport and scheduler

Measured on x86-64 Linux 6.8 with GCC 13.3. The loopback transport lab used a Debug build. The scheduler soak used RelWithDebInfo with ASan, UBSan and leak detection.

### UDP impairment lab

`test_network_lab` sends seeded packet drops at 0%, 5% and 10% configured rates over real UDP loopback. It sends 2,250-byte AUs in fragments of at most 900 payload bytes, reverses fragment order and injects duplicates. It also sends a complete AU about 2 ms ahead of its predecessor and verifies both appear in order. A missing predecessor expires without further socket traffic.

Each rate runs 8 loss episodes, including two 200 ms media blackouts. Recovery runs from the first missing AU, or the end of the blackout, to a valid decoded frame. The sender responds to feedback with a modeled 2 ms key-frame turnaround. The 0% profile drops its first repair AU to exercise the retry. Values are nearest-rank percentiles. With 8 samples, p95 and p99 both select the largest sample.

| Configured packet loss | Sampled random drops | Recovery p50 / p95 / p99 | Worst blackout recovery |
| :--- | :---: | :---: | :---: |
| 0% | 0 / 58 | 28.72 / 60.75 / 60.75 ms | 60.75 ms |
| 5% | 5 / 67 | 28.77 / 59.90 / 59.90 ms | 59.90 ms |
| 10% | 6 / 101 | 28.96 / 126.56 / 126.56 ms | 60.62 ms |

All 24 episodes recovered inside 150 ms with zero corrupt frames. These are fixed-seed transport and decoder simulations. The recovery bound depends on delivery of a repair key frame within the retry budget.

### Six-tile soak

`test_tile_scheduler 180` drove one 1080p focus source at 60 fps and five 720p peripheral sources at 15 fps through the native transport adapter. Four sources lost an AU together, then four peripheral tiles hid and woke together, once per second. Fake decode took 2 ms and feedback to the next key frame took 10 ms of modeled sender/network time. The host sampled the frame pool every 0.5 ms.

| Measurement | Samples | p50 / p95 / p99 | Max |
| :--- | ---: | :---: | ---: |
| Focus AU to consume, first steady second | 58 | 2.30 / 2.40 / 2.44 ms | 2.49 ms |
| Focus AU to consume, with storms | 10,325 | 2.28 / 2.38 / 2.63 ms | 21.25 ms |
| Gap or wake to first valid decoded frame | 1,432 | 23.23 / 38.64 / 39.47 ms | 40.40 ms |

The run showed 22,437 frames. The closest pair of 1,438 feedback callbacks was 6.006 ms apart. Hidden tiles made zero codec input or output calls during the dormant checks. Teardown saw zero corrupt frames, zero live codecs, readers, images or hardware buffers, and matched hardware-buffer acquire/release counts. ASan, LeakSanitizer and UBSan reported zero errors. Two earlier 180-second runs during tuning had focus storm p99 of 2.63–2.69 ms and maximum recovery of 40.80–41.31 ms.

### Reproduce

From the repository root, with a C compiler, a C++17 compiler and JDK headers available:

```sh
cmake -S rtc -B build/rtc-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DLUME_RTC_WITH_RKMPP=OFF -DLUME_RTC_ENABLE_SANITIZERS=ON
cmake --build build/rtc-asan
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  ctest --test-dir build/rtc-asan --output-on-failure
build/rtc-asan/test_network_lab
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  build/rtc-asan/test_tile_scheduler 180

cmake -S rtc -B build/rtc-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLUME_RTC_WITH_RKMPP=OFF \
  -DCMAKE_C_FLAGS="-fsanitize=thread -fno-omit-frame-pointer" \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer"
cmake --build build/rtc-tsan
TSAN_OPTIONS=halt_on_error=1 ctest --test-dir build/rtc-tsan --output-on-failure
```

If a Linux sanitizer runtime reports an address-space mapping conflict, retry the affected command with `setarch "$(uname -m)" -R`. All 14 CTest targets passed with ASan/UBSan and with TSan, including the strict C11/C++17 header build. The deterministic corpora exercised 4,000 Annex-B splits, 65,536 header inputs, 2,048 receiver datagrams and 16,384 generated JNI handle values. MediaCodec fault injection covered flush, failed configure, reopen, exhausted recovery and renderer leases held across reset. The public audit passed. An API 28 arm64 build with NDK r26 linked only the five allowed Android system libraries.

Device glass-to-glass latency remains pending. Baseline RK3566 decode results (measured on `v0.2.0` hardware bring-up / `v0.3.0` PR #32 and PR #58, prior to `#87` auto-codec and `#98` Wave 2.5 changes) are below.

## Acceptance gates

| Gate (target RK3566) | Target | Status | Evidence |
| :--- | :--- | :--- | :--- |
| Focus decode + handoff | ≤ 10 ms | **Fails on RK3566 (`v0.2.0` bring-up baseline)**: p50 13.8 / p99 24.7 ms (H.264), 13.5 / 23.9 ms (H.265). The RK OMX decoder rejects `low-latency` | RK3566 baseline results below |
| Focus glass-to-glass (LAN, 1080p60) | ≤ 35 ms | **pending**: needs sender + renderer + camera rig | budget in ADR-001 A3 |
| 1 focus 1080p60 + 3 peripheral 720p15, ≥ 30 min | stable | RK3566 (`v0.2.0` bring-up baseline): 30 min passes, 0 decode errors, full frame rate on every tile, RSS 74760 → 75100 KB; re-measurement on current integration branch pending | RK3566 baseline results below |
| 0 software-decode fallback | 0 | Android: AOSP software codecs refused at open (`-ENODEV`). Linux: structural (no software decoder in the worker); `--gates` requires `rkmpp` | ADR-001 Android path, A1 |
| No OOM / frame-pool leak | 0 | Host: 0 outstanding frames, 0 fd delta, flat worker RSS | invariant checks below |
| 0 video while hidden | 0 | Host: 0 AUs reached a worker while its tile was hidden (Linux); 0 AUs decoded and 0 buffers held while hidden, even with the sender still sending (Android) | `hidden_zero_video`; `test_mediacodec_ingress` |
| hidden → valid frame | ≤ 150 ms | RK3566 H.264 (idle, `v0.2.0` bring-up baseline): avg 98 / max 114 ms (0 of 29; passes). RK3566 H.265 cold reopen: avg 186 / max 214 ms idle, 270 / 314 ms loaded (29 of 29; fails). RK3566 H.265 short-grace warm (`v0.3.0` + PR #58, ≤ 3 s hide, 1 warm slot): 1-tile p50 18.3 / max 35.8 ms (0 of 29), 4-tile focus p50 29.2 / max 42.2 ms (0 of 29); cold reopen after grace expiry or multi-tile reclaim still > 150 ms. Decode-ready only (excludes network/Vulkan/display M2P). Host: Linux max 66.7 ms, Android fake-NDK max 36.8 ms | RK3566 baseline results below; `resume` scenario; `test_mediacodec_ingress` |

## Checks enforced on every run (CI included)

`tests/test_ipc.c` covers the IPC edge cases directly: a 0-byte message carrying an fd is rejected and the fd closed; duplicate and backwards `seq` are rejected by the worker and by the bridge; a RELEASE that hit EAGAIN on the renderer thread is delivered once the worker reads again, with no new frame needed to wake the bridge; and `destroy` flushes releases queued after `stop`. Each case was checked to fail when its fix is reverted.

The self-test checks:

`worker_backend`, `worker_exit_clean`, `no_leak_worker` (0 frames outstanding after drain), `no_leak_bridge`, `no_leak_fds` (harness fd count unchanged), `pool_bound` (≤ 3 in flight), `hidden_zero_video`, `frames_flow`, `resume_recovers` (every resume shows a frame), `release_protocol` (0 lost releases, 0 invalid frames), `fragment_reassembly` (synthetic IDRs are ~180 KB, so every CI run reassembles AUs from several 128 KB fragments; 0 malformed), `zero_copy_identity` (each displayed buffer carries its own `frame_seq`; null backend), and `loss_recovers` (every simulated network loss gates to an IDR and decoding resumes).

`--gates` (meant for the box) also enforces `hw_decode_only`, `decode_errors == 0`, `focus_ready_p99 ≤ 10 ms`, `focus_delivery ≥ 99%`, `resume_latency ≤ 150 ms` and `worker_rss_stable`.

## Host results (2026-12-02, rerun on the review-fix commit)

Host: x86_64 desktop (i9-12900KF, 24 threads), Linux 6.8, gcc 13.3, Release build, null backend. Streams come from `tools/gen-test-streams.sh` (x264/x265, no B-frames, zero-latency, IDR every 2 s).

| Scenario | Tiles | AUs sent → shown (focus) | Superseded (focus) | `ready` p50 / p99 / max | Resume n / max | Workers CPU / RSS (start → end) | Checks |
| :--- | :--- | :--- | :---: | :---: | :---: | :---: | :--- |
| `focus`, H.264 1080p60, 60 s | 1 | 3602 → 3601 | 0 | 0.05 / 0.14 / 1.15 ms | — | 0.2% of one core / 1752 → 1752 KB | all pass |
| `resume`, IDR delay 0, 60 s | focus + 1 cycling (1.5 s / 1.5 s) | 3602 → 3601 | 0 | 0.05 / 0.20 / 1.11 ms | 19 / 16.7 ms | 0.3% / 3500 → 3500 KB | all pass |
| `resume`, IDR delay 40 ms + 8 ms simulated decode, 60 s | focus + 1 cycling | 3602 → 3550 | 51 ¹ | 8.11 / 8.37 / 9.81 ms | 19 / 66.7 ms | 0.4% / 3504 → 3508 KB | all pass |
| `soak`, H.265 1080p60 + 3× 720p15 (1 cycling 5 s / 5 s), 180 s | 4 | 10802 → 10801 | 0 | 0.07 / 0.84 / 4.04 ms ³ | 17 / 17.9 ms | 0.6% / 7372 → 7372 KB | all invariants pass ² |
| `focus` + simulated loss (1 AU in 40 dropped, IDR delay 20 ms), synthetic H.264, 4 s | 1 | 236 sent, 17 gated, 219 shown | 0 | 0.08 / 0.51 / 1.50 ms | — | — | `loss_recovers`, `fragment_reassembly` (6 AUs > 128 KB) pass |
| `ci` (CTest), synthetic H.264, 4 s | 4 (1 cycling 0.6 s / 0.4 s) | 242 → 241 | 0 | 0.06 / 0.15 / 0.27 ms | 3 / 16.7 ms | — | all pass, incl. `zero_copy_identity` and `fragment_reassembly` (20 AUs > 128 KB) |

¹ The simulated 8 ms decode is almost exactly the half-period offset between source and vsync, so arrivals straddle the vsync edge. This is an artifact of the harness, not of the pipeline.
² Run with `--gates`. The only failing gate is `hw_decode_only`, which is expected with the null backend.
³ The host is shared, and it was busier during this run than during the previous one (CPU max 83% vs 44%); a second 180 s run at load average ~11 gave p99 2.4 ms. To separate load from code, 60 s soaks of the pre-review and post-review commits were run alternately, two rounds each, under the same conditions. Focus `ready` p99 was 0.17 / 0.32 ms before the fixes and 0.19 / 0.27 ms after, so the review fixes add no measurable overhead.

The harness itself stays flat over the whole run (Release build: 16224 → 16232 KB RSS during the soak). An earlier ASan build showed RSS growth; that came from ASan's free-memory quarantine (the per-second `/proc` sampling allocates), not from a leak.

Notes:
- `ready` is pool submit time minus AU arrival time: AU IPC, worker, frame IPC with the fd passed, bridge validation and pool submit. With the null decoder this is pure pipeline overhead. On the box, RKMPP decode time adds to it.
- `display` includes waiting for the next vsync, so it is quantized to 16.7 ms and depends on phase. It is not a pipeline metric.
- The self-test does not measure CPU fallback on the host, because there is no decoder to fall back from.

Sanitizer runs (same scenarios, Linux): ASan + UBSan and TSan both report 0 issues. The TSan build needs `setarch -R` on kernels with high mmap ASLR entropy.

## Android path on the host (2026-12-02)

`test_mediacodec_ingress`, Release, Linux x86_64 (i9-12900KF), 3 runs. Each run feeds the real `lume_decode_ingress` + `backend_mediacodec.c` through the fake NDK:
- **Timing:** source every 4 ms, renderer every 8 ms (so the pool supersedes), 3 ms simulated decode, 30 ms simulated IDR delay.
- **Events:** one network loss, three injected decoder faults (lost input, output error, unusable image) and three hidden → visible cycles. The sender keeps sending while the tile is hidden.

| Metric | Result |
| :--- | :--- |
| Frames into the pool / shown by the renderer | 429–431 / 211–213 (the rest superseded) |
| `ready` p50 / p99 / max | 3.07 / 3.59–3.77 / 3.78–5.10 ms (3 ms of it simulated decode) |
| hidden → first frame in the pool | 36.5–36.8 ms max over 3 resumes (30 ms of it simulated IDR delay) |
| IDR requests | 8 per run: start 1, gap 1, decoder errors 3, resumes 3 |
| AUs refused while hidden / decoded while hidden | 196–199 / 0 |
| Buffers held while hidden | 0 AHardwareBuffers, 0 images |
| Corrupt or pre-resume frames shown | 0 (the fake decoder produced 0 corrupt frames: every broken reference was gated out) |
| AHardwareBuffer acquire / release calls | equal; 0 alive after teardown; reader never above 4 images |

Focused regression tests in the same binary (PR #8 review):
- **Teardown race:** `destroy()` returns `-EBUSY` while a slow release is still running, and succeeds after it.
- **Rapid toggle:** a focus → hidden → focus toggle aimed between the visibility check and the pool submit leaves no pre-hidden frame in the pool.
- **Resume counting:** a resume whose first frame meets a full pool is not counted until a frame is accepted.
- **Codec stuck in error.** The current recovery test verifies one flush and two reopen attempts, followed by `-EIO` and a parked output thread. A hide and wake reactivates the tile.
- **Opaque buffers:** frames that report stride 0 flow with stride = width.
- **Size change:** 720p → 1080p switches without a codec error.
- **Saturated release (PR #8 P2):** the renderer holds all 3 frames and releases one on its own thread while the decoder keeps producing. 0 decode errors and 0 IDR requests. With the old release order there is 1 spurious decode error, 1 IDR request and a lost frame.

### Bring-up receiver (`test_au_receiver`, plus a manual run)

`test_au_receiver` uses real loopback sockets on macOS and Linux, under ASan/UBSan and under TSan:
- **UDP reassembly:** reordered fragments, a duplicate fragment, a lost fragment, and an AU that arrives after a newer one.
- **Rejections:** an oversize datagram, an oversize AU, malformed packets, and packets for another tile or codec.
- **TCP:** message framing; a connection is closed on an oversize or malformed header.
- **Sender restart:** a new `stream_id` continues after a deliberate gap.
- **Key-frame requests:** each one reaches the sender, including the one made before any sender connected.
- **Full path:** UDP → `LumeRtcTile` → ingress → fake MediaCodec delivers 20 AUs and 12 frames, with 0 corrupt frames and 0 decode work while hidden. The start, gap and resume key-frame requests all reach the sender.
- **Sequencing:** sender `seq` jumps to 2^55 and to `UINT64_MAX` are delivered as small, dense numbers, and the wrap to 0 is dropped as late. A stray stream from another socket neither mutes the live one nor receives its key-frame requests. A restarted sender takes over after the old stream goes quiet.
- **Teardown race (PR #16 P0-1).** A test latch holds a renderer release inside the backend. `lume_rtc_tile_destroy` returns `-EBUSY` and succeeds after the latch is released.

`test_rtc_jni` uses a fake `JNIEnv` with a JDK's `<jni.h>`. It checks:
- forged, stale and destroyed handles get `-EINVAL`;
- `nativeDestroy` gets `-EBUSY` while a release or a push on the tile is in flight;
- a thread calling `nativeGetStats` in a loop while the tile is destroyed sees only results, `-EBUSY` or `-EINVAL`, and ASan finds no use of freed memory;
- the table refuses a 17th tile;
- negative `seq` and timestamps are refused, and every `FindClass` reference is deleted.

Manual run on macOS loopback: `tools/gen-test-streams.sh` 1080p60 output sent through `lume-au-send` → receiver.

| Stream | Transport | AUs received / sent | Packets | Incomplete / late / rejected | Key-frame request |
| :--- | :--- | :---: | :---: | :---: | :--- |
| H.264, ≈8.6 Mbps | UDP | 180 / 180 (×4 runs, the last after the PR #16 fixes) | 2788–2790 | 0 / 0 / 0 | sent once; the sender jumped to the next IRAP |
| H.265, ≈19 Mbps | UDP | 240 / 240 | 8186 | 0 / 0 / 0 | same |
| H.264 / H.265 | TCP | 240 / 240 each | 240 | 0 / 0 / 0 | same |

## RK3566 results (2026-12-03, Android 11 — `v0.2.0` hardware bring-up baseline)

> **Baseline provenance:** Measured on the `v0.2.0` hardware bring-up branch (`test/rk3566-bringup`, commits `fc01466` / `5e08420`; hardened and merged in PR #32 / `v0.3.0`). Kept as real-device baseline data — subsequent `rtc/` additions (`#87` auto H.264/H.265 codec detection and `#98` Unix `SOCK_SEQPACKET`+memfd transport, 1-GOP fast catch-up, pixel/sec budget scheduler, dual-fence reclaim) have **not** yet been re-measured on the RK3566 board.

Board: RK3566 (`rk356x`), Android 11 (API 30), kernel 4.19, 4 GB, connected over adb USB. Decoders: `OMX.rk.video_decoder.avc` / `.hevc` (hardware; no software fallback seen). Build: NDK r29, API 28, Release. Streams: `tools/gen-test-streams.sh` 30 s (closed GOP).

Harness: `tools/lume_rtc_devbench.c` (`lume-rtc-devbench` target, Android only). One feeder thread per tile pushes AUs from a file at the stream rate through `lume_rtc_tile_push_au` with a local `CLOCK_MONOTONIC` capture time; one thread consumes the newest frame of each tile every 1 ms and releases it right away. `ready` = pool submit − push; `push→consume` adds the consume poll. No network, no Vulkan import, no display.

```sh
cmake -S rtc -B build-android -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake \
      -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 -DCMAKE_BUILD_TYPE=Release
cmake --build build-android --target lume-rtc-devbench
adb push build-android/lume-rtc-devbench build-android/liblume_rtc.so streams/* /data/local/tmp/lume/
adb shell 'cd /data/local/tmp/lume && LD_LIBRARY_PATH=. ./lume-rtc-devbench \
    --focus focus_1080p60.h264 --periph periph_720p15.h264 --tiles 4 --seconds 1800'
```

| Scenario | Tiles | Focus fps | Focus `ready` p50 / p99 / max | Decode errors | Resume avg / max (over 150 ms) | RSS start → end |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: |
| focus H.264, 30 s | 1 | 59.97 | 13.80 / 24.72 / 29.81 ms | 0 | — | 67448 → 67828 KB |
| focus H.265, 30 s | 1 | 59.93 | 13.51 / 23.92 / 101.89 ms ¹ | 0 | — | 100416 → 101204 KB |
| 1 focus + 3 periph H.264, 30 s | 4 | 59.97 (periph 14.99) | 12.71 / 23.17 / 36.40 ms | 0 | — | 74876 → 75484 KB |
| 1 focus + 5 periph H.265, 30 s | 6 | 59.78 (periph 15.00) | 12.29 / 24.18 / 130.42 ms ¹ | 0 | — | 113240 → 115188 KB |
| resume H.264, hide/show every 1 s, 60 s | 1 | — | 13.98 / 34.38 / 94.61 ms | 0 | 98.1 / 114.0 ms (0 of 29) | 67668 → 67968 KB |
| resume H.265, hide/show every 1 s, 60 s | 1 | — | 14.43 / 100.00 / 177.80 ms | 1 | 185.5 / 213.5 ms (29 of 29) | 99860 → 100416 KB |
| soak 1 focus + 3 periph H.264, 30 min | 4 | 59.98 (periph 15.00) | 12.95 / 22.96 / 39.06 ms | 0 | — | 74760 → 75100 KB, thermal ≤ 43 °C |
| 1 focus + 3 periph, consumer at 60 Hz, 30 s | 4 | 47.22 ² | 13.08 / 23.53 / 31.88 ms | 0 | — | 74776 → 75252 KB |

¹ The H.265 first frame after (re)start takes ~100–130 ms; steady state matches H.264.
² With a 60 Hz consumer not locked to the source, decode jitter (p50 13 → p99 24 ms) makes about a fifth of focus frames supersede each other before they are consumed.

Findings:
- The RK OMX decoders reject the `low-latency` key and ACodec then fails configure; `backend_mediacodec.c` retries once without it. Without low-latency mode the decoder holds about one frame, so `ready` misses the 10 ms gate.
- Codec reopen (create + configure + start) takes 68–94 ms, and the first H.265 frame after a cold start adds ~100–130 ms on `OMX.rk.video_decoder.hevc`. H.264 stays inside 150 ms on an idle board; cold H.265 reopen does not.
- Right after start or flush the decoder takes 7–12 ms to hand out the first input buffer and stalls 25–50 ms around the 8th. The 4 ms input timeout dropped the IRAP and cost another key-frame round trip, so input waits up to 50 ms during the first 32 AUs.

### RK3566 HEVC short-grace warm retention A/B (2026-12-03, NDK r28 — `v0.3.0` + PR #58 baseline)

> **Baseline provenance:** Measured on `v0.3.0` + PR #58 (`9aef85c`), prior to `#87` and `#98`.

Same RK3566 Android 11 (API 30) board, same closed-GOP 30 s bitstreams, and the same `lume-rtc-devbench` binary built with NDK r28 (`arm64-v8a`, API 28, Release), swapping only `liblume_rtc.so` between baseline (immediate destroy on hide) and short-grace warm retention (flushed via `AMediaCodec_flush` + `AImageReader` drained on hide, at most 1 warm hidden HEVC slot process-wide, 3 s grace timer, immediate reclamation when another tile activates or a second HEVC tile hides; H.264 unchanged).

Scope boundary: `resume` measures local decode-ready latency (`lume_rtc_tile_set_visibility(..., FOCUS)` to first valid post-resume decoded frame accepted into the `LumeFramePool`, with 0 bps pushed while hidden and an immediate IDR request on wake). It excludes network RTT, remote encoder IDR turnaround, Vulkan import, and display scanout (not glass-to-glass M2P).

Board condition during this A/B session: concurrent Android foreground/compositor load (load average 2.8–5.3 on 4 cores, thermal ~55 °C), which shifted cold-reopen latencies upward for both H.264 and H.265 relative to the earlier idle-board run above; all A/B pairs ran back-to-back under the same load.

| Scenario (RK3566 Android 11) | Lib | Cycles | Resume p50 / p95 / max / avg | Over 150 ms | Focus `ready` p50 / p99 | Decode errors | Stale frames | Process RSS start → end (max) |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| H.265 1 tile, hide/show 1 s, 60 s | baseline | 29 | 274.3 / 308.9 / 313.8 / 270.1 ms | 29 / 29 | 14.12 / 100.00 ms | 1 | 0 | 100344 → 100660 (100792) KB |
| H.265 1 tile, hide/show 1 s, 60 s | warm (3 s) | 29 | 18.3 / 25.1 / 35.8 / 18.9 ms | 0 / 29 | 12.68 / 28.09 ms | 0 | 0 | 100372 → 101184 (101196) KB |
| H.265 4 tiles (1 focus cycling 1 s + 3 periph), 60 s | baseline | 29 | 306.3 / 404.1 / 432.5 / 322.1 ms | 29 / 29 | 14.95 / 100.00 ms | 14 ¹ | 0 | 112660 → 113100 (113392) KB |
| H.265 4 tiles (1 focus cycling 1 s + 3 periph), 60 s | warm (3 s) | 29 | 29.2 / 42.0 / 42.2 / 27.1 ms | 0 / 29 | 14.03 / 26.22 ms | 1 ² | 0 | 112700 → 114024 (114024) KB |
| H.264 1 tile control, hide/show 1 s, 60 s | baseline | 29 | 146.1 / 162.3 / 170.8 / 145.7 ms | 7 / 29 | 13.79 / 40.75 ms | 0 | 0 | 67488 → 67748 (67868) KB |
| H.264 1 tile control, hide/show 1 s, 60 s | warm (3 s) | 29 | 143.0 / 161.1 / 168.3 / 146.1 ms | 10 / 29 | 13.81 / 40.97 ms | 0 | 0 | 67424 → 67688 (67784) KB |
| H.265 1 tile grace expiry, hide/show 4 s, 40 s | warm (3 s) | 4 | 272.4 / 345.3 / 345.3 / 290.4 ms | 4 / 4 | 12.90 / 100.00 ms | 2 ¹ | 0 | 100792 → 101024 (101588) KB |
| H.265 2 tiles pressure swap (`--swap-tiles` 1 s), 30 s | warm (3 s) | 14 / 15 | T0: 329.2 / 358.6 / 358.6 / 329.3 ms; T1: 210.6 / 273.3 / 273.3 / 228.0 ms | 14 / 14, 15 / 15 | T0: 14.57 / 100.00 ms | 2 / 0 ¹ | 0 | 111740 → 112164 (112164) KB |

¹ Under heavy background load, cold `OMX.rk.video_decoder.hevc` start occasionally exceeds the 50 ms warm-up input timeout (`decoder_rejected`), triggering an extra IDR retry; warm resumes after `AMediaCodec_flush` saw 0 errors across all 29 cycles.
² In the 4-tile warm run, focus T0 had 1 initial cold-start `decoder_rejected` and peripheral T3 had 1 initial cold-start `decoder_rejected` (T1/T2: 0); peripheral tiles also improved from 14.46–14.50 fps (baseline) to 14.97–14.98 fps because T0 no longer blocked the control loop on repeated cold codec opens.

Reclamation checks on RK3566 (`media.codec` service `VmRSS`, idle baseline 17.0–17.4 MB):
- **Grace expiry (`--hide-every-ms 4000`):** `media.codec` `VmRSS` held at 19.1–19.6 MB during the first 2 s of each hide, then dropped to 17.3–17.4 MB at the 3 s mark (with `devbench` RSS dropping ~400–460 KB), and the subsequent wake at 4 s took a cold reopen.
- **Multi-tile pressure (`--tiles 2 --swap-tiles --hide-every-ms 1000`):** waking the alternate tile immediately reclaimed the hidden tile's warm slot before opening its own decoder; `media.codec` `VmRSS` stayed within 17.4–19.4 MB (single-decoder footprint) for the entire run, with 0 stale frames.
- **Codec guidance on RK3566:** short hides (≤ 3 s) of the active HEVC tile now recover decode-ready in 18–42 ms (well inside 150 ms) with 0 bps while hidden, 0 stale frames, and no extra concurrent decoder slots. Cold HEVC opens (> 3 s hide or after another tile claims a slot) still exceed 150 ms on `OMX.rk.video_decoder.hevc`, so H.264 remains the safer default on RK3566 when workloads perform frequent cold multi-tile switches.

The Linux + MPP procedure (`tools/box-bench.sh`) still applies to RK356x boards that run Linux; it was not run.

```sh
tools/gen-test-streams.sh streams 30
cmake -S . -B build -DLUME_RTC_WITH_RKMPP=ON -DCMAKE_BUILD_TYPE=Release && cmake --build build
tools/box-bench.sh build streams results 30
```

`box-bench.sh` runs `focus` (H.264 and H.265, 120 s each), `resume` with IDR delay 0 and 40 ms (120 s each) and a 30 min `soak`, all with `--gates`. It also records the Vulkan capabilities that decide the A2 import path. Copy only the summary numbers here; raw results stay on the box.

| Scenario | decode p50/p99 | ready p50/p99 | resume max | CPU avg/max | workers CPU | temp max | RSS start → end | pass |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| focus h264 | | | — | | | | | |
| focus h265 | | | — | | | | | |
| resume (0 ms) | | | | | | | | |
| resume (40 ms) | | | | | | | | |
| soak 30 min | | | | | | | | |
