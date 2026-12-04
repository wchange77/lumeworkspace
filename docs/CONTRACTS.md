# LumeWorkspace Frozen Interface Contracts (v0.2)

> **Purpose**: Every subsystem develops independently behind these black-box contracts.
> **Compatibility**: v0.2 is strictly additive and wire-compatible with v0.1 (`"v": 1` NDJSON envelope preserved; Contract 1 C ABI and Contract 2 Rust ABI are unchanged). Breaking changes to any schema, ABI struct, or message envelope require Chief Architect sign-off and a contract version bump.

---

## Contract 1 — `FrameIngress` (Decode / Capture → Spatial Renderer)

Used by `rtc/` (RKMPP/MiniRTC on ARM64 box), local GPU capture (Win/Mac direct-plug), and `mobile/` bridges to hand video frames to `box/crates/render` without exposing codec or network internals.

### C ABI (v0.1)

```c
typedef enum LumePixelFormat {
    LUME_FMT_NV12 = 1,
    LUME_FMT_P010 = 2,
    LUME_FMT_BGRA8 = 3,
    LUME_FMT_RGBA8 = 4
} LumePixelFormat;

typedef enum LumeHandleKind {
    LUME_HANDLE_DMABUF_FD = 1,       // Linux ARM64 (RKMPP -> Vulkan external memory)
    LUME_HANDLE_DXGI_SHARED = 2,     // Windows (WGC / D3D11 -> Vulkan win32 memory)
    LUME_HANDLE_IOSURFACE = 3,       // macOS (ScreenCaptureKit / VideoToolbox -> Metal/MoltenVK)
    LUME_HANDLE_CPU_SHM = 4,         // Fallback / test harness only
    LUME_HANDLE_AHARDWAREBUFFER = 5  // Android ARM64 (MediaCodec / AHardwareBuffer -> Vulkan external memory)
} LumeHandleKind;

typedef struct LumeFrameDescriptor {
    uint32_t tile_id;
    uint64_t frame_seq;
    uint64_t capture_ts_us;      // Monotonic timestamp (source or ingress clock)
    uint64_t decode_done_ts_us;  // Monotonic timestamp when ready for scanout
    uint32_t width;
    uint32_t height;
    uint32_t stride[2];
    uint32_t offset[2];
    uint64_t modifier;           // DRM format modifier (0 if linear)
    LumePixelFormat format;
    LumeHandleKind handle_kind;
    int64_t native_handle;       // fd / HANDLE / IOSurfaceID
    void (*release_cb)(void* ctx, uint64_t frame_seq);
    void* release_ctx;
} LumeFrameDescriptor;
```

### Hard Invariants
- Zero-copy (`AHARDWAREBUFFER`, `DMABUF_FD`, `DXGI_SHARED`, `IOSURFACE`) MUST be used on all production paths; `CPU_SHM` is allowed only for CI/unit tests or low-FPS fallback.
- Renderer MUST invoke `release_cb` as soon as the frame is superseded or scanout finishes (bounded ring buffer, max 3 in-flight frames per tile).
- Callback must never block the decode thread for > 1 ms.

---

## Contract 2 — `PoseProvider` (3DoF IMU / Glasses → Scene & Renderer)

Isolates hardware-specific USB HID / IMU protocols and calibration parameters from the open-source scene graph and renderer.

### Rust Trait / Shared Struct (v0.1)

```rust
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct LumePoseSample {
    pub seq: u64,
    pub sensor_ts_ns: u64,       // Monotonic device/host fused timestamp
    pub predicted_for_ns: u64,   // Target scanout timestamp
    pub quat_xyzw: [f32; 4],     // Unit quaternion (glasses world frame)
    pub ang_vel_rad_s: [f32; 3], // Gyroscope angular velocity for late-latching
    pub confidence: f32,         // 0.0 (uncalibrated/lost) .. 1.0 (locked)
    pub flags: u32,              // bit0: recenter_ack, bit1: stationary
}
```

### Hard Invariants
- Sampling cadence >= 200 Hz (target 500–1000 Hz) on dedicated non-blocking reader thread.
- `PoseProvider` implementations MUST NOT embed NDA vendor source or private calibration dumps in public repository files; hardware-specific descriptors load from external runtime config or pluggable driver backends.
- Recenter command takes effect within <= 1 frame (< 16 ms) without resetting quaternion continuity abruptly.

---

## Contract 3 — `TileControlBus` (Hub ↔ Renderer ↔ Desktop/Mobile Sources)

Local IPC (Unix domain socket on Linux/macOS, Named Pipe on Windows) using newline-delimited JSON (`NDJSON`) with strict schema versioning (`"v": 1`). All v0.2 extensions are additive under `"v": 1` so v0.1 peers continue to interoperate cleanly.

### Core Message Types (v0.1 + v0.2)

1. **Tile State Update (`hub` → `render`/`scene`)**:
   ```json
   {"v":1,"type":"tile.upsert","tile_id":1,"kind":"desktop|android|ios|miracast|local|scrcpy|stream|dlna|moonlight|capture|rdp|vnc","label":"Workstation","width":1920,"height":1080,"online":true,"audio_active":true,"single_window":false}
   ```
   - v0.1 kinds (`desktop`, `android`, `ios`, `miracast`, `local`) remain valid; v0.2 adds `scrcpy`, `stream`, `dlna`, `moonlight`, `capture`, `rdp`, and `vnc`.
2. **Spatial Visibility & QoS Directive (`scene` → `hub` → `desktop`/`rtc`)**:
   ```json
   {"v":1,"type":"tile.qos","tile_id":1,"visibility":"focus|peripheral|hidden","target_fps":60,"max_width":1920,"max_bitrate_kbps":12000}
   ```
   - `hidden` MUST trigger stream pause (0 video packets sent; session stays alive; resume requests immediate IDR keyframe).
   - `focus` receives priority share of total DeskHub/MiniRTC bandwidth budget.
3. **Input Event Envelope (`scene`/`localinput` → `hub` → target host)**:
   ```json
   {"v":1,"type":"input.event","tile_id":1,"kind":"pointer_abs|pointer_rel|mouse_btn|wheel|key|text","nx":0.5,"ny":0.5,"code":0,"down":true}
   ```
4. **Explicit Input Release (`scene`/`hud` → `hub` → target host, v0.2)**:
   ```json
   {"v":1,"type":"input.release_all","tile_id":1}
   ```
   - Releases every held key, mouse button, and touch stroke on `tile_id` (`0` targets the currently focused tile). Hub MUST emit `source.reset` / physical `CmdReleaseAll` / mobile `TouchCancel` before relinquishing `TileControl` or evicting a tile.
5. **Unified Pairing & Trust (`hub` Control API)**:
   - Pairing mode is **off by default** and opens for a bounded window (10 minutes) when explicitly triggered, issuing a 6-digit one-time pairing code.
   - Upon completion, both sides persist long-term public keys; unauthenticated peers receive zero access to device lists, streams, clipboard, or files.
6. **Zero-Install Source Consent Request (`adapter` → `hub` → `box HUD`, v0.2)**:
   ```json
   {"v":1,"type":"source.request","req_id":"req-1","protocol":"airplay|miracast|dlna|stream|scrcpy|moonlight","peer_id":"peer-1","label":"Living Room Phone"}
   ```
   - Triggers the in-glasses **Accept / Reject / Remember device** card while pausing any active `TileControl` forwarding (`input.release_all`).
   - `req_id` MUST be 1–64 printable bytes; `peer_id` and `label` MUST be 1–128 bytes.
7. **Zero-Install Source Consent Decision (`box HUD` → `hub` → `adapter`, v0.2)**:
   ```json
   {"v":1,"type":"source.decision","req_id":"req-1","action":"allow|allow_remember|deny"}
   ```
   - Only authenticated local HUD / scene controllers may resolve a pending `req_id`; unknown or already-resolved `req_id` values MUST be rejected cleanly.
8. **FIFO / Capacity Eviction Notice (`hub` → `adapter` & `box HUD`, v0.2)**:
   ```json
   {"v":1,"type":"source.evict","tile_id":1,"reason":"fifo_capacity|operator_close|revoked","replaced_by_tile_id":4}
   ```
   - **3-Screen Surround & FIFO Hard Invariant**: The workspace defaults to 3 active surround slots (**Left / Center / Right**, expandable up to 6). When all active slots are occupied by online remote sources, accepting a newcomer MUST automatically evict the earliest-attached active source (`min(attached_seq)`).
   - **Anti-Stuck-Key Hard Invariant**: Before emitting `source.evict` to the displaced adapter, the hub MUST emit input release (`input.release_all` / `source.reset` / physical `CmdReleaseAll` / mobile `TouchCancel`) so no key, button, or touch remains held on the evicted peer.
9. **Multi-Screen Audio Routing (`box HUD` ↔ `hub`, v0.2)**:
   ```json
   {"v":1,"type":"audio.route","mode":"focus|mix_all|lock","tile_id":1}
   ```
   - Default mode is `focus` (follow currently focused tile). When `mode` is `lock`, `tile_id` MUST be `> 0`; when `mode` is `focus` or `mix_all`, `tile_id` MUST be `0` (dynamic).
10. **Logical Box Button Abstraction (`BoxAction`, v0.2)**:
    Shared across RK3566 onboard keys (`adc-key2s` + `adc-keys`), Linux BT/GPIO/air-mouse remotes, and HUD navigation.

    ```rust
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub enum BoxAction {
        NavUp,
        NavDown,
        NavLeft,
        NavRight,
        Confirm,
        Back,
        BackLong,
        MenuToggle,
        HomeWorkspace,
        VolumeUp,
        VolumeDown,
        Recenter3Dof,
    }
    ```

    Optional bus envelope (`localinput` → `hub`/`hud`):
    ```json
    {"v":1,"type":"box.action","action":"nav_up|nav_down|nav_left|nav_right|confirm|back|back_long|menu_toggle|home_workspace|volume_up|volume_down|recenter_3dof"}
    ```

    | `BoxAction` | Wire Value | RK3566 Hardware Key | Linux Box Mapping | Primary Role |
    | :--- | :--- | :--- | :--- | :--- |
    | `NavUp/Down/Left/Right` | `nav_up` / `nav_down` / `nav_left` / `nav_right` | `KEY_UP/DOWN/LEFT/RIGHT` | BT / GPIO D-pad | Tile focus, zoom, HUD / OSK navigation |
    | `Confirm` | `confirm` | `KEY_SELECT` | `KEY_ENTER` / `KEY_OK` | Enter `TileControl` or activate focused item |
    | `Back` | `back` | `KEY_BACK` (short) | `KEY_BACK` / `KEY_ESC` | Close HUD/OSK, deny consent, or forward to tile |
    | `BackLong` | `back_long` | `KEY_BACK` (>= 1 s hold) | `KEY_BACK` (>= 1 s hold) | Always reclaim `BoxNav` and emit `release_all` |
    | `MenuToggle` | `menu_toggle` | `KEY_MENU` | `KEY_MENU` | Reclaim `BoxNav` (`release_all`) or toggle HUD |
    | `HomeWorkspace` | `home_workspace` | `KEY_HOMEPAGE` | `KEY_HOMEPAGE` | Return to 3-screen surround overview (`BoxNav`) |
    | `VolumeUp/Down` | `volume_up` / `volume_down` | `KEY_VOLUMEUP/DOWN` | `KEY_VOLUMEUP/DOWN` | Audio volume (or Menu+Vol workspace zoom) |
    | `Recenter3Dof` | `recenter_3dof` | `KEY_RECORD` | `KEY_HOME` / recenter | 3DoF workspace recenter |

---

## Contract 4 — Open-Source & Branding Hygiene Gate

Every PR / release branch MUST pass `tools/audit-public.sh`:
1. Zero hardcoded upstream domains (`crossdesk.cn`, official relay hosts) in default configs.
2. Zero private LAN IPs (`10.x.x.x`, `192.168.x.x`), personal emails, or local workstation home paths (macOS/Windows/Linux absolute user directories).
3. Intact `LICENSE` (`GPL-3.0-only`) and `THIRD_PARTY_NOTICES.md` with original upstream copyright notices preserved.
