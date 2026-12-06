<!-- SPDX-License-Identifier: GPL-3.0-only -->
# `tools/fuzz/` — libFuzzer Harnesses for Untrusted Network C Parsers

Coverage-guided `libFuzzer` harnesses compiled with AddressSanitizer (`ASan`) and
UndefinedBehaviorSanitizer (`UBSan`, `-fno-sanitize-recover=all`) targeting every C
parser in LumeWorkspace that accepts untrusted network input.

## Harnesses & Trust-Boundary Scope

| Harness | Target C files | Untrusted input surface |
| :--- | :--- | :--- |
| `fuzz_lau1_annexb` | `rtc/src/au_wire.c`, `rtc/src/annexb.c`, `box/airplay/lau1_frame.h` | LAU1 UDP/TCP framing header & key-request wire packets; H.264/H.265 Annex-B NAL/AU splitting and parameter-set extraction |
| `fuzz_miracast_mice` | `box/miracast/src/ms_mice.c` | `[MS-MICE]` TCP port 7250 binary header, Section 2.2.7 TLVs, UTF-16LE Friendly Name decoder, SHA-256 PIN challenge/response |
| `fuzz_miracast_rtsp_wfd` | `box/miracast/src/wfd_rtsp.c`, `box/miracast/src/wfd_caps.c` | Wi-Fi Display TCP port 7236 RTSP M1–M7/M8/M16 state machine and Table 6-1 `wfd_video_formats` / `wfd_audio_codecs` capability negotiation |
| `fuzz_miracast_mpegts` | `box/miracast/src/wfd_mpegts.c` | Wi-Fi Display UDP port 15550 RFC 3550 RTP + 188-byte ISO/IEC 13818-1 MPEG-TS (PAT/PMT/PES) + H.264/H.265 Annex-B + WFD LPCM (0x83) + 33-bit 90 kHz PTS wrap |
| `fuzz_stream_dlna_url` | `box/stream/src/dlna_ssdp.c`, `dlna_soap.c`, `dlna_dmr.c`, `url_validate.c`, `json_util.c`, `lifecycle.c`, `mediamtx_mgr.c` | UDP 239.255.255.250:1900 SSDP M-SEARCH, HTTP POST UPnP SOAP XML (XXE/DTD guard + `DIDL-Lite`), stream URL SSRF/injection validator, MediaMTX `/v3/paths/list` HTTP JSON |
| `fuzz_airplay_media` | `box/airplay/airplay_audio.c`, `airplay_video_url.c`, `lau1_frame.h` | Clean-room ALAC bitstream/Rice/LPC decoder on AirPlay RAOP audio packets, cubic Hermite resampler, LAF1 header + Contract 5 bridge, AirPlay Video URL validation & JSON escaping *(AirPlay RTSP/binary-plist parsing lives inside upstream UxPlay, not in-tree C)* |
| `fuzz_offline_mdns` | `box/capture/offline/ipv4ll_mdns.c` | UDP port 5353 RFC 6762 / RFC 6763 mDNS / DNS-SD wire packets (header, compression pointers, PTR/SRV/TXT/A RDATA) |
| `fuzz_control_ndjson` | `box/audio/src/audio_route_json.c`, `box/stream/src/lifecycle.c`, `airplay_handoff.c`, `box/miracast/src/control_lifecycle.c`, `box/moonlight/src/lifecycle.c` | C-side Contract 3 NDJSON parsers ingesting remote-originated control fields (`audio.route`, `stream.handoff` URLs, `source.decision`, `source.evict`, `tile.qos`, `input.event`) |

### Intentionally Skipped (Trusted Local-Only Surfaces)

- `rtc/src/wire.c`, `rtc/src/local_media_transport.c`: same-host `AF_UNIX` IPC with `SO_PEERCRED` peer UID verification between trusted local processes.
- `rtc/src/lume_rtc_jni.c`: in-process Android JVM JNI entry points (already covered by deterministic 16,384-handle corpus in `rtc/tests/test_rtc_jni.c`).
- `box/airplay/lume_airplay.c` stdin control commands & `airplay_trusted_clients.c`: local parent-process pipe and `0600` trust store file.
- `box/scrcpy/src/scrcpy_stream.c`: local USB/ADB-paired phone tunnel.
- `hw/esp-hid/src/lume_ehid_frame.c`: physical USB-UART serial link to the ESP32-S3 HID dongle.
- `box/remote/src/remote_manifest.c` & `lume_*_manifest_parse_json`: static local `adapter-manifest.json` files shipped in the package.
- `direct/src/`, `mobile/bridge/src/lume_mobile_touch.c`: in-process C struct math APIs with no wire parser.

## Build & Run

Requires a `clang` toolchain that ships `libFuzzer` (e.g. `clang` on Ubuntu/Debian or
Homebrew `llvm` on macOS; Apple Xcode clang does not include `libclang_rt.fuzzer_osx.a`).

```sh
# Build all 8 harnesses into build/fuzz/
bash tools/fuzz/build.sh --out build/fuzz

# Run all 8 harnesses for 600 s (10 min) each, 4 in parallel
bash tools/fuzz/run.sh --bin-dir build/fuzz --work build/fuzz/run --seconds 600 --parallel 4

# Quick smoke check (10 s per harness)
bash tools/fuzz/run.sh --bin-dir build/fuzz --work build/fuzz/run --seconds 10 --parallel 4

# Reproduce a single crash artifact
build/fuzz/fuzz_miracast_mice path/to/crash-<sha1>
```
