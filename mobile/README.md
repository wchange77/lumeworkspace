# `mobile/` — Lume Companion App & Fallback Cast Bridges

> **Product Scope Convergence (D4)**: `mobile/android` and `ios/LumeCast` are converged into the lightweight **Lume Companion App** for LumeWorkspace AR boxes and Direct-Plug hosts.

## Lume Companion App Responsibilities

1. **QR / 6-Digit Pairing (`lume://pair`)**: Enroll phones with the Hub over pinned TLS 1.3 mTLS without cloud accounts.
2. **Wireless Touchpad / Keyboard Remote Control**: Act as a low-friction pocket touchpad, keyboard, and quick-action remote for the AR box when no physical mouse/keyboard is attached.
3. **Stream URL & Wi-Fi Credential Push**: Push RTSP/RTMP/HLS/DLNA URLs and offline/LAN Wi-Fi credentials directly to the AR box so users rarely need the on-screen D-pad keyboard.
4. **Lightweight Fallback Screen Casting**: Retain existing `MediaProjection` (Android, `"android"`) and `ReplayKit` (iOS, `"ios"`) screen broadcast as a fallback when `box/scrcpy` (ADB) or `box/airplay` (AirPlay) is unavailable.

### Explicit Non-Duplication Boundary

- **Do NOT add heavy virtual-display, off-screen app casting, or duplicate screen-recording features** into `mobile/android` or `ios/LumeCast`.
- **Android primary off-screen single-app virtual display + UHID input** lives in `box/scrcpy/` (`scrcpy-server` `--new-display --start-app`).
- **iOS / iPadOS primary zero-install mirroring, Video URL handoff, and audio** lives in `box/airplay/` (`UxPlay`).

## Fallback Mobile Cast Sources (Maintained)

| Platform | Primary Zero-Install / Box Path | Companion Fallback Video Source | Input Control Path | Contract 3 `kind` |
| :--- | :--- | :--- | :--- | :--- |
| **Android** | `box/scrcpy` (single-app virtual display + UHID) / `box/stream` DLNA | `MediaProjection` H.264/H.265 hardware encode | Opt-in Accessibility touch + key + system actions (`back`/`home`/`recents`) via `mobile/bridge` | `"android"` |
| **iOS / iPadOS** | `box/airplay` (native AirPlay Mirroring + Video URL + Audio) | `ReplayKit` Broadcast Extension H.264 encode | Physical BLE/USB HID via `hw/esp-hid` + `hub/internal/esphid` (view-only when unbound) | `"ios"` |

## Submodules & Specs

- [`mobile/PROTOCOL.md`](./PROTOCOL.md): Sanitized mobile source framing, orientation/rotation updates, input mapping, and privacy/clipboard rules.
- [`mobile/bridge/`](./bridge/CMakeLists.txt): Zero-dependency C11 mobile coordinate rotation, letterbox un-mapping, touch gesture state machine, and focus-loss cancellation library shared across Android JNI/NDK and iOS Swift C-interop.

## Build & Verify (`mobile/bridge`)

```bash
cmake -S mobile/bridge -B mobile/bridge/build -DCMAKE_C_STANDARD=11
cmake --build mobile/bridge/build
ctest --test-dir mobile/bridge/build --output-on-failure
```
