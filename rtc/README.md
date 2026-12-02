# `rtc/` — Real-Time Media Transport & ARM64 Hardware Decode

Tracks upstream [MiniRTC](https://github.com/kunkundi/minirtc) (`LGPL-3.0-only`). Provides the `FrameIngress` boundary (Contract 1, v0.1) and the zero-copy hardware decode path for the ARM64 box in LumeWorkspace (`GPL-3.0-only`).

```
MiniRTC (export shim) ──AU channel──▶ lume-decode-worker (1 per tile, RKMPP)
                      ◀─IDR request─        │ frame channel: 1 DMA-BUF fd per frame
                                            ▼
                         renderer: ingress bridge ─▶ FrameIngress pool (≤3) ─▶ Vulkan
```

## Documents

- [ADR-001](ADR-001-rkmpp-zerocopy-pipeline.md): decisions A1 (isolated decode worker), A2 (DMA-BUF → Vulkan, bounded pools), A3 (QoS tiers, IDR and jitter policy, ≤150 ms recovery).
- [BENCHMARKS.md](BENCHMARKS.md): measured numbers, and the on-box procedure.
- [../docs/CONTRACTS.md](../docs/CONTRACTS.md): frozen contracts.

## Layout

| Path | What |
| :--- | :--- |
| `include/lume_frame_ingress.h`, `src/frame_pool.c` | Contract 1 ABI + bounded per-tile pool (portable) |
| `include/lume_rtc_wire.h`, `src/wire.c` | Local IPC protocol v1 between RTC, worker and renderer (Linux) |
| `include/lume_ingress_bridge.h`, `src/ingress_bridge.c` | Renderer side: worker frames → pool; `release_cb` → worker |
| `src/decode_worker.c`, `src/backend_*.c` | `lume-decode-worker`: IDR gate, IDR requests, `rkmpp` backend (`null` is for tests only) |
| `src/annexb.c` | H.264/H.265 access-unit splitter and IRAP detection |
| `tests/` | Unit tests (pool, Annex-B, IPC edge cases in `test_ipc.c`) and `lume-rtc-selftest` (offline end-to-end harness and benchmark) |
| `tools/gen-test-streams.sh`, `tools/box-bench.sh` | Synthetic test bitstreams; on-box acceptance run |

## Build & test

```sh
cmake -S . -B build -DLUME_RTC_ENABLE_SANITIZERS=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

On macOS this builds and tests the portable parts (pool, Annex-B). On Linux it also builds the worker, the bridge, the IPC unit tests and the self-test. The self-test runs four tiles through real worker processes with the null backend. Its checks are listed in [BENCHMARKS.md](BENCHMARKS.md).

On the box, the RKMPP backend is enabled automatically when `rockchip/rk_mpi.h` and `librockchip_mpp.so` are present. Pass `-DLUME_RTC_WITH_RKMPP=ON` to make a missing MPP a configure error. Only the shared library is ever linked.

## On-box acceptance run (Linux RKMPP boards)

The RK3566 box currently runs Android; its decode path (MediaCodec → AHardwareBuffer) comes in a later phase. The procedure below is for boards that run Linux with MPP.

```sh
tools/gen-test-streams.sh streams 30          # any machine with ffmpeg (libx264/libx265)
cmake -S . -B build -DLUME_RTC_WITH_RKMPP=ON -DCMAKE_BUILD_TYPE=Release && cmake --build build
tools/box-bench.sh build streams results 30   # focus, resume, 30 min soak, Vulkan caps
```
