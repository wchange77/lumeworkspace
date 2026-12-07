<!-- SPDX-License-Identifier: GPL-3.0-only -->
# `box/audio` — Unified 48 kHz Stereo Low-Latency Multi-Screen Audio Mixer

Portable C11 multi-screen audio bus, Contract 3 v0.2 (`audio.route`) routing engine, and platform low-latency output backends for LumeWorkspace boxes:

- **RK3566 (Android ARM64, API 28+)**: `AAudio` (`AAUDIO_PERFORMANCE_MODE_LOW_LATENCY`, `AAUDIO_SHARING_MODE_SHARED`, `AAUDIO_FORMAT_PCM_FLOAT`, 48 kHz stereo)
- **NUC (x86_64 Linux) & RK3588 (ARM64 Linux)**: `PipeWire` (`libpipewire-0.3.so.0` via `dlopen`) with automatic fallback to `ALSA` (`libasound.so.2` via `dlopen`, `FLOAT_LE` with `S16_LE` fallback)
- **Headless / CI**: deterministic `Null` pull backend + fake-AAudio host test harness

## Real-Time Guarantees

- Fixed internal format: **48,000 Hz**, **2-channel stereo `float`** (with interleaved `int16_t` push & render helpers), up to **`LUME_AUDIO_MAX_TILES = 6`** concurrent audio slots.
- **Zero heap allocations, zero blocking mutexes, zero syscalls** inside `lume_audio_bus_render_f32()` / `lume_audio_bus_render_s16()`.
- Lock-free per-tile SPSC ring buffers using C11 `<stdatomic.h>` acquire/release ordering.
- Non-finite (`NaN`/`Inf`) samples are sanitized to `0.0f` before buffering and before mixing.
- Buffer underruns apply a 64-frame (~1.33 ms) linear micro-fade from the last sample to `0.0f` to avoid audible clicks or DC offsets.

## Unified `CLOCK_MONOTONIC` A/V Sync (`AudioFrame` PTS)

- Adapters push timed stereo frames via `lume_audio_bus_push_frame_f32()` / `_s16()` with `CLOCK_MONOTONIC` `pts_us`, and configure per-tile video renderer latency via `lume_audio_bus_set_tile_latency_us()` (clamped `<= 500 ms`).
- Platform backends pass DAC presentation timestamps (`AAudioStream_getTimestamp(CLOCK_MONOTONIC)` on Android, `pw_stream_get_time_n()` on PipeWire) into `lume_audio_bus_render_at_f32()` / `_s16()`.
- Lock-free PI drift-compensating micro-resampler:
  - `|skew| <= 2 ms`: bit-exact 1:1 pass-through deadband.
  - `2 ms < |skew| <= 250 ms`: smooth linear-interpolated slew bounded strictly to `±0.5%` (`±5000 ppm`).
  - `|skew| > 250 ms`: fast gross resync (de-clicked frame drop when audio is behind; smooth micro-faded hold when audio is ahead).

## Contract 3 v0.2 `audio.route` Modes

Wire envelope (`docs/CONTRACTS.md`):

```json
{"v":1,"type":"audio.route","mode":"focus|mix_all|lock","tile_id":0}
```

| Mode | Invariant | Behavior |
| :--- | :--- | :--- |
| `focus` (default) | `tile_id == 0` | Follows `lume_audio_bus_set_focused_tile()` with an exact **30 ms (1,440-frame)** glitch-free crossfade |
| `mix_all` | `tile_id == 0` | Smoothly ramps all attached tiles to active gain and sums through a C1-continuous soft-knee `tanh` limiter (linear `<= 0.80`, saturating `[0.80, +inf) -> [0.80, 0.995]`, final clamp `[-1.0, 1.0]`) |
| `lock` | `tile_id > 0` | Locks output exclusively to `tile_id` (ignoring focus updates) with a 30 ms crossfade; falls back to silence if that tile detaches and resumes when it re-attaches |

Master volume (`0.0..1.0`) and mute apply a smooth **10 ms (480-frame)** slew ramp to eliminate zipper noise on `BoxAction::VolumeUp/Down`.

## `LAF1` Socket Ingress (`lume_audio_laf1.h`)

Ingress adapters run in their own processes and send Contract 5 audio over an `AF_UNIX` stream socket as `LAF1` packets: a 32-byte little-endian header (`magic "LAF1"`, version 1, codec `PCM_F32`/`PCM_S16`, 2 channels, 48 kHz, `tile_id`, `frames` 1..8192, `data_bytes`, `CLOCK_MONOTONIC` `pts_us`) followed by interleaved PCM. `lume_audio_laf1_ingress_create(bus, path, tile_id, &in)` listens on `path` (mode `0600`) for one tile and pushes each packet into the bus from its own thread, the tile's only producer.

- Fail-closed: a header that does not decode, or names another tile, closes that connection; a peer running as another user is refused at `accept()`.
- The newest connection replaces the current one, so a restarted adapter is never stuck behind its dead predecessor.
- A stale socket at `path` is replaced; any other file there fails with `-EEXIST` and is left alone. Destroy removes the socket.
- The Android box app (`box/android/jni/box_audio_jni.c`) uses it for the AirPlay receiver's `--audio-socket`.

## Building & Testing

### Host Build with ASan + UBSan

```bash
cmake -S box/audio -B build-audio-asan -DLUME_AUDIO_ENABLE_SANITIZERS=ON
cmake --build build-audio-asan
ctest --test-dir build-audio-asan --output-on-failure -V
```

### Android ARM64 (API 28+) Static Library + AAudio Link Check

```bash
bash box/audio/build_android_arm64.sh --ndk "$ANDROID_NDK_HOME" --work build-audio-android
```
