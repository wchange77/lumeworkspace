<!-- SPDX-License-Identifier: GPL-3.0-only -->
# `box/stream` — Universal Stream Gateway, FFmpeg HW Pull & DLNA DMR Adapter

Isolated separate-process C11 ingress adapter (`isolation: "separate_process"`, `activation: "on_demand"`, `auth_strength: "none"`) implementing LumeWorkspace Contract 3, Contract 5, and Contract 6 for direct network streams, MediaMTX push ingestion, AirPlay Video URL handoff, and DLNA DMR casting across RK3588, NUC x86_64, and RK3566 Android boxes.

## Status in v0.6.0

- **DLNA casting is not enabled.** `lume-dlna-dmr` has no media pipeline behind it and opens no SSDP socket, so the box is not announced on the network and cannot show a cast. A control point that reaches it directly gets UPnP error 501 on `SetAVTransportURI` / `Play`; no consent request is raised and no tile is reported.
- **AirPlay video URL handoff is not enabled.** `lume-stream --handoff-unix` refuses every `stream.handoff` command with `{"ok":false,"error_code":"not_enabled"}` and never counts a tile as active.
- The pieces described below (SSDP/SOAP parsing, the consent gate, the handoff state machine, FFmpeg pull, D2 / `LAF1` egress) are library code. The unit tests and `tools/e2e_real` exercise them with their own playback callbacks; the two shipped daemons do not connect them to a tile.
- The Android box APK does not package `lume-stream` or `lume-dlna-dmr`.

## Architecture & Security Boundaries
- **Contract 6 On-Demand Isolation (`adapter-manifest.json`)**: Runs as isolated `lume-stream` and `lume-dlna-dmr` processes with `idle_timeout_ms: 30000`, `heartbeat_interval_ms: 2000`, `max_rss_mb: 128`, `max_fds: 128`, and `auth_strength: "none"`. Never statically links MediaMTX, FFmpeg, or Apple `mDNSResponder`/`dns_sd`.
- **Single-File `MediaMTX` (`MIT`) Gateway**: Pinned by exact version and SHA-256 checksum in [MEDIAMTX_PIN.txt](./MEDIAMTX_PIN.txt) (no binary committed to git). Use [fetch_mediamtx.sh](./fetch_mediamtx.sh) to download and SHA-256-verify the `linux_amd64` or `linux_arm64` binary. `mediamtx_mgr.c` generates validated YAML for RTSP, RTMP, SRT, WebRTC (WHIP/WHEP), HLS, and MPEG-TS, spawns strictly via `posix_spawn` (no shell), and queries `/v3/paths/list` to list active LAN paths.
- **FFmpeg Hardware Demux/Pull + D2 Video & Contract 5 Audio**:
  - Strict URL validation (`rtsp`, `rtmp`, `srt`, `http`, `https`, `udp`/`mpegts`) unconditionally rejecting `file://`, `pipe:`, `concat:`, control chars, whitespace, shell metacharacters, path traversal, and oversize URLs, paired with minimal per-scheme `-protocol_whitelist`.
  - Automatic HW acceleration selection (`rkmpp` on RK3588, `vaapi` on NUC, `mediacodec` on RK3566, software fallback), argv-only `posix_spawn` (never `system()`/`popen()`).
  - Primary D2 same-host video egress via `SOCK_SEQPACKET + memfd` (macOS `SOCK_STREAM + shm`) wire-exact with `rtc/include/lume_local_media_transport.h`, plus 44-byte big-endian `LAU1` TCP fallback.
  - Contract 5 48 kHz stereo PCM (`PCM_S16` / `PCM_F32`) audio egress with drift-free `CLOCK_MONOTONIC` microsecond PTS, 32-byte `"LAF1"` (`0x3146414C`) local socket framing, and direct `LumeAudioBus` push helper.
- **AirPlay Video URL Handoff** (library; not enabled in v0.6.0, see Status): Accepts `stream.handoff` NDJSON (`play|scrub|rate|stop`) over a `0600` same-UID-authenticated Unix domain socket with strict `http`/`https` validation and monotonic `epoch` enforcement.
- **DLNA DMR Receiver (`lume-dlna-dmr`)** (not enabled in v0.6.0, see Status):
  - SSDP `M-SEARCH` / `NOTIFY` message parser and builder (`MediaRenderer:1`, `AVTransport:1`, `RenderingControl:1`; no SSDP socket is opened) and UPnP SOAP XML handler with strict size bounds and unconditional XXE / `<!DOCTYPE` / `<!ENTITY` / custom-entity rejection.
  - **Mandatory Contract 3 Security Gate**: On `SetAVTransportURI` / `Play`, emits `source.request` to `hub/` with `"protocol":"dlna"` and `"auth_strength":"none"`. Remains fail-closed until single-use `allow` is received, rejects `allow_remember`, and stops playback immediately on `source.evict`.
- **Stateless HUD Favorites & Discovery**: Parses the exact HUD favorites JSON schema (`MAX_FAVORITES = 32`, `box/crates/hud/src/favorites.rs`), merges MediaMTX active paths, Avahi (`avahi-browse -r -p -t`, zero `mDNSResponder`) discoveries, and active DLNA items into a stateless projection with zero duplicate state store.

## Host Build & ASan/UBSan Tests (Linux / macOS)
```bash
cmake -S box/stream -B /tmp/lume-stream-asan -DLUME_STREAM_ENABLE_SANITIZERS=ON
cmake --build /tmp/lume-stream-asan
ctest --test-dir /tmp/lume-stream-asan --output-on-failure -V
```

## Android ARM64 PIE Cross-Compile
```bash
bash box/stream/build_android_arm64.sh --ndk "$ANDROID_NDK_HOME" --out-dir /tmp/lume-stream-android
```

## Fetch Pinned MediaMTX Binary
```bash
bash box/stream/fetch_mediamtx.sh --arch arm64 --out /var/lib/lumeworkspace/bin
```
