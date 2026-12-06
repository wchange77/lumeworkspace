# `box/miracast/` — Tier 2 Experimental Miracast / `[MS-MICE]` Adapter Plugin

> **License**: `GPL-3.0-only` · **Tier**: **Tier 2 Optional Experimental Plugin** · **Default Build Gate**: `LUME_ENABLE_MIRACAST=OFF`

## Status in v0.6.0

**Receiving a Miracast session is not enabled.** `lume-miracast --serve` exits with status 3 and says so. The listener it used to start answered the `[MS-MICE]` handshake on `127.0.0.1` only and never started an RTSP session, consent or video, so a Windows PC could not cast to the box. The parsers, state machines and egress described below are library code exercised by `--self-test`, the unit tests and `tools/e2e_real`.

## 1. Tier 2 Experimental Isolation & Release Policy

- **Feature Gate (`LUME_ENABLE_MIRACAST=OFF` by default)**: `box/miracast/CMakeLists.txt` builds **zero binaries and zero targets** unless explicitly opted in with `-DLUME_ENABLE_MIRACAST=ON`.
- **Excluded from default RK3566 APK & non-blocking for v1.0 release**: this module is strictly isolated in its own CMake project and OS process (`isolation: "separate_process"`, `activation: "on_demand"`).
- **Contract 6 Manifest**: [`adapter-manifest.json`](./adapter-manifest.json) conforms strictly to [`docs/contracts/adapter-lifecycle.schema.json`](../../docs/contracts/adapter-lifecycle.schema.json) (`idle_timeout_ms: 30000`, `heartbeat_interval_ms: 2000`, `max_rss_mb: 128`, `max_fds: 128`, `auth_strength: "none"`).
- **Zero Static Linking of Upstream Daemons or APSL Code**: `box/miracast/` NEVER links `MiracleCast` (`LGPL`) or Apple `APSL-2.0` `mDNSResponder`/`dns_sd`. Linux Wi-Fi Direct P2P invokes system-installed `miracle-wifid` / `miracle-sinkctl` strictly as external processes; `_display._tcp` mDNS helpers output clean RFC 6763 TXT wire bytes and Avahi `.service` XML for system Avahi / Android `NsdManager` / Bonjour.

## 2. Clean-Room Specification Provenance

Every wire structure and capability profile in `box/miracast/` is written clean-room from public specifications — ZERO decompiled/closed-source vendor code and ZERO opaque proprietary hex tables:

1. **Microsoft `[MS-MICE]` (Miracast over Infrastructure Connection Establishment Protocol)** (`src/ms_mice.c`):
   - Default TCP port `7250`, 4-byte big-endian header (`size`, `version`, `command`), and exact Section 2.2.7 TLV framing (`0x00 FRIENDLY_NAME` UTF-16LE, `0x02 RTSP_PORT`, `0x03 SOURCE_ID`, `0x04 SECURITY_TOKEN`, `0x05 SECURITY_OPTIONS`, `0x06 PIN_CHALLENGE`, `0x07 PIN_RESPONSE_REASON`; reserved `0x01` explicitly rejected) with strict overflow/truncation/bounds validation and self-contained FIPS 180-4 SHA-256 PIN challenge-response with volatile secret zeroization.
   - Works across **all 3 boxes** (RK3566 / NUC / RK3588) over existing `external_wifi`, `offline_ap`, or `wired_only` networks without touching the Wi-Fi P2P radio.
2. **Wi-Fi Display Technical Specification Table 6-1 (CEA Resolution/Refresh Rate Bitmap)** (`src/wfd_caps.c`):
   - `LUME_WFD_PROFILE_720P30` (default on RK3566 multi-tile single-VPU budget): CEA bit 5 (`0x00000020` = `1280x720p30`, native `0x28`).
   - `LUME_WFD_PROFILE_1080P` (NUC / RK3588 or single-screen zoom): CEA bits 8 (`0x00000100` = `1920x1080p60`) | 7 (`0x00000080` = `1920x1080p30`) | 6 (`0x00000040` = `1280x720p60`) | 5 (`0x00000020` = `1280x720p30`), native `0x40`.
   - VESA and HH bitmaps remain `0x00000000`; `wfd_audio_codecs` advertises strictly decoded 48 kHz 16-bit 2ch `LPCM 00000002 00`.
3. **WFD RTSP M1–M7 + M8 TEARDOWN + M16 Keepalive** (`src/wfd_rtsp.c`) and **RTP/MPEG-TS Depacketizer** (`src/wfd_mpegts.c`):
   - Strips RFC 3550 RTP headers, discovers PAT/PMT PIDs, reassembles H.264/H.265 Annex-B access units with SPS/PPS/VPS caching and 33-bit 90 kHz → `CLOCK_MONOTONIC` microsecond PTS mapping.
   - Pushes video into the **D2 same-host `SOCK_SEQPACKET + memfd` (Linux) / `SOCK_STREAM + shm` (macOS)** backplane (`rtc/include/lume_local_media_transport.h`) with automatic **`LAU1` TCP fallback** (`rtc/include/lume_au_receiver.h`).
   - Emits 48 kHz stereo PCM audio into **Contract 5 `LumeAudioFrame`** (`box/audio/include/lume_audio_bus.h`) + `"LAF1"` local audio framing.

## 3. Single-Radio Mutual Exclusion & Consent Policy

- **`hub/netmode` Guard (`src/miraclecast_bridge.c`)**:
  - **LAN `[MS-MICE]`**: coexists with `external_wifi`, `offline_ap`, and `wired_only`.
  - **Wi-Fi Direct P2P (`MiracleCast` on Linux NUC / RK3588)**: on single-radio boxes (`concurrent_supported == false` or `< 2` distinct physical `phy` chips), refuses with `-EBUSY` while `offline_ap` or `external_wifi` holds the sole radio, and immediately yields/stops `miracle-sinkctl`/`miracle-wifid` when `hub/netmode` switches away from `miracast`. Allows concurrent P2P only on dual-NIC boxes with a distinct P2P-GO capable radio.
- **Honest `auth_strength` & Fail-Closed Consent (`src/control_lifecycle.c`)**:
  - Emits `"token"` only after PIN challenge-response verification and `"none"` for open sessions — NEVER `"cryptographic"`, so `hub/` (and defense-in-depth inside the adapter) strictly rejects `allow_remember` with `remember_forbidden`.
  - Drops 100% of video/audio frames until approved; immediately halts egress and emits RTSP M8 `TEARDOWN` + `[MS-MICE]` `STOP_PROJECTION` on `source.evict`.

## 4. Build & Test

Verify the default OFF Tier 2 feature gate (zero targets built without passing any flag):

```bash
cmake -S box/miracast -B box/miracast/build-off
cmake --build box/miracast/build-off
```

Build and run the full C11 ASan/UBSan test suite:

```bash
cmake -S box/miracast -B box/miracast/build \
  -DLUME_ENABLE_MIRACAST=ON \
  -DLUME_MIRACAST_ENABLE_SANITIZERS=ON
cmake --build box/miracast/build
ctest --test-dir box/miracast/build --output-on-failure -V
```
