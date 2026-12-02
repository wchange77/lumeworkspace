# LumeWorkspace Architecture

## 1. Design Principles

1. **Hardware-First Performance**: No browser wrapper on the AR box. Video decode goes straight into GPU textures (`AHardwareBuffer` on Android ARM64 box, `DMA-BUF` on optional Linux ARM64 box, `DXGI` / `IOSurface` on direct-plug desktop) and out through native `Vulkan` (`ANativeWindow` on Android, `DRM/KMS` on Linux, native `Win32`/`Metal` surfaces on desktop).
2. **One Core, Two Form Factors**:
   - **Form Factor 1 (Primary) — Dedicated RK3566 Android ARM64 AR Box** (with optional Linux ARM64 backend): Plug glasses into a pocket RK3566 Android ARM64 compute box; pull Windows, macOS, Linux, Android, and iPhone screens over LAN or self-hosted relay.
   - **Form Factor 2 (Parallel) — Direct-Plug Windows / macOS**: Plug glasses straight into a laptop/desktop; render local monitors (plus virtual displays) via zero-copy local capture alongside remote devices in the same 3DoF space.
3. **Strict Boundary Isolation**:
   - Hardware-specific optical/IMU protocols and vendor codecs sit behind stable C/Rust traits (`PoseProvider`, `FrameIngress`).
   - Open-source application layers never depend on NDA-encumbered vendor blobs at compile time.
4. **Upstream-Friendly Rebranding**: CrossDesk and MiniRTC modifications stay isolated in thin branding/extension layers so upstream codec, OS capture, and security fixes remain easy to merge.

---

## 2. Data & Control Planes

### 2.1 Video & Audio Plane (Low Latency)

- **Remote Desktop → AR Box (Primary: Android ARM64)**: `LumeWorkspace Desktop` encodes H.265/H.264/AV1 via hardware encoder → `MiniRTC` SRTP transport → Android `MediaCodec` hardware decoder → `AHardwareBuffer` (`LUME_HANDLE_AHARDWAREBUFFER`) → `box/crates/render` Vulkan external memory texture (`VK_ANDROID_external_memory_android_hardware_buffer`) → `ANativeWindow` (`VK_KHR_android_surface`).
- **Remote Desktop → AR Box (Optional Linux ARM64 Backend)**: `MiniRTC` → isolated `RKMPP` hardware decoder (`librockchip_mpp.so`, dynamic-only) → `DMA-BUF` (`LUME_HANDLE_DMABUF_FD`) → Vulkan `VK_KHR_sampler_ycbcr_conversion` → `DRM/KMS`.
- **Local PC/Mac → Direct-Plug Glasses**: Windows Graphics Capture (WGC/DXGI) or macOS ScreenCaptureKit (`IOSurface`) → zero-copy texture import into `box/crates/render` (no loopback encode/decode).
- **Mobile → AR Box / Desktop**:
  - Android: encrypted LAN H.264 stream + Accessibility/ADB control channel.
  - iPhone: ReplayKit Broadcast Extension stream + BLE/ESP32 physical HID control.
  - Fallback: zero-install Miracast sink (`box/crates/miracast`).

### 2.2 Spatial 3DoF & Rendering Plane

- `box/crates/glasses` ingests high-frequency USB HID IMU packets (Android USB Host API on primary RK3566 Android box; hidraw/HID on Linux/Win/Mac), applies calibration and drift-compensated sensor fusion, and publishes predicted `PoseSample` frames at display refresh cadence.
- `box/crates/scene` (pure Rust, `#![forbid(unsafe_code)]`) computes curved arc tile transforms, gaze/pointer ray intersection, smooth focus zoom, and per-tile visibility flags.
- `box/crates/render` composites all active tile textures onto curved quads using Vulkan and commits directly to the glasses display with strict frame pacing.

### 2.3 Unified Control Plane (`hub/`)

- **Single Pairing Flow**: A single 6-digit one-time pairing code establishes mutual cryptographic device trust (long-term public key registry) across both the desktop signaling layer and mobile cast bridges.
- **Multi-NIC Resilience**: Hosts maintain prioritized endpoint tables (wired Ethernet first, Wi-Fi fallback, self-hosted relay last) with automatic fast reconnection on link flaps.
- **Dynamic QoS & Thermal Control**: `scene` notifies `hub/` which tile is focused, peripheral, or outside the user's FOV. `hub/` translates this into DeskHub/MiniRTC bitrate/FPS targets and pause/resume commands.

---

## 3. Performance Budgets (Target Acceptance Criteria)

| Metric | Dedicated ARM64 Box (Primary) | Direct-Plug Win / macOS |
| :--- | :--- | :--- |
| **3DoF Motion-to-Photon** | <= 15 ms (target <= 10 ms) | <= 16 ms |
| **Focus Tile Glass-to-Glass (LAN)** | <= 35 ms (1080p60) | <= 16 ms (local zero-copy) / <= 30 ms (remote LAN) |
| **Concurrent Active Tiles** | 3–4 tiles (1 focus 1080p60 + 2–3 peripheral 720p15, off-FOV paused) | 4–6 tiles (local + virtual + remote) |
| **Thermal / CPU Budget** | Hardware decode mandatory; zero software H.264 fallback during normal load | < 15% CPU overhead on host laptop |
| **Network Failover Recovery** | <= 3 s automatic reconnect on NIC switch | <= 3 s automatic reconnect on NIC switch |
