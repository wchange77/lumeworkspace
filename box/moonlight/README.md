# LumeWorkspace Moonlight / Sunshine Adapter (`box/moonlight/`)

Standalone, on-demand separate-process C11 Sunshine/Moonlight high-refresh PC streaming client adapter for LumeWorkspace (Contract 3, Contract 5, Contract 6).

## Architecture & Isolation Guarantees

- **Contract 6 Process Isolation**: Runs strictly as a separate OS process (`isolation: "separate_process"`, `activation: "on_demand"`, `idle_timeout_ms: 30000`, `heartbeat_interval_ms: 2000`, `max_rss_mb: 128`, `max_fds: 128`, `auth_strength: "cryptographic"`). Core runtime build files (`box/Cargo.toml`, `box/crates/*/Cargo.toml`, `box/audio/CMakeLists.txt`, `rtc/CMakeLists.txt`, `hub/go.mod`) never link or reference `moonlight-common-c`.
- **Pinned Upstream `moonlight-common-c` (`GPL-3.0-or-later`)**: Pinned by commit SHA and archive SHA-256 in `MOONLIGHT_COMMON_C_PIN.txt` and fetched/verified via `fetch_moonlight_common_c.sh`. Pass `-DLUME_MOONLIGHT_COMMON_C_DIR=<path>` to CMake to compile against real `Limelight.h` callbacks; without it, the built-in `LumeMlBackendOps` mock/loopback backend allows zero-network host builds, CI, and ASan/UBSan tests.
- **Cryptographic Pairing & Fail-Closed `auth_strength`**: 4-digit PIN + random salt + HMAC-SHA-256 challenge/response with replay protection and `0700`/`0600` X.509 server certificate SHA-256 fingerprint pinning. Unpaired, mismatched, replayed, or revoked hosts are refused fail-closed and never escalated to `auth_strength: "cryptographic"`.
- **Video Pipeline**: Ingests H.264, H.265, and AV1 decode units, caches latest SPS/PPS/VPS (and AV1 Sequence Header OBU), identifies IDR/IRAP frames, maintains a bounded 1-GOP latest-frame queue (returning `DR_NEED_IDR` on overflow), and forwards H.264/H.265 over D2 `SOCK_SEQPACKET + memfd` (`rtc/include/lume_local_media_transport.h`) with `LAU1` TCP fallback (`rtc/include/lume_au_receiver.h`).
- **Audio Pipeline**: Stamps 48 kHz stereo PCM / Opus frames with `CLOCK_MONOTONIC` microsecond PTS and delivers Contract 5 `LumeAudioFrame` into `box/audio/`.
- **Anti-Stuck-Key Control & Dual-Fence Reclamation**: Consumes Contract 3 `input.event` and gamepad inputs, tracks all held keys/buttons/axes, and enforces `input.release_all` flush **strictly before** `source.evict` ack and disconnect. Reclaims session resources only after both `BUS_EVICTED` and `RENDER_FRAMES_RELEASED` fences (`rtc/include/lume_tile_fence.h`) are satisfied.

## Status in v0.6.0

**Moonlight / Sunshine streaming is not enabled.** `lume-moonlight` cannot pair with or connect to a Sunshine host: its only modes are `--self-test` (offline, mock backend) and `--manifest [FILE]`. The default build links no `moonlight-common-c` and so cannot authenticate any host; `--manifest` then prints `auth_strength: "none"` instead of the declared `"cryptographic"`, and `--self-test` reports `"enabled":false`. Live pairing and session orchestration against a real Sunshine host is not wired. Everything above is library code exercised by the unit tests and `tools/e2e_real`.

## Build & Test

```bash
cmake -S box/moonlight -B box/moonlight/build -DLUME_MOONLIGHT_ENABLE_SANITIZERS=ON
cmake --build box/moonlight/build
ctest --test-dir box/moonlight/build --output-on-failure -V
./box/moonlight/build/lume-moonlight --self-test
./box/moonlight/build/lume-moonlight --manifest box/moonlight/adapter-manifest.json
```

## Android ARM64 PIE Cross-Build

```bash
ANDROID_NDK_HOME=/path/to/android-ndk bash box/moonlight/build_android_arm64.sh \
  --work /tmp/lume-ml-work --out /tmp/lume-ml-work/liblumemoonlight.so
```
