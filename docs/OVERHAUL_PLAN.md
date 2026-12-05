# LumeWorkspace Multi-Box Open-Source Overhaul Plan (RK3566 / NUC / RK3588)

> **License**: `GPL-3.0-only` · **Baseline**: Built on top of merged PR #87 (USB HID 3DoF, live AirPlay GOP, auto H.264/H.265 decode), PR #88 (Android client identity rotation on forget + atomic enrollment), and PR #89 (pure OLED black void, 2D 1080p default, permanent 3-screen 80% surround cockpit).
>
> **Core Goal**: Without rewriting the existing 3DoF spatial engine (`box/`), zero-copy decode pool (`rtc/`), or zero-trust control plane (`hub/`), align our three platform tiers — **Flagship Primary: Linux Box (`RK3588` ARM64 / `NUC` x86_64, `DRM/KMS` + `Vulkan` + `RKMPP`/`VA-API` `DMA-BUF`)**, **Lightweight Compatible: `RK3566` Android ARM64 Box (`MediaCodec` + `AHardwareBuffer` + `Vulkan`)**, and **Parallel Form Factor: Windows / macOS Direct-Plug (`WGC` / `ScreenCaptureKit` zero-copy)** — around a pluggable open-source ingress-adapter architecture delivering:
> 1. **100% Box-Button Operability** (keyboard/mouse optional accessories only);
> 2. **4-Path Offline / Zero-Router Casting** (100% offline, zero cloud dependency);
> 3. **Zero-Install OS-Native Casting** (AirPlay, Miracast WFD/MS-MICE, DLNA) with in-glasses Accept/Reject consent;
> 4. **App-Level Virtual Display / Single-Window Casting** (`scrcpy` `--new-display --start-app`, Win WGC, macOS ScreenCaptureKit, Linux PipeWire);
> 5. **Direct Protocol Video Ingestion** (RTSP, RTMP, SRT, WebRTC WHIP/WHEP, HLS, MPEG-TS, Moonlight) + Multi-Screen Low-Latency Audio.

---

## 1. Locked Product & Architectural Baseline

| Dimension | Locked Decision | Engineering Consequence |
| :--- | :--- | :--- |
| **Target Box Hardware** | **Flagship Primary**: Linux Box (**RK3588** ARM64 / **NUC** x86_64, `DRM/KMS` + `Vulkan` + `RKMPP`/`VA-API` `DMA-BUF`); **Lightweight Compatible**: **RK3566** Android ARM64 (`MediaCodec` + `AHardwareBuffer` + `Vulkan`); **Parallel Form Factor**: Windows / macOS Direct-Plug (`WGC` / `ScreenCaptureKit` zero-copy) | Share one `Contract 1–6` core, adapter lifecycle spec, and button state machine; keep OS differences in thin Display/Decode/Wi-Fi/Input HALs |
| **Button-Only Full Control** | **All core box operations doable without keyboard/mouse** | Unified `BoxAction` abstraction: RK3566 maps onboard D-pad + function keys (`adc-key2s` + `adc-keys`); NUC/RK3588 map BT remote / air-mouse / GPIO keys + LAN web-remote fallback; stream URLs and Android app selection stay **100% on-box** (auto-discovery + favorites + on-screen D-pad keyboard) |
| **Two-Layer Button State Machine** | Default **`BoxNav`** ↔ press Confirm to enter **`TileControl`** | `BoxNav` controls tile focus, zoom, HUD menu, 3DoF recenter, and volume; `TileControl` forwards inputs to the focused device; short-press **Menu** or 1 s long-press **Back** always reclaims box control and emits `release_all` |
| **3-Screen Surround & FIFO Eviction** | Default permanent **Left / Center / Right** surround tiles (expandable to 6); **when all 3 slots are full, a new accepted source automatically evicts the earliest (FIFO #1) source** | Monotonic `attached_at` slot tracking; eviction emits `input.release_all` + `source.evict` cleanly before attaching the newcomer; HUD supports 3-screen / single-screen focus-zoom / swap / manual close |
| **Zero-Install Consent Gate** | In-glasses **Accept / Reject** card (box Confirm to allow; optional "Remember device") | Protects AirPlay, Miracast, DLNA, and LAN stream pushes on shared Wi-Fi while allowing 1-click reconnect for remembered devices |
| **Offline / Zero-Router Casting** | **4-path offline matrix**, zero internet/STUN/cloud requirement | (1) Box 5 GHz offline SoftAP; (2) Wired USB/Ethernet (`scrcpy` USB / RNDIS, iPhone `ipheth`/`usbmuxd`, PC Ethernet IPv4LL `169.254.0.0/16` + mDNS); (3) Physical UVC / RK3588 HDMI-RX capture + ESP32-S3 TinyUSB HID; (4) Direct-Plug PC mode |
| **Desktop Casting Strategy** | **Dual-track**: keep `CrossDesk + MiniRTC` (1-click pairing, single-window, MIT virtual display) + add `moonlight-common-c` receiver plugin for `Sunshine` hosts | Zero-config office workflow via LumeWorkspace Desktop plus high-refresh low-latency compatibility for existing Sunshine hosts |
| **Mobile App Strategy (D4)** | **Converged**: shrink `mobile/android` & `ios/LumeCast` into the lightweight **Lume Companion App** (QR pairing, wireless touchpad/keyboard remote, URL/Wi-Fi push, lightweight fallback cast); keep heavy off-screen Android single-app virtual display + UHID exclusively in **`box/scrcpy/`** (`scrcpy-server`, `Apache-2.0`) and native iOS mirroring/Video URL/audio in **`box/airplay/`** | Eliminates duplicated mobile screen-recording/virtual-display stacks; keeps companion apps lean and focused on ergonomics alongside zero-install box adapters |
| **Multi-Screen Audio** | Default **Follow Focused Tile**, 1-click menu switch to **Mix All** or **Lock to Tile** | Unified 48 kHz stereo low-latency PCM/Opus mixer (`AAudio` on RK3566, `PipeWire`/`ALSA` on NUC/RK3588) |

---

## 2. Unified Pluggable Architecture

Every external open-source component runs behind an isolated **Ingress Adapter** (`isolation: "separate_process"`) that speaks **only** the frozen interfaces in [CONTRACTS.md](./CONTRACTS.md):
- **Video**: `Contract 1` (`LAU1` / `FrameIngress` v0.3 / ABI v2 zero-copy `DMA-BUF` / `AHardwareBuffer` / `DXGI` / `IOSurface` with explicit `media_pts_us`);
- **3DoF Pose**: `Contract 2` (`PoseProvider` >= 200 Hz);
- **Control, Consent, Eviction & Concurrency**: `Contract 3` (`TileControlBus` NDJSON v1 / v0.3 with `auth_strength` grading and `state_rev` / `base_rev` optimistic concurrency);
- **Audio & Latency Sync**: `Contract 5` (`LumeAudioFrame` 48 kHz stereo PCM/Opus + `LumeTileLatencyReport`);
- **Adapter Isolation & On-Demand Lifecycle**: `Contract 6` (`AdapterLifecycle` & `adapter.heartbeat`).

```mermaid
flowchart TB
    subgraph Sources["Multi-Platform Sources (LAN / Offline AP / Wired USB-Eth / HDMI-UVC)"]
        S_PC["Windows / macOS / Linux<br/>CrossDesk Single-Window & Virtual Display / Sunshine / Win+K / RDP-VNC"]
        S_AND["Android Phones<br/>scrcpy Virtual App Display & UHID / LumeCast / Miracast / DLNA"]
        S_IOS["iPhone / iPad / Mac<br/>AirPlay Mirroring & Video / LumeCast iOS / ipheth USB"]
        S_STR["Direct Video Streams & Capture<br/>RTSP / RTMP / SRT / WHIP / HLS / MPEG-TS / UVC & HDMI-RX"]
    end

    subgraph Adapters["Pluggable Open-Source Ingress Adapters (GPL-3.0-only Compatible)"]
        A_AIR["box/airplay<br/>UxPlay (Mirroring + Video URL + Audio)"]
        A_SCR["box/scrcpy<br/>Thin scrcpy-server Client (Virtual Display + UHID)"]
        A_STR["box/stream<br/>MediaMTX + DLNA DMR + FFmpeg HW Demux/Pull"]
        A_MIR["box/miracast<br/>MiracleCast (Linux WFD) + MS-MICE"]
        A_MNL["box/moonlight & remote<br/>moonlight-common-c / optional FreeRDP & VNC"]
        A_CAP["box/capture<br/>V4L2 UVC / RK3588 HDMI-RX Zero-Copy"]
    end

    subgraph Core["Shared LumeWorkspace Core (RK3566 / NUC / RK3588)"]
        HUB["hub/ Zero-Trust Control Plane & TileControlBus v0.3<br/>6-Digit PAKE · Consent Gate · 3-to-6 Tile FIFO Scheduler · Offline NetMode"]
        RTC["rtc/ LAU1 & FrameIngress Decode Pool<br/>Auto H.264/H.265/AV1 · Off-FOV Pause"]
        BOX["box/ Rust 3DoF Spatial Compositor & Button State Machine<br/>3-Screen Surround · Focus Zoom · On-Box HUD/OSK · Multi-Screen Audio"]
    end

    subgraph HAL["Thin Box Platform HALs & Input Output"]
        H_3566["RK3566 Android Box<br/>MediaCodec+AHB / Vulkan / Onboard Keys / Android Hotspot"]
        H_NUC["NUC x86_64 Linux Box<br/>VA-API+DMA-BUF / Vulkan DRM-KMS / BT+Web Remote / hostapd"]
        H_3588["RK3588 ARM64 Linux Box<br/>RKMPP+DMA-BUF / Vulkan DRM-KMS / HDMI-RX / GPIO+BT+Web Remote"]
        H_OUT["Unified Control Output<br/>scrcpy UHID / CrossDesk & Moonlight / Deskflow / ESP32-S3 TinyUSB"]
    end

    S_PC --> A_MNL & A_MIR & HUB
    S_AND --> A_SCR & A_MIR & A_STR & HUB
    S_IOS --> A_AIR & A_STR & HUB
    S_STR --> A_STR & A_CAP

    A_AIR & A_SCR & A_STR & A_MIR & A_MNL & A_CAP -->|"LAU1 / FrameIngress"| RTC
    A_AIR & A_SCR & A_STR & A_MIR & A_MNL & A_CAP <-->|"TileControlBus v0.3"| HUB
    HUB <--> BOX
    RTC --> BOX
    BOX --> H_3566 & H_NUC & H_3588
    HUB --> H_OUT
```

---

## 3. Three-Box Hardware Capability Matrix

| Subsystem | RK3588 (ARM64 Linux · Flagship Primary) | NUC (x86_64 Linux · Flagship Primary) | RK3566 (Android ARM64 · Lightweight Compatible) |
| :--- | :--- | :--- | :--- |
| **Display & 3DoF** | Vulkan direct `DRM/KMS` + `hidapi`/`hidraw` IMU | Vulkan direct `DRM/KMS` + `hidapi`/`hidraw` IMU | Vulkan + `SurfaceView` (2D 1080p default / SBS toggle) + Android USB Host HID IMU |
| **Zero-Copy Decode** | `RKMPP` -> `DMA-BUF` -> Vulkan | `FFmpeg VA-API` -> `DMA-BUF` -> Vulkan | `MediaCodec` -> `AHardwareBuffer` -> Vulkan |
| **Button-Only Input** | BT remote / 2.4 GHz air-mouse / GPIO keys + LAN web-remote fallback | BT remote / 2.4 GHz air-mouse / GPIO keys + LAN web-remote fallback | Onboard D-pad (`adc-key2s`) + function keys (`adc-keys`: Menu/Back/Home/Vol/Record) |
| **Zero-Install Cast** | AirPlay + DLNA + **MiracleCast (Wi-Fi Direct)** + MS-MICE | AirPlay + DLNA + **MiracleCast (Wi-Fi Direct)** + MS-MICE | AirPlay (`UxPlay`) + DLNA + MS-MICE (LAN `Win+K`) |
| **`scrcpy` App Casting** | USB ADB + Wireless ADB | USB ADB + Wireless ADB | Wireless ADB (primary) + free USB Host port |
| **Offline Paths** | `hostapd` 5 GHz SoftAP + Ethernet `169.254.0.0/16` + USB phone + **native HDMI-RX** / UVC capture | `hostapd` 5 GHz SoftAP + Ethernet `169.254.0.0/16` + USB phone (`scrcpy`/`ipheth`) + UVC capture | Android 5 GHz hotspot + free USB Host + LAN |
| **Physical HID** | ESP32-S3 TinyUSB CDC+HID | ESP32-S3 TinyUSB CDC+HID | ESP32-S3 TinyUSB CDC+HID |
| **Concurrent Budget** | 3-6x 1080p60 / 4K60 | 3-6x 1080p/4K60 | 3x 1080p (focus 60 fps, peripheral 15-30 fps, off-FOV paused) |

> **Parallel Form Factor (Windows / macOS Direct-Plug)**: Plug AR glasses directly into a Windows PC or Mac using native `WGC` (`DXGI`) / `ScreenCaptureKit` (`IOSurface`) zero-copy local capture alongside the exact same `hub/` and `box/crates/` spatial core.

> **Single-Radio Wi-Fi Constraint**: Single-chip Linux Wi-Fi adapters often cannot run 5 GHz SoftAP and Wi-Fi Direct Miracast simultaneously. `hub/netmode` enforces an explicit mutually exclusive mode switch (`External Wi-Fi` / `Offline 5 GHz AP` / `Miracast P2P` / `Wired Only`), and automatically unlocks concurrency when a second driverless USB Wi-Fi NIC is attached.

---

## 4. Core Subsystem Designs

### 4.1 Unified Button Abstraction & On-Box UI Closure

```mermaid
stateDiagram-v2
    [*] --> BoxNav: Boot directly into 3-screen workspace

    BoxNav --> HudMenu: Short-press MENU
    HudMenu --> BoxNav: Short-press MENU or BACK

    BoxNav --> TileControl: Press CONFIRM on focused tile
    TileControl --> BoxNav: Short-press MENU or 1s long-press BACK (emits release_all)

    BoxNav --> ConsentCard: Incoming zero-install cast request
    TileControl --> ConsentCard: Incoming request (pauses forwarding)
    ConsentCard --> BoxNav: CONFIRM (Allow) / BACK (Deny)

    HudMenu --> OnScreenKeyboard: Enter stream URL or Wi-Fi passphrase
    OnScreenKeyboard --> HudMenu: Confirm / Cancel
```

- **Logical `BoxAction` mapping**:
  - `NAV_UP/DOWN/LEFT/RIGHT`: RK3566 `KEY_UP/DOWN/LEFT/RIGHT` · Linux BT/GPIO D-pad.
  - `CONFIRM`: RK3566 `KEY_SELECT` · Linux `KEY_ENTER`/`KEY_OK`.
  - `BACK` (short / 1 s long): RK3566 `KEY_BACK` · Linux `KEY_BACK`/`KEY_ESC`.
  - `MENU_TOGGLE`: RK3566 `KEY_MENU` · Linux `KEY_MENU`.
  - `RECENTER_3DOF`: RK3566 `KEY_RECORD` (short-press) · Linux `KEY_HOME` / recenter key.
  - `VOLUME_UP/DOWN`: `KEY_VOLUMEUP/DOWN` (with Menu+Vol or HUD slider for workspace zoom).
  - `HOME_WORKSPACE`: `KEY_HOMEPAGE` (returns to 3-screen overview).
- **On-Box HUD Top-Level Menu (6 items, 100% D-pad navigable)**:
  1. **Screens**: slot status, swap slot, single-screen zoom toggle, close tile, 3-screen / 6-screen switch.
  2. **Pairing & Trust**: open 6-digit PAKE window, manage remembered zero-install devices, revoke trust.
  3. **Android App Cast (`scrcpy`)**: list USB/wireless ADB phones -> fetch installed apps -> launch `--new-display --start-app` into free/FIFO slot.
  4. **Streams & Favorites (`box/stream`)**: auto-discovered LAN streams (MediaMTX / DLNA / Sunshine), saved favorites, and **on-screen D-pad keyboard** with quick-prefix keys (`rtsp://`, `rtmp://`, `srt://`, `http://`, `:554/`, `:8554/`).
  5. **Network & Offline Mode**: switch External Wi-Fi (with on-box Wi-Fi picker + OSK) / 5 GHz Offline AP (shows SSID + passphrase) / Miracast Direct / Wired Only.
  6. **Display, Audio & Protocols**: 2D/3D SBS toggle, zoom, 3DoF recenter, audio routing (`focus` / `mix_all` / `lock`), zero-install protocol toggles.

### 4.2 Contract 3 v0.3 Extensions & FIFO Slot Scheduler

Additive, v0.1-compatible NDJSON extensions in [CONTRACTS.md](./CONTRACTS.md):
- `source.request` (adapter -> box HUD): `{v:1, type:"source.request", req_id, protocol, peer_id, label}` -> triggers Accept / Reject / Remember card.
- `source.decision` (box HUD -> hub): `{v:1, type:"source.decision", req_id, action:"allow|allow_remember|deny"}`.
- `source.evict` (hub -> adapter): notifies the earliest-attached source (`min(attached_at)`) when a 4th active source triggers FIFO eviction on a full 3-screen workspace; hub emits `input.release_all` first so no keys stick.
- `audio.route` (box HUD <-> hub): `{v:1, type:"audio.route", mode:"focus|mix_all|lock", tile_id}`.
- Expanded `tile.upsert.kind`: `desktop | android | ios | miracast | local | scrcpy | stream | dlna | moonlight | capture | rdp | vnc`.

### 4.3 Open-Source Adapter Matrix (All `GPL-3.0-only` Compatible)

| Module Path | Upstream Project | License | Role |
| :--- | :--- | :--- | :--- |
| `box/airplay/` *(upgrade)* | [FDH2/UxPlay](https://github.com/FDH2/UxPlay) + `libplist` + `OpenSSL` | `GPL-3.0-or-later` / `LGPL-2.1+` / `Apache-2.0` | Existing AirPlay Mirroring + add AirPlay Video URL handoff to `box/stream/` and AAC/ALAC audio |
| `box/scrcpy/` *(new)* | [Genymobile/scrcpy](https://github.com/Genymobile/scrcpy) (`scrcpy-server` v3.x+) | `Apache-2.0` | Thin C/Rust client driving `scrcpy-server`: `--new-display --start-app`, UHID mouse/keyboard, Opus audio, screen-off, raw stream -> `LAU1` |
| `box/stream/` *(new)* | [bluenviron/mediamtx](https://github.com/bluenviron/mediamtx) + FFmpeg + [Macast](https://github.com/xfangfang/Macast)/[gmrender-resurrect](https://github.com/hzeller/gmrender-resurrect) | `MIT` / `LGPL-2.1+` / `GPL-3.0` | RTSP/RTMP/SRT/WHIP/WHEP/HLS/MPEG-TS gateway + DLNA DMR receiver + FFmpeg HW demux/pull -> `LAU1` |
| `box/miracast/` *(new)* | [albfan/miraclecast](https://github.com/albfan/miraclecast) + MS-MICE ([AirShow](https://github.com/zitlem/AirShow) reference) | `LGPL` / `GPL-3.0` | Linux Wi-Fi Direct Miracast Sink + 3-box LAN MS-MICE (`Win+K` without Wi-Fi switch) |
| `box/moonlight/` *(new)* | [moonlight-common-c](https://github.com/moonlight-stream/moonlight-common-c) (for [Sunshine](https://github.com/LizardByte/Sunshine)) | `GPL-3.0` | High-refresh low-latency PC client into any tile |
| `box/capture/` *(new)* | Linux `V4L2` + `DMA-BUF` + existing `hw/esp-hid` (TinyUSB) | `GPL-3.0-only` / `MIT` | UVC capture dongles & RK3588 native HDMI-RX zero-copy + automatic ESP32-S3 HID binding |
| `desktop/` & `direct/` *(upgrade)* | [Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) + [hidapi](https://github.com/libusb/hidapi) + `xdg-desktop-portal`/`PipeWire` + optional [FreeRDP](https://github.com/FreeRDP/FreeRDP)/[libvncserver](https://github.com/LibVNC/libvncserver)/[Deskflow](https://github.com/deskflow/deskflow) | `MIT` / `GPL-3.0` / `LGPL-2.1+` / `Apache-2.0` / `GPL-2.0+` | Sole default MIT virtual display provider (closed-source driver removed), Win/macOS/Linux single-window capture, unified Direct-Plug 3DoF via `hidapi` |

**Explicit Compliance Exclusions**:
- **Never** statically link Apple `mDNSResponder` source (`APSL-2.0` is GPL-incompatible): use OS Bonjour / Android `NsdManager` / Linux `Avahi` (`LGPL`) / Rust `mdns-sd` (`MIT/Apache-2.0`).
- **Never** bundle legacy unmaintained stacks (`shairplay`, `Platinum`, `ijkplayer`, `ACE`, monolithic `Kodi`, Qt/Electron shells).
- **Commercial shipping gate**: closed-source `usbmmidd_v2` has been removed in Phase 5 (`desktop/extensions/VDD_MIT_PIN.txt` + `tools/audit-public.sh` commercial clearance gate) and [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md) documents MIT `VirtualDrivers/Virtual-Display-Driver`.
- **Platform honesty**: encrypted Google Cast requires hardware attestation certs (unsupported in pure OSS receivers); iOS sandbox disallows arbitrary background virtual-display app casting (video apps use AirPlay/DLNA URL cast, general UI uses mirroring); non-root Android apps are limited to OS `LocalOnlyHotspot` and first-time USB Host permission prompts, whereas Linux boxes (`hostapd`/`hidraw`) and provisioned dev/root Android boxes support fixed-SSID 5 GHz SoftAP and unattended USB policies.
- **Clean-room protocol hygiene**: never copy proprietary/decompiled vendor code or opaque capability blobs; implement Miracast capability negotiation strictly from the public Wi-Fi Display specification (Table 6-1 standard resolution/FPS bitmaps) and Microsoft's public `[MS-MICE]` specification.

### 4.4 Architectural Hardening Guardrails (Phase 1–4 Mandatory)

To prevent multi-protocol sprawl, RK3566 single-VPU overload, local TCP head-of-line delay, A/V lip-sync drift, and control-plane split-brain across Waves 2–4, every subsystem MUST enforce four guardrails:

1. **Unified `CLOCK_MONOTONIC` Audio PTS & Latency-Compensated A/V Sync (`box/audio/`)**:
   - Android backend targets low-latency `AAudio` MMAP (`google/oboe`-style lock-free SPSC ring buffer + `CLOCK_MONOTONIC` output timestamping); Linux backend targets `PipeWire`'s unified media clock graph.
   - Define a lightweight `AudioFrame` PTS contract in `CLOCK_MONOTONIC` microseconds alongside per-tile renderer presentation latency (`decode_to_present_us`) reported to the mixer, using subtle drift-free resampling to keep lip-sync aligned across AirPlay, `scrcpy`, DLNA, and RTSP.
2. **`hub/` Single Source of Truth, On-Demand Adapters & Dual-Fence Reclamation**:
   - `hub/` is the **sole authoritative state machine** for surround slot assignments, active focus, remembered zero-install peers, and audio routing; `box/crates/scene` and Android/Linux HUDs act strictly as declarative projections and intent emitters (converging Phase 0's local AirPlay consent path into the unified `hub` `source.request`/`source.decision` flow).
   - Non-core ingress adapters (`box/miracast`, `box/stream` MediaMTX/DLNA, `box/moonlight`, optional `rdp`/`vnc`) MUST run **on-demand** (started when enabled/discovered and shut down when idle) to keep zero idle memory/port footprint on 4 GB RK3566 devices.
   - Tile and decoder slot reclamation MUST enforce a **dual-condition fence** (`BUS_EVICTED` **and** `RENDER_FRAMES_RELEASED`) before destroying native handles (`AHardwareBuffer`/`DMA-BUF`), preventing dangling-handle races during FIFO preemption or teardown.
3. **Receiver-Side Local QoS Shedding & Bounded Latest-GOP Video IPC (`rtc/`)**:
   - Because zero-install protocols (AirPlay, DLNA, RTSP, Miracast, capture) ignore `tile.qos`, `rtc/` MUST perform receiver-side NALU-level shedding: `hidden` tiles pause hardware decoder feed (retaining SPS/PPS/VPS and resuming cleanly on the next IDR); `peripheral` tiles drop non-reference frames and cap Vulkan submission cadence (e.g., 15 fps). On RK3566 single-VPU multi-tile sessions, capability negotiation defaults to 720p30 per peripheral/multi-screen tile and steps up to 1080p60 on single-screen focus zoom.
   - Replace unbounded loopback TCP buffering on same-host `LAU1` video paths with **bounded non-blocking latest-GOP delivery** (Unix `SOCK_SEQPACKET` or bounded lock-free ring buffer retaining only the latest unconsumed GOP; overflow drops stale frames and jumps to the next IDR keyframe so transient decode stalls never accumulate multi-hundred-millisecond latency).
4. **Clean-Room Standards-First Miracast (`box/miracast/`)**:
   - Prioritize LAN `Win+K` via Microsoft's public `[MS-MICE]` specification (referencing `GNOME/gnome-network-displays` v0.91+ and `zitlem/AirShow`) instead of treating fragile P2P `MiracleCast` as the sole path; expose clean-room WFD Table 6-1 `1080p` / `720p` capability profiles to protect RK3566 VPU budgets.

---

## 5. Phased Execution Plan (Phase 0 -> Phase 5)

### Phase 0: Contract v0.2 Freeze, 3-Screen FIFO & RK3566 Button Closure
- Extend [CONTRACTS.md](./CONTRACTS.md) to v0.2 (`source.request/decision/evict`, `audio.route`, `BoxAction`, extended `kind`) and update `tools/verify_contracts.py`.
- Implement 3-screen FIFO eviction scheduler in `box/crates/scene` + `hub/` (`input.release_all` + `source.evict` on oldest slot).
- Build on PR #89 in `box/android` (RK3566): two-layer button state machine (`adc-key2s` + `adc-keys`), zero-install Accept/Reject/Remember card, on-screen D-pad keyboard with protocol quick-prefixes, favorites UI, and FIFO eviction toast.
- **Exit Gate**: Full button-only loop verified on RK3566 without keyboard/mouse; `cargo test`, `go test -race`, Gradle unit tests + lint, `./tools/audit-public.sh`, independent read-only audit `PASS`.

### Phase 1: Linux Box Parity (NUC & RK3588) + Offline 5 GHz SoftAP
- Deliver `box/linux` runtime: Vulkan `DRM/KMS` direct scanout, `hidapi`/`hidraw` 3DoF, `VA-API` (NUC) and `RKMPP` (RK3588) `DMA-BUF` zero-copy decode.
- Match RK3566's two-layer button HUD + on-screen keyboard, wired to BT remote / air-mouse / GPIO keys + LAN web-remote fallback; keep `hub/` as the single source of truth for slots, focus, remembered peers, and audio routing (declarative HUD projection only).
- Implement `hub/netmode` (`External Wi-Fi` / `Offline 5 GHz SoftAP` via `hostapd`+`dnsmasq`+`Avahi` / `Miracast` / `Wired Only`) with single-radio mutual exclusion, dual-NIC auto-concurrency, and on-demand adapter lifecycle hooks.
- **Exit Gate**: Identical 3-screen surround + button-only HUD + offline 5 GHz AP working on RK3566, NUC, and RK3588.

### Phase 2: `box/scrcpy` Android Single-App Virtual Display & UHID
- Build thin C/Rust `box/scrcpy/` client wrapping pinned upstream `scrcpy-server` (`Apache-2.0`) for both Linux (`x86_64`/`aarch64`) and Android ARM64 PIE, launched on-demand and governed strictly by `hub/` slot/focus authority.
- Implement ADB USB + wireless discovery, installed app list fetch, `--new-display --start-app` launch into free/FIFO tile, UHID mouse/keyboard control (no Android Accessibility required), and bounded latest-GOP `LAU1` video forwarding.
- **Exit Gate**: Launch an Android app off-screen into a glasses tile via box buttons alone while the phone screen stays locked or runs another app.

### Phase 3: `box/stream` Universal Protocol Ingestion, DLNA, AirPlay Upgrade & Multi-Screen Audio
- Build on-demand `box/stream/`: bundled `MediaMTX` (`MIT`) push gateway (RTSP/RTMP/SRT/WHIP/WHEP/HLS/MPEG-TS) + FFmpeg hardware demux/pull -> bounded latest-GOP `LAU1` + lightweight DLNA DMR receiver.
- Upgrade `box/airplay/` (`UxPlay`) to forward AirPlay Video URLs to `box/stream/`, decode AAC/ALAC audio, and converge consent into unified `hub/` `source.request`/`source.decision` authority.
- Harden `rtc/` with receiver-side NALU QoS shedding (`hidden` pause / `peripheral` non-ref drop), bounded latest-GOP local IPC (zero TCP HOL accumulation), and dual-fence (`BUS_EVICTED` + `RENDER_FRAMES_RELEASED`) tile reclamation.
- Build `box/audio/` (`AAudio`/`google/oboe`-style lock-free ring on RK3566, `PipeWire`/`ALSA` on Linux) supporting `focus` (default, 30 ms crossfade), `mix_all`, and `lock`, with unified `CLOCK_MONOTONIC` Audio PTS and per-tile renderer latency compensation.
- **Exit Gate**: Button-only RTSP favorite + video-app DLNA push + iPhone AirPlay simultaneously in 3 tiles with glitch-free lip-synced focus-following audio and zero RK3566 VPU overload.

### Phase 4: Zero-Install Coverage & 4-Path Physical Offline Fallback
- Build on-demand `box/miracast/`: standards-first LAN `MS-MICE` (public `[MS-MICE]` spec, referencing `gnome-network-displays` v0.91+ / `AirShow`) across all 3 boxes + optional `MiracleCast` (`LGPL`) Wi-Fi Direct Sink on NUC/RK3588, using clean-room WFD Table 6-1 `1080p`/`720p` capability profiles.
- Build `box/capture/`: Linux `V4L2` UVC dongle + RK3588 native HDMI-RX zero-copy `DMA-BUF` ingress with automatic ESP32-S3 (`hw/esp-hid`) physical keyboard/mouse binding.
- Complete zero-router wired helpers: iPhone `ipheth`/`usbmuxd` auto-detect, PC Ethernet IPv4LL (`169.254.0.0/16`) + mDNS, RK3566 offline hotspot guidance.
- **Exit Gate**: With router powered off, verify all 4 offline paths (5 GHz AP, USB phone, Ethernet direct PC, UVC/HDMI-RX + ESP32-S3 HID).

### Phase 5: Desktop Productivity, Moonlight, Mobile Companion Convergence & GPL-3.0 Commercial Clearance
- [x] Replace closed-source `usbmmidd_v2` in `desktop/` with sole default MIT `VirtualDrivers/Virtual-Display-Driver` (`VDD_MIT_PIN.txt`, `vdd_mit_config.py`, `tools/audit-public.sh` clearance gate) and update [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md).
- [x] Complete single-window capture across Windows (`WGC` + `hubbridge`), macOS (`ScreenCaptureKit` `--list-windows` / `--window-id` / `--window-title`), and Linux (`xdg-desktop-portal` + `PipeWire` `DMA-BUF`).
- [x] Unify Direct-Plug 3DoF IMU across Windows/macOS/Linux via dynamically loaded `hidapi` (`direct/include/lume_direct_imu.h`, Contract 2 `LumePoseSample`, zero VID/PIDs).
- [x] Converge `mobile/android` and `ios/LumeCast` into the lightweight **Lume Companion App** (D4) without duplicating `box/scrcpy` or `box/airplay`.
- [x] Add `box/moonlight/` (`moonlight-common-c`, `GPL-3.0`) for `Sunshine` hosts and optional `FreeRDP`/`libvncserver`/`Deskflow` integration points.
- **Exit Gate**: Zero `audit-public.sh` warnings, full CI green, all 6 release acceptance checks passed across RK3566, NUC, and RK3588.

---

## 6. Release Acceptance Checklist

- [ ] **Button-only zero-keyboard closure** verified on RK3566, NUC, and RK3588.
- [ ] **App-level casting** (Android `scrcpy --new-display --start-app` + Win/macOS/Linux single-window) concurrently active in 3-screen surround.
- [ ] **Zero-install native casting** (AirPlay, Miracast WFD/MS-MICE, DLNA) gated by in-glasses Accept/Reject card.
- [ ] **Direct protocol streaming** (RTSP, RTMP, SRT, WHIP, HLS) hardware-decoded into any tile with focus-following/mix/lock audio.
- [ ] **4-path offline casting** verified with router powered off.
- [ ] **Architectural hardening verified**: `hub/` single source of truth, on-demand idle-zero adapters, dual-fence tile reclamation, receiver-side NALU QoS shedding, bounded latest-GOP `LAU1` IPC, and `CLOCK_MONOTONIC` latency-compensated A/V sync.
- [ ] **GPL-3.0-only hygiene** clean (`./tools/audit-public.sh` pass, `usbmmidd_v2` removed, zero `APSL-2.0` linking, accurate `THIRD_PARTY_NOTICES.md`).
