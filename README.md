# LumeWorkspace

**Open-source, low-latency multi-source AR spatial workspace & multi-screen hub.**
Bring your Windows, macOS, Linux, Android, and iPhone displays into a single 3DoF spatial arc — powered by a flagship Linux AR box (**RK3588 / NUC**), a lightweight **RK3566 Android ARM64** box, or plugged directly into your **Windows / macOS** computer.

> **中文简介**：LumeWorkspace 是一款**全开源（GPL-3.0-only）**、面向 AR 眼镜硬件的多源空间显示与控制中枢。平台定位统一为三轨协同：
> - **旗舰主力**：Linux 盒（RK3588 / NUC，`DRM/KMS` + `Vulkan` + `RKMPP`/`VA-API` `DMA-BUF` 零拷贝）；
> - **轻量兼容**：RK3566 Android ARM64 盒（`MediaCodec` + `AHardwareBuffer` + `Vulkan`）；
> - **并行形态**：Windows / macOS 直插模式（WGC / ScreenCaptureKit 零拷贝），可同时汇聚并操控多台电脑（支持单窗口与虚拟多屏）及手机（Android / iPhone / Miracast）。

> **Status of v0.6.0**: AirPlay video-URL handoff, DLNA casting, Miracast (`Win+K`), Moonlight, real display output on the Linux box and automatic display-layout restore on Windows are **not enabled** in this release. Their protocol code and host tests are in the tree, but the product path is not wired, so they are not offered to users and not part of hardware acceptance. Details, upgrade and rollback notes: [`docs/RELEASE_NOTES_v0.6.0.md`](./docs/RELEASE_NOTES_v0.6.0.md).

---

## Key Capabilities

- **Three Platform Tiers, One Shared Core**
  - **Flagship Primary — Linux AR Box (RK3588 / NUC)**: Pure Rust spatial engine (`DRM/KMS` + `Vulkan` + `3DoF` IMU fusion) with zero browser overhead and hardware-accelerated multi-stream video decode (`RKMPP` / `VA-API` → `DMA-BUF` zero-copy).
  - **Lightweight Compatible — RK3566 Android ARM64 Box**: Native JNI/NDK shell (`MediaCodec` → `AHardwareBuffer` → `Vulkan`) sharing the exact same Contracts 1–6 core for pocket-sized 3-screen surround operation.
  - **Parallel Form Factor — Direct-Plug Windows / macOS**: Plug AR glasses directly into a PC or Mac; capture local screens/virtual displays via zero-copy GPU textures (`WGC` / `ScreenCaptureKit`) while pulling remote PCs and phones into the same spatial workspace.
- **High-Performance Desktop Remote Core**: Built on [CrossDesk](https://github.com/kunkundi/crossdesk) (`GPL-3.0-only`) and [MiniRTC](https://github.com/kunkundi/minirtc) (`LGPL-3.0-only`) for H.265/AV1 hardware codecs, high refresh rates, audio, clipboard, file transfer, LAN direct connections, and self-hosted relay traversal.
- **Spatial Bandwidth & Thermal Optimization**: Focus-tile full-resolution streaming with peripheral downscaling and automatic out-of-FOV stream pause.
- **True Multi-Device Sources (PC + Mobile)**:
  - Computers (Windows / macOS / Linux): full screen, three-platform single-window capture (Windows `WGC`, macOS `ScreenCaptureKit`, Linux `xdg-desktop-portal` + `PipeWire` `DMA-BUF`), MIT `Virtual-Display-Driver` virtual displays, unified `hidapi` Direct-Plug 3DoF IMU, input coexistence, and multi-NIC failover.
  - Phones: zero-install `box/airplay` (iOS Mirroring/Audio), `box/scrcpy` (Android single-app virtual display + UHID), plus the lightweight **Lume Companion App** (`mobile/android`, `ios/LumeCast`) for QR pairing, wireless touchpad/keyboard remote, URL/Wi-Fi push, and fallback casting.

---

## Architecture Overview

```text
                ┌───────────────────────────────────────────────────────┐
                │          LumeWorkspace Spatial Core (Shared)          │
                │   box/crates/glasses (3DoF IMU)                       │
                │   box/crates/scene   (Arc Layout · Cursor · Pacer)    │
                │   box/crates/render  (Vulkan · DRM / Win32 / Metal)   │
                └───────────────────────────┬───────────────────────────┘
                                            │
            ┌───────────────────────────────┴───────────────────────────────┐
            ▼                                                               ▼
┌───────────────────────────────────────┐       ┌───────────────────────────────────────┐
│   Flagship Linux Box (RK3588 / NUC)   │       │   Direct-Plug Windows / macOS         │
│   · DRM/KMS + Vulkan direct scanout   │       │   · Native Vulkan / MoltenVK viewport │
│   · RKMPP / VA-API DMA-BUF decode     │       │   · Zero-copy WGC / ScreenCaptureKit  │
│   (Lightweight compat: RK3566 Android │       │     local + virtual displays          │
│    MediaCodec + AHardwareBuffer + VK) │       │                                       │
└───────────────────┬───────────────────┘       └───────────────────┬───────────────────┘
                    └───────────────────────┬───────────────────────┘
                                            ▼
                   ┌─────────────────────────────────────────────────┐
                   │   Unified Hub & Control Plane (hub/)            │
                   │   · Single 6-digit pairing & trusted-key store  │
                   │   · Self-hosted signaling + LAN multi-NIC mesh  │
                   │   · Focus QoS & off-screen stream pause bus     │
                   └──────────────┬───────────────────┬──────────────┘
                                  ▼                   ▼
                   ┌─────────────────────────┐ ┌─────────────────────────┐
                   │ LumeWorkspace Desktop   │ │ Mobile & Hardware Cast  │
                   │ (CrossDesk GPL-3.0 base)│ │ (Android / iOS /        │
                   │ Win / macOS / Linux     │ │  Miracast / ESP-HID)    │
                   └─────────────────────────┘ └─────────────────────────┘
```

---

## Repository Layout

| Path | Role | License |
| :--- | :--- | :--- |
| `box/` | Rust spatial workspace core: `glasses` (3DoF), `scene` (layout/pacer), `render` (Vulkan/DRM), `miracast`, `localinput` | `GPL-3.0-only` |
| `rtc/` | MiniRTC transport engine fork + Linux ARM64 hardware decode (`RKMPP`) bridge | `LGPL-3.0-only` / `GPL-3.0-only` |
| `direct/` | Direct-Plug zero-copy capture (`WGC`/`ScreenCaptureKit`/`xdg-desktop-portal`+`PipeWire`), cross-platform single-window catalog, and unified `hidapi` 3DoF IMU | `GPL-3.0-only` |
| `desktop/` | Rebranded LumeWorkspace Desktop host/client (based on CrossDesk `mcp`), MIT `Virtual-Display-Driver` integration, single-window capture & multi-NIC resilience | `GPL-3.0-only` |
| `hub/` | Unified pairing, trusted-device registry, self-hosted signaling wrapper, and `TileControlBus` gateway | `GPL-3.0-only` |
| `mobile/` | Lightweight **Lume Companion App** (QR pairing, wireless touchpad/keyboard remote, URL/Wi-Fi push, and fallback cast bridges when `scrcpy`/`AirPlay` are unavailable) | `GPL-3.0-only` |
| `hw/` | Physical hardware HID bridges (ESP32 BLE/USB HID firmware) | `GPL-3.0-only` |
| `docs/` | [Architecture](./docs/ARCHITECTURE.md) · [Frozen Contracts](./docs/CONTRACTS.md) · [Branding Spec](./docs/BRANDING_SPEC.md) | `GPL-3.0-only` |
| `tools/` | Public hygiene scanner (`audit-public.sh`), branding verification, and CI build scripts | `GPL-3.0-only` |

---

## Quick Verification

```bash
# 1. Public hygiene & GPL-3.0 license gate
./tools/audit-public.sh

# 2. RTC C11 FrameIngress bounded pool tests (ASan + UBSan)
cmake -S rtc -B rtc/build -DLUME_RTC_ENABLE_SANITIZERS=ON && cmake --build rtc/build && ctest --test-dir rtc/build --output-on-failure

# 3. Box pure-Rust 3DoF Pose & Spatial Scene tests
(cd box && cargo test --workspace)

# 4. Hub Go control-plane, pairing, failover & TileControlBus race tests
(cd hub && go test -race ./...)

# 5. Desktop CrossDesk branding automation tests
python3 -m unittest discover -s desktop/scripts -v
```

---

## Roadmap

- [x] **M0 — Repository Foundation & Contracts**: Open-source scaffolding, GPL-3.0 compliance, and frozen cross-module interface contracts (`docs/CONTRACTS.md`).
- [x] **M1-Core — Architecture Decisions & Verified Core Modules**: `ADR-001` (`rtc/` `FrameIngress` C11 pool), `ADR-002` (`box/` Rust `lume-pose` + `lume-scene`), `hub/` zero-trust pairing / multi-NIC failover / `TileControlBus`, `desktop/` automated CrossDesk rebranding + CI pipeline.
- [ ] **M1-Host — LumeWorkspace Desktop Binary Packages**: Apply branding & single-window / virtual-display enhancements onto upstream CrossDesk and ship Win/macOS/Linux installers.
- [ ] **M2 — ARM64 Box Zero-Copy Pipeline**: `MiniRTC` + `RKMPP` hardware decode into `DMA-BUF` → `Vulkan` spatial rendering with 3DoF stabilization and out-of-FOV pause.
- [ ] **M3 — Direct-Plug Win/Mac Spatial Mode**: Cross-platform HID 3DoF backend, native local GPU capture, and Windows virtual multi-display support.
- [ ] **M4 — Unified Multi-Source Release**: Single-window desktop capture, Android/iPhone/Miracast tiles, ESP/BLE hardware HID, and public binary releases.

---

## License & Upstream Attribution

LumeWorkspace is licensed under the **GNU General Public License v3.0 (`GPL-3.0-only`)**. See [LICENSE](./LICENSE) and [THIRD_PARTY_NOTICES.md](./THIRD_PARTY_NOTICES.md).

Based on [CrossDesk](https://github.com/kunkundi/crossdesk) (Copyright (c) 2026 JUNKUN DI, `GPL-3.0-only`) and [MiniRTC](https://github.com/kunkundi/minirtc) (`LGPL-3.0-only`).
