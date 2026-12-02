# `rtc/` Benchmarks & Acceptance

The status of each acceptance gate from the `rtc/` assignment, with what has been measured so far. Host numbers come from `lume-rtc-selftest` using the **null** backend: real worker processes, real IPC and real pools, but no hardware decoder. They measure the overhead the architecture adds, not RK3566 decode time. RK3566 numbers are pending until `tools/box-bench.sh` has run on the box.

## Acceptance gates

| Gate (target RK3566) | Target | Status | Evidence |
| :--- | :--- | :--- | :--- |
| Focus decode + handoff | ≤ 10 ms | Host pipeline overhead p99 0.14 ms (max 1.15 ms); RK3566 **pending** | `focus` scenario (`ready` = pool submit − AU arrival) |
| Focus glass-to-glass (LAN, 1080p60) | ≤ 35 ms | **pending**: needs sender + renderer + camera rig | budget in ADR-001 A3 |
| 1 focus 1080p60 + 3 peripheral 720p15, ≥ 30 min | stable | Host 3 min soak passes all invariants; RK3566 30 min **pending** | `soak` scenario |
| 0 software-decode fallback | 0 | Structural (no software decoder in the worker); `--gates` requires `rkmpp` | ADR-001 A1 |
| No OOM / frame-pool leak | 0 | Host: 0 outstanding frames, 0 fd delta, flat worker RSS | invariant checks below |
| 0 video while hidden | 0 | Host: 0 AUs reached a worker while its tile was hidden | `hidden_zero_video` |
| hidden → valid frame | ≤ 150 ms | Host max 66.7 ms over 19 cycles with 40 ms simulated IDR delay + 8 ms simulated decode (16.7 ms with no delay) | `resume` scenario |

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

## RK3566 results

**Pending.** The box currently runs Android ARM64, so its numbers come with the MediaCodec → AHardwareBuffer phase. The procedure below applies to RK356x boards that run Linux with MPP:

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
