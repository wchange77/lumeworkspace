# LumeWorkspace

**Open-source, low-latency multi-source AR spatial workspace & multi-screen hub.**
Bring your Windows, macOS, Linux, Android, and iPhone displays into a single 3DoF spatial arc — powered by a dedicated Linux ARM64 AR box **or** plugged directly into your Windows/macOS computer.

> **中文简介**：LumeWorkspace 是一款**全开源（GPL-3.0-only）**、面向 AR 眼镜硬件的多源空间显示与控制中枢。它以**专用嵌入式 AR 盒子（RK 平台原生 DRM + Vulkan + 3DoF）**为主力形态，同时支持**眼镜直插 Windows / macOS 电脑**，可同时汇聚并操控多台电脑（支持单窗口与虚拟多屏）及手机（Android / iPhone / Miracast）。

---

## Key Capabilities

- **Dual Native Modes, One Shared Core**
  - **Mode 1 — Dedicated AR Box (Primary)**: Pure Rust spatial engine (`DRM/KMS` + `Vulkan` + `3DoF` IMU fusion) with zero browser overhead and hardware-accelerated multi-stream video decode (`RKMPP` → `DMA-BUF`).
  - **Mode 2 — Direct-Plug Windows / macOS**: Plug AR glasses directly into a PC or Mac; capture local screens/virtual displays via zero-copy GPU textures while pulling remote PCs and phones into the same spatial workspace.
- **High-Performance Desktop Remote Core**: Built on [CrossDesk](https://github.com/kunkundi/crossdesk) (`GPL-3.0-only`) and [MiniRTC](https://github.com/kunkundi/minirtc) (`LGPL-3.0-only`) for H.265/AV1 hardware codecs, high refresh rates, audio, clipboard, file transfer, LAN direct connections, and self-hosted relay traversal.
- **Spatial Bandwidth & Thermal Optimization**: Focus-tile full-resolution streaming with peripheral downscaling and automatic out-of-FOV stream pause.
- **True Multi-Device Sources (PC + Mobile)**:
  - Computers (Windows / macOS / Linux): full screen, single-window capture, virtual displays, input coexistence, and multi-NIC failover.
  - Phones: Android screen cast + input control, iPhone broadcast cast + BLE/USB hardware HID control, and zero-install Miracast fallback.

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
│   Dedicated ARM64 Box (Primary)       │       │   Direct-Plug Windows / macOS         │
│   · DRM/KMS direct scanout            │       │   · Native Vulkan / MoltenVK viewport │
│   · MiniRTC + RKMPP DMA-BUF decode    │       │   · Zero-copy local capture + virtual │
│   · Local HID + BLE/ESP hardware HID  │       │     monitors (no loopback encode)     │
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
| `desktop/` | Rebranded LumeWorkspace Desktop host/client (based on CrossDesk `mcp`), single-window capture & multi-NIC resilience | `GPL-3.0-only` |
| `hub/` | Unified pairing, trusted-device registry, self-hosted signaling wrapper, and `TileControlBus` gateway | `GPL-3.0-only` |
| `mobile/` | Mobile cast-source clients (Android cast/control, iOS broadcast extension) | `GPL-3.0-only` |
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
