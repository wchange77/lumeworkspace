# `mobile/` — Mobile Screen-Cast & Input Control Bridges

Mobile source bridges bringing Android and iOS screens into LumeWorkspace alongside desktop tiles (filling upstream CrossDesk's mobile-source gap).

## Supported Mobile Sources

| Platform | Video Source | Input Control Path | Contract 3 `kind` |
| :--- | :--- | :--- | :--- |
| **Android** | `MediaProjection` H.264/H.265 hardware encode | Accessibility / ADB touch + key + system actions (`back`/`home`/`recents`) via `mobile/bridge` | `"android"` |
| **iOS / iPadOS** | `ReplayKit` Broadcast Extension H.264 encode | Physical BLE/USB HID via `hw/esp-hid` + `hub/internal/esphid` (view-only when unbound) | `"ios"` |

## Submodules & Specs

- [`mobile/PROTOCOL.md`](./PROTOCOL.md): Sanitized mobile source framing, orientation/rotation updates, input mapping, and privacy/clipboard rules.
- [`mobile/bridge/`](./bridge/CMakeLists.txt): Zero-dependency C11 mobile coordinate rotation, letterbox un-mapping, touch gesture state machine, and focus-loss cancellation library shared across Android JNI/NDK and iOS Swift C-interop.

## Build & Verify (`mobile/bridge`)

```bash
cmake -S mobile/bridge -B mobile/bridge/build -DCMAKE_C_STANDARD=11
cmake --build mobile/bridge/build
ctest --test-dir mobile/bridge/build --output-on-failure
```
