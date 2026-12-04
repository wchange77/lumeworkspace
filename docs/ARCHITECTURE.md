# LumeWorkspace Architecture

## 1. Design Principles

1. **Hardware-First Performance**: No browser wrapper on the AR box. Video decode goes straight into GPU textures (`DMA-BUF` on flagship RK3588 / NUC Linux boxes, `AHardwareBuffer` on lightweight RK3566 Android ARM64 boxes, `DXGI` / `IOSurface` on direct-plug desktop) and out through native `Vulkan` (`DRM/KMS` on Linux, `ANativeWindow` on Android, native `Win32`/`Metal` surfaces on desktop).
2. **One Core, Three Platform Tiers**:
   - **Flagship Primary — Linux AR Box (RK3588 / NUC)**: Native `DRM/KMS` + `Vulkan` + `RKMPP` / `VA-API` `DMA-BUF` zero-copy decode with full offline SoftAP, Miracast WFD, USB ADB `scrcpy`, and HDMI-RX/UVC capture.
   - **Lightweight Compatible — RK3566 Android ARM64 Box**: Pocket-sized ARM64 box running `MediaCodec` + `AHardwareBuffer` + `Vulkan` behind the exact same Contracts 1–6 core.
   - **Parallel Form Factor — Direct-Plug Windows / macOS**: Plug glasses straight into a laptop/desktop; render local monitors (plus virtual displays) via zero-copy WGC / ScreenCaptureKit capture alongside remote devices in the same 3DoF space.
3. **Strict Boundary Isolation**:
   - Hardware-specific optical/IMU protocols and vendor codecs sit behind stable C/Rust traits (`PoseProvider`, `FrameIngress`).
   - Open-source application layers never depend on NDA-encumbered vendor blobs at compile time.
4. **Upstream-Friendly Rebranding**: CrossDesk and MiniRTC modifications stay isolated in thin branding/extension layers so upstream codec, OS capture, and security fixes remain easy to merge.

---

## 2. Data & Control Planes

### 2.1 Video & Audio Plane (Low Latency)

- **Remote Desktop → AR Box (Flagship Primary: Linux RK3588 / NUC)**: `LumeWorkspace Desktop` / `MiniRTC` → hardware decoder (`RKMPP` `librockchip_mpp.so` dynamic-only on RK3588, `VA-API` on NUC) → `DMA-BUF` (`LUME_HANDLE_DMABUF_FD`) → `box/crates/render` Vulkan (`VK_KHR_sampler_ycbcr_conversion`) → direct `DRM/KMS` scanout.
- **Remote Desktop → AR Box (Lightweight Compatible: RK3566 Android ARM64)**: `LumeWorkspace Desktop` encodes H.265/H.264/AV1 via hardware encoder → `MiniRTC` SRTP transport → Android `MediaCodec` hardware decoder → `AHardwareBuffer` (`LUME_HANDLE_AHARDWAREBUFFER`) → `box/crates/render` Vulkan external memory texture (`VK_ANDROID_external_memory_android_hardware_buffer`) → `ANativeWindow` (`VK_KHR_android_surface`).
- **Local PC/Mac/Linux → Direct-Plug Glasses (Parallel Form Factor)**: Windows Graphics Capture (`WGC` / `DXGI`), macOS `ScreenCaptureKit` (`IOSurface`), or Linux `xdg-desktop-portal` + `PipeWire` (`DMA-BUF`) — supporting full displays, MIT `Virtual-Display-Driver` virtual monitors, and single-window capture (`direct/`) → zero-copy texture import into `box/crates/render` (no loopback encode/decode).
- **Mobile → AR Box / Desktop**:
  - Primary zero-install / off-screen paths: `box/scrcpy` (Android single-app virtual display + UHID without Accessibility), `box/airplay` (iOS AirPlay Mirroring + Video URL + AAC/ALAC audio), and `box/miracast` / `box/stream` (DLNA).
  - Lightweight **Lume Companion App** (`mobile/android`, `ios/LumeCast`): QR/6-digit pairing, wireless touchpad/keyboard remote, stream URL & Wi-Fi credential push, and lightweight fallback `MediaProjection` / `ReplayKit` broadcast when ADB/AirPlay is unavailable (no overlapping heavy virtual-display/recording features).

### 2.2 Spatial 3DoF & Rendering Plane

- `box/crates/glasses` and `direct/include/lume_direct_imu.h` ingest high-frequency (>= 200 Hz, 500 Hz default) USB HID IMU packets (`hidraw` / dynamically loaded `hidapi` across flagship Linux RK3588/NUC boxes and Windows/macOS/Linux direct-plug; Android USB Host API on lightweight RK3566 Android boxes) using generic profile-driven parsers (zero hardcoded VID/PIDs), apply stationary zero-bias calibration and 6-axis Mahony fusion, and publish predicted Contract 2 `LumePoseSample` frames with smooth <= 1 frame recenter.
- `box/crates/scene` (pure Rust, `#![forbid(unsafe_code)]`) computes curved arc tile transforms, gaze/pointer ray intersection, smooth focus zoom, and per-tile visibility flags.
- `box/crates/render` composites all active tile textures onto curved quads using Vulkan and commits directly to the glasses display with strict frame pacing.

### 2.3 Unified Control Plane (`hub/`)

- **Single Pairing Flow**: A single 6-digit one-time pairing code establishes mutual cryptographic device trust (long-term public key registry) across both the desktop signaling layer and mobile cast bridges.
- **Multi-NIC Resilience**: Hosts maintain prioritized endpoint tables (wired Ethernet first, Wi-Fi fallback, self-hosted relay last) with automatic fast reconnection on link flaps.
- **Dynamic QoS & Thermal Control**: `scene` notifies `hub/` which tile is focused, peripheral, or outside the user's FOV. `hub/` translates this into DeskHub/MiniRTC bitrate/FPS targets and pause/resume commands.

---

## 3. Performance Budgets (Target Acceptance Criteria)

| Metric | Flagship Linux Box (RK3588 / NUC) | Lightweight RK3566 Android Box | Direct-Plug Win / macOS |
| :--- | :--- | :--- | :--- |
| **3DoF Motion-to-Photon** | <= 12 ms (target <= 10 ms) | <= 15 ms (target <= 10 ms) | <= 16 ms |
| **Focus Tile Glass-to-Glass (LAN)** | <= 30 ms (1080p60 / 4K60) | <= 35 ms (1080p60) | <= 16 ms (local zero-copy) / <= 30 ms (remote LAN) |
| **Concurrent Active Tiles** | 3–6 tiles (1080p60 / 4K60, off-FOV paused) | 3–4 tiles (1 focus 1080p60 + 2–3 peripheral 720p15, off-FOV paused) | 4–6 tiles (local + virtual + remote) |
| **Thermal / CPU Budget** | Hardware `RKMPP`/`VA-API` `DMA-BUF` decode mandatory | Hardware `MediaCodec` `AHardwareBuffer` decode mandatory | < 15% CPU overhead on host laptop |
| **Network Failover Recovery** | <= 3 s automatic reconnect on NIC switch | <= 3 s automatic reconnect on NIC switch | <= 3 s automatic reconnect on NIC switch |
