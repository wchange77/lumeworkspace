<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeCast for iOS — Lume Companion App

Open-source iOS 16+ lightweight **Lume Companion App** for **LumeWorkspace** (`GPL-3.0-only`).

> **Lightweight Companion Role (D4)**: `ios/LumeCast` is converged as the lightweight **Lume Companion App** (QR/6-digit pairing, wireless touchpad/keyboard remote, stream URL / Wi-Fi credential push, and lightweight ReplayKit fallback casting when native `box/airplay` is unavailable). Native zero-install iOS AirPlay Mirroring, Video URL handoff, and AAC/ALAC audio are handled by `box/airplay/` — do not duplicate heavy screen-recording features here.

## Pair and cast

The app follows the iPhone's language (English or Simplified Chinese) and light or dark appearance.

1. On the box, open the panel and tap **Show pairing code**.
2. In LumeCast, tap **Scan QR code** and point the camera at the box. (The Camera app works too: it opens the `lume://pair` link in LumeCast.)
3. Check that the 6 digits LumeCast shows match the box, then tap **Pair**.

Once paired, LumeCast opens on **Cast to the box**: tap the broadcast button, choose LumeCast, then **Start Broadcast**. iOS does not let the box tap or type on the iPhone; to control it from the box, connect an ESP32 keyboard-and-mouse adapter (`hw/esp-hid`) and link it to this screen on the box.

## Architecture

- **`Core/`** — Pure Swift protocol & cryptography core (zero UIKit/ReplayKit dependency, directly unit-tested with `swiftc -warnings-as-errors`):
  - `LumePairURI.swift`: strict `lume://pair` URI parser & canonical encoder (`code`, 64-hex Ed25519 `pin`, 1–8 `addr` entries).
  - `LumeAUFraming.swift`: byte-exact 44-byte big-endian `LAU1` access-unit wire protocol (TCP single-frame, MTU-safe UDP fragmentation, 52-byte incoming key-frame requests, zero-allocation wire footprint sizing) aligned with `rtc/include/lume_au_receiver.h` and `rtc/src/au_wire.c`.
  - `LumeMediaSendPipeline.swift`: bounded synchronous frame/byte admission before async video enqueue (protecting ReplayKit's ~50 MB extension budget), whole-frame overflow dropping with fresh IDR recovery gating, non-blocking `hidden`/`stop`, and separated queued / local send-completed (all UDP fragments) / failed / dropped counters.
  - `LumeAnnexB.swift`: VideoToolbox AVCC/HVCC length-prefixed NALU + VPS/SPS/PPS → Annex-B (`00 00 00 01`) converter.
  - `LumeControlProtocol.swift`: Contract 3 (`TileControlBus` NDJSON v1) + `hub/SOURCE_PROTOCOL.md` state machine (`kind: "ios"`, `hidden` → 0 bps pause, wake/rotation IDR request, in-place rotation geometry updates, strict `source_unavailable` rejection of software input, 64 KiB clipboard cap).
  - `LumeCryptoIdentity.swift`: RFC 8410 Ed25519 SPKI X.509 DER parser, constant-time SHA-256 pin verification, and self-signed Ed25519 X.509 v3 DER certificate builder.
- **`Shared/`** — Shared runtime used by both app and broadcast extension:
  - `LumeSharedConfig.swift`: App Group (`group.org.lumeworkspace.cast`) `UserDefaults` config & telemetry store + device-local Keychain Ed25519 seed (`kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly`). Never persists 6-digit pairing codes or sensitive clipboard contents.
  - `LumeVideoToolboxEncoder.swift`: Hardware `VTCompressionSession` (`RealTime=true`, `AllowFrameReordering=false`, H.264 default, H.265 opt-in, dynamic bitrate/FPS QoS, immediate IDR on wake/request, bounded in-flight frames for the 50 MB extension budget).
  - `LumeHubSession.swift`: `Network.framework` TLS 1.3 pairing (`POST /v1/pair`) and `GET /v1/source` (`Upgrade: lume-source-v1`) control loop with `sec_protocol_options_set_verify_block` enforcing `LumeCryptoIdentity.verifyPinnedEd25519Certificate`, 1.25 s heartbeat watchdog, and `LAU1` TCP/UDP media sender with incoming key-frame request handling.
- **`App/`** — SwiftUI iOS 16+ container app: in-app QR scanner (`AVCaptureMetadataOutput`, `PairingScannerView.swift`) and `lume://pair` URL handler, both ending in a check-the-code confirmation sheet; system `PasteButton` for pasted links; collapsed manual entry; saved box status + forget/key rotation; native `RPSystemBroadcastPickerView` bound to `org.lumeworkspace.cast.broadcast`; plain-language control boundary notice; About/License sheet. Text is in `Localizable.xcstrings` / `InfoPlist.xcstrings` (English and Simplified Chinese).
- **`BroadcastExtension/`** — `RPBroadcastUploadExtension` (`com.apple.broadcast-services-upload`, `RPBroadcastProcessModeSampleBuffer`) streaming VideoToolbox Annex-B AUs over `LAU1`, handling `RPVideoSampleOrientationKey` rotations in place, and pausing strictly to 0 bps when `hidden`.

## iOS Input Boundary (View-Only vs Physical ESP-HID)

iOS and iPadOS block OS-wide software touch and keyboard injection. All `kind: "ios"` tiles strictly reject software `input.event` / `mobile.touch` commands with `source_unavailable`. Reverse mouse/keyboard control of an iOS tile requires binding a physical `hw/esp-hid` bridge on the Hub (`mobile/PROTOCOL.md` §3).

## Apple `SecIdentity` Ed25519 Note

`LumeHubSession` enforces TLS 1.3 and live RFC 8410 Ed25519 SPKI server certificate pinning via `sec_protocol_options_set_verify_block`, and `LumeCryptoIdentity` builds wire-valid self-signed Ed25519 X.509 DER certificates verified against Go `crypto/x509`. Because Apple's `Security.framework` `SecIdentity` does not natively bind CryptoKit Ed25519 private keys yet, presenting the Ed25519 client certificate during TLS 1.3 mTLS to `hub/` requires either linking an embedded BoringSSL/rustls TLS shim or future native Apple `SecIdentity` Ed25519 support (tracked explicitly as a `shortcut:` in `LumeHubSession.swift`).

## Build, Test & Sideload

### 1. Run Core Unit Tests (requires only `swiftc`; optional `go` for X.509 cross-check)

```bash
bash ios/LumeCast/scripts/build_ios.sh --test
```

### 2. Build Unsigned `arm64` `.ipa` (macOS with XcodeGen + Xcode iOS SDK)

```bash
bash ios/LumeCast/scripts/build_ios.sh --unsigned-ipa --version 0.3.0 --out /tmp/lume-ios-dist
```

Outputs:
- `/tmp/lume-ios-dist/lumecast-ios-unsigned-0.3.0.ipa` (contains `Payload/LumeCast.app` + embedded `PlugIns/LumeCastBroadcast.appex`)
- `/tmp/lume-ios-dist/SHA256SUMS.txt`

### 3. Local USB iPhone Sideloading (never commits your Apple Team ID)

```bash
bash ios/LumeCast/scripts/build_ios.sh --sideload --team-id YOURTEAMID
```

Optionally pass `--bundle-prefix com.example.lumecast` if using a personal Apple ID where `org.lumeworkspace.cast` is already claimed, or open the generated (gitignored) `ios/LumeCast/LumeCast.xcodeproj` in Xcode to deploy over USB.

## License

Licensed exclusively under **GNU General Public License v3.0 only (`GPL-3.0-only`)**. See root [`LICENSE`](../../LICENSE) and [`THIRD_PARTY_NOTICES.md`](../../THIRD_PARTY_NOTICES.md).
