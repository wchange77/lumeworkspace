# `rtc/` Benchmarks & Acceptance

The status of each acceptance gate from the `rtc/` assignment, with what has been measured so far. Host numbers measure the overhead the architecture adds, not RK3566 decode time. They come from two harnesses:
- **Linux worker path:** `lume-rtc-selftest` with the **null** backend (real worker processes, real IPC, real pools, no hardware decoder).
- **Android path:** `test_mediacodec_ingress` (the real ingress and MediaCodec backend on a fake NDK with simulated decode time).

RK3566 numbers are pending until they have been measured on the box, which runs Android.

## Acceptance gates

| Gate (target RK3566) | Target | Status | Evidence |
| :--- | :--- | :--- | :--- |
| Focus decode + handoff | ≤ 10 ms | Host pipeline overhead p99 0.14 ms (max 1.15 ms); RK3566 **pending** | `focus` scenario (`ready` = pool submit − AU arrival) |
| Focus glass-to-glass (LAN, 1080p60) | ≤ 35 ms | **pending**: needs sender + renderer + camera rig | budget in ADR-001 A3 |
| 1 focus 1080p60 + 3 peripheral 720p15, ≥ 30 min | stable | Host 3 min soak passes all invariants; RK3566 30 min **pending** | `soak` scenario |
| 0 software-decode fallback | 0 | Android: AOSP software codecs refused at open (`-ENODEV`). Linux: structural (no software decoder in the worker); `--gates` requires `rkmpp` | ADR-001 Android path, A1 |
| No OOM / frame-pool leak | 0 | Host: 0 outstanding frames, 0 fd delta, flat worker RSS | invariant checks below |
| 0 video while hidden | 0 | Host: 0 AUs reached a worker while its tile was hidden (Linux); 0 AUs decoded and 0 buffers held while hidden, even with the sender still sending (Android) | `hidden_zero_video`; `test_mediacodec_ingress` |
| hidden → valid frame | ≤ 150 ms | Linux host max 66.7 ms over 19 cycles with 40 ms simulated IDR delay + 8 ms simulated decode (16.7 ms with no delay). Android host max 36.8 ms with 30 ms simulated IDR delay + 3 ms simulated decode | `resume` scenario; `test_mediacodec_ingress` |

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
- **Codec stuck in error:** 32–39 `dequeueOutputBuffer` calls in 200 ms with the back-off (3,735 without it, in an ASan build), and at most 4 IDR requests.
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
- **Teardown race (PR #16 P0-1):** while a renderer release is held 150 ms inside the backend, `lume_rtc_tile_destroy` keeps returning `-EBUSY`. It succeeds once the release is done, with no leak.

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

## RK3566 results

**Pending.** The box runs Android ARM64. Measuring the Android path on it needs adb access and an app (or test runner) that loads `liblume_rtc.so`, fed by `lume-au-send` ([android/README.md](android/README.md)). The procedure below applies to RK356x boards that run Linux with MPP:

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
