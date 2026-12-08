<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Engineering Lessons Learned (Pure Software, Native Cast, Offline & Single-ESP32)

> Distilled from real-device prototyping and regression debugging before the v0.6.0 release cycle. Consult this checklist before wiring Miracast, offline HTTPS/Hotspot, single-ESP32 HID, Windows input coexistence, or mobile casting into production paths.

## 1. OS-Native Casting & Offline Networking
1. **Single-Radio Wi-Fi AP vs. Wi-Fi Direct Exclusion**: Common single-radio Linux Wi-Fi chips (e.g., Realtek 8852BE) cannot simultaneously host a 5 GHz SoftAP and a Wi-Fi Direct P2P Group Owner (`P2P-GO`). Keep SoftAP and Miracast P2P mutually exclusive unless a second USB Wi-Fi NIC (such as MT7921AU) is present.
2. **Miracast (Wi-Fi Display) Real-Device Pitfalls**:
   - Wait ~50 ms on the first RTP packets instead of aggressively discarding early packets, or initial `PAT` / `PMT` / `IDR` frames get dropped;
   - AOSP video PES packets exceeding 64 KiB wrap the 16-bit length field to `0` — delimit access units at the next PES start rather than trusting PES length;
   - Losing exactly 16 consecutive RTP packets (= 112 MPEG-TS packets, `112 mod 16 == 0`) fools naive continuity-counter checks; always invoke `mark_discontinuity()` on RTP sequence gaps;
   - Keep `Win+K` multi-display accidental projection guards enabled by default, and bind Windows Graphics Capture (`WGC`) strictly to the target window handle so minimizing or closing a window never leaks the full desktop.
3. **iOS Casting Boundaries**:
   - Keep reverse-engineered AirPlay receivers (`UxPlay`, `GPL-3.0`) isolated in separate processes (Contract 6);
   - iOS ReplayKit Broadcast Extensions operate under a ~50 MiB memory ceiling and 7-day expiry for free sideload signatures.
4. **Offline HTTPS & Browser Limitations**:
   - Use a self-hosted local CA with short-lived leaf certificates (<= 47 days) and persist the server private key across renewals so SPKI pins do not break on rotation;
   - Avoid relying on CA IP Name Constraints for iOS clients without explicit device validation;
   - Mobile browsers cannot capture the system screen; Safari clears local storage after 7 days and lacks system audio capture and keyboard lock.
5. **Local WebRTC / Zero-ICE Browser Policies**:
   - When Edge (`WebRtcLocalhostIpHandling`) or Chrome (`WebRtcIPHandling`) enforces `disable_non_proxied_udp`, browsers emit zero host ICE candidates. A built-in local TURN-over-TCP fallback must **silently drop** non-local packets — returning `403` causes the browser ICE agent to prune the candidate pair.
6. **Zero-Trust Pairing Hardening**:
   - Never leave a 6-digit pairing window permanently open (an always-open window carries ~40% annual brute-force risk);
   - Reject re-pairing requests carrying an existing device fingerprint with `409 Conflict` to prevent key substitution;
   - Verify SDP fingerprints over an authenticated channel, disallow `unsafe-inline` in CSP, and isolate cross-origin log endpoints with dedicated rate-limit buckets.

## 2. Optional Single-ESP32 Physical HID Bridge
7. **Hardware & Firmware Constraints**:
   - ESP32-S3 full-speed USB (12 Mbps) is strictly for HID control, not video transport;
   - Open serial configuration ports with `stty raw -echo`, lock configuration access against unprivileged local escalation, and flash firmware updates at offset `0x20000` only so paired keys in NVS survive upgrades;
   - Match boards by USB serial number (derived from MAC) so a host never drives a dongle plugged into itself;
   - Before automated text typing, toggle IME state (`Ctrl+Space` or physical-keycode-only injection) because Chinese IMEs such as Sogou swallow `Enter`.

## 3. Host OS & Low-Latency Software Streaming Pitfalls
8. **Windows Mouse/Keyboard Sharing Coexistence**:
   - If a third-party mouse/keyboard sharing tool pulls the cursor back within ~60 ms, fall back to synthetic pen input + `WM_MOUSEWHEEL`; probe low-level keyboard hooks with `F24` and degrade to `WM_CHAR` for text if intercepted;
   - **Never suspend** a third-party hook service process (Windows silently unhooks suspended processes, breaking them permanently after resume). Stop/start the service cleanly with a one-time scoped DACL, write a recovery log, and pair with a watchdog.
9. **Wi-Fi Latency & GPU Pipeline Discipline**:
   - Enable NACK and report true RTT over Wi-Fi; without real RTT feedback, jitter buffers lock at 40–100 ms;
   - On NVIDIA NVENC, pass `-delay 0` (saves ~33 ms); keep all scaling/color conversion on the GPU (CPU scaling backs up ffmpeg pipelines by ~0.5 s).
10. **macOS & Android OS Guardrails**:
    - **macOS headless / SSH / host tests**: never invoke hardware VideoToolbox encoding (can trigger kernel `dart-ave` panics); always stop incoming frames and run a single `VTCompressionSessionCompleteFrames` -> `VTCompressionSessionInvalidate` on teardown;
    - **macOS TCC permissions**: after rebuilding with ad-hoc signing, remove the stale entry with the `−` button in Screen Recording settings before re-granting;
    - **Android 15/16**: Android 15 terminates `MediaProjection` casting on lock screen; Android 16 drops Wireless ADB on network switches and blocks Accessibility injection on sensitive UI widgets.
