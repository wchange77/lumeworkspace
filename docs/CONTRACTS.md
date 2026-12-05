# LumeWorkspace Frozen Interface Contracts (v0.3)

> **Purpose**: Every subsystem develops independently behind these black-box contracts.
> **Compatibility**: v0.3 is strictly additive and wire-compatible with v0.1/v0.2 (`"v": 1` NDJSON envelope preserved; Contract 1 C ABI bumps `LUME_FRAME_INGRESS_ABI_VERSION` to `2u` by appending `media_pts_us` at offset 96; Contract 2 Rust ABI is unchanged; Contracts 5 and 6 are newly frozen with machine-readable manifests in `docs/contracts/`). Breaking changes to any schema, ABI struct, or message envelope require Chief Architect sign-off and a contract version bump.

---

## Contract 1 — `FrameIngress` (Decode / Capture → Spatial Renderer)

Used by `rtc/` (RKMPP/VA-API/MediaCodec on Linux/Android boxes), local GPU capture (Win/Mac direct-plug), and `mobile/` bridges to hand video frames to `box/crates/render` without exposing codec or network internals.

Machine-readable ABI manifest: [frame-ingress.schema.json](./contracts/frame-ingress.schema.json).

### C ABI (v0.3 / ABI v2)

```c
#define LUME_FRAME_INGRESS_ABI_VERSION 2u
#define LUME_FRAME_POOL_MAX_IN_FLIGHT  3u

typedef enum LumePixelFormat {
    LUME_FMT_NV12 = 1,
    LUME_FMT_P010 = 2,
    LUME_FMT_BGRA8 = 3,
    LUME_FMT_RGBA8 = 4
} LumePixelFormat;

typedef enum LumeHandleKind {
    LUME_HANDLE_DMABUF_FD = 1,       // Linux (RKMPP / VA-API -> Vulkan external memory)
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
    uint64_t media_pts_us;       // CLOCK_MONOTONIC media PTS in microseconds (0 = untimed; never overloaded with frame_seq)
} LumeFrameDescriptor;
```

### Hard Invariants
- Zero-copy (`DMABUF_FD`, `AHARDWAREBUFFER`, `DXGI_SHARED`, `IOSURFACE`) MUST be used on all production paths; `CPU_SHM` is allowed only for CI/unit tests or low-FPS fallback.
- Renderer MUST invoke `release_cb` as soon as the frame is superseded or scanout finishes (bounded ring buffer, max 3 in-flight frames per tile).
- Callback must never block the decode thread for > 1 ms.
- **PTS / Sequence Separation (v0.3)**: `frame_seq` (monotonic frame identifier) and `media_pts_us` (`CLOCK_MONOTONIC` media presentation timestamp in microseconds; `0` = untimed) MUST remain strictly separate. Decoders MUST NOT smuggle `frame_seq` through hardware decoder `presentationTimeUs` (which destroys real media PTS); decode ingress MUST maintain a bounded `seq -> (capture_ts_us, media_pts_us)` map table to correlate decoded outputs back to original timestamps.
- **64-bit ABI Layout**: `sizeof(LumeFrameDescriptor) == 104`, `alignof(LumeFrameDescriptor) == 8`, `offsetof(LumeFrameDescriptor, media_pts_us) == 96`.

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

Local IPC (Unix domain socket on Linux/macOS, Named Pipe on Windows) using newline-delimited JSON (`NDJSON`) with strict schema versioning (`"v": 1`). All v0.2 and v0.3 extensions are additive under `"v": 1` so older peers continue to interoperate cleanly.

Machine-readable JSON Schema: [tile-control-bus.schema.json](./contracts/tile-control-bus.schema.json).

### Core Message Types (v0.1 + v0.2 + v0.3)

1. **Tile State Update (`hub` → `render`/`scene`)**:
   ```json
   {"v":1,"type":"tile.upsert","tile_id":1,"kind":"desktop|android|ios|miracast|local|scrcpy|stream|dlna|moonlight|capture|rdp|vnc","label":"Workstation","width":1920,"height":1080,"online":true,"audio_active":true,"single_window":false}
   ```
   - v0.1 kinds (`desktop`, `android`, `ios`, `miracast`, `local`) remain valid; v0.2 adds `scrcpy`, `stream`, `dlna`, `moonlight`, `capture`, `rdp`, and `vnc`.
2. **Spatial Visibility & QoS Directive (`scene` → `hub` → `desktop`/`rtc`)**:
   ```json
   {"v":1,"type":"tile.qos","tile_id":1,"visibility":"focus|peripheral|hidden","target_fps":60,"max_width":1920,"max_bitrate_kbps":12000,"base_rev":0}
   ```
   - `hidden` MUST trigger stream pause (0 video packets sent; session stays alive; resume requests immediate IDR keyframe).
   - `focus` receives priority share of total DeskHub/MiniRTC bandwidth budget.
   - `base_rev` (optional uint64, omitted or `0` for v0.1/v0.2 callers): when `> 0`, Hub atomically checks `base_rev == state_rev` under `stateMu` and rejects mismatches with `stale_state_rev`.
3. **Input Event Envelope (`scene`/`localinput` → `hub` → target host)**:
   ```json
   {"v":1,"type":"input.event","tile_id":1,"kind":"pointer_abs|pointer_rel|mouse_btn|wheel|key|text","nx":0.5,"ny":0.5,"code":0,"down":true}
   ```
4. **Explicit Input Release (`scene`/`hud` → `hub` → target host, v0.2/v0.3)**:
   ```json
   {"v":1,"type":"input.release_all","tile_id":1,"base_rev":0}
   ```
   - Releases every held key, mouse button, and touch stroke on `tile_id` (`0` targets the currently focused tile). Hub MUST emit `source.reset` / physical `CmdReleaseAll` / mobile `TouchCancel` before relinquishing `TileControl` or evicting a tile.
   - Optional `base_rev` participates in optimistic concurrency validation when `> 0`.
5. **Unified Pairing & Trust (`hub` Control API)**:
   - Pairing mode is **off by default** and opens for a bounded window (10 minutes) when explicitly triggered, issuing a 6-digit one-time pairing code.
   - Upon completion, both sides persist long-term public keys; unauthenticated peers receive zero access to device lists, streams, clipboard, or files.
6. **Zero-Install Source Consent Request (`adapter` → `hub` → `box HUD`, v0.2/v0.3)**:
   ```json
   {"v":1,"type":"source.request","req_id":"req-1","protocol":"airplay|miracast|dlna|stream|scrcpy|moonlight","peer_id":"peer-1","label":"Living Room Phone","auth_strength":"cryptographic|token|none"}
   ```
   - Triggers the in-glasses **Accept / Reject / Remember device** card while pausing any active `TileControl` forwarding (`input.release_all`).
   - `req_id` MUST be 1–64 printable ASCII non-space bytes; `peer_id` and `label` MUST be 1–128 non-control UTF-8 bytes.
   - **Identity Strength Grading (`auth_strength`, v0.3)**:
     - `"cryptographic"`: mutual public-key / mTLS / PAKE verified identity. ONLY tier eligible for `allow_remember` persistence and `rememberedPeers` auto-allow.
     - `"token"`: shared secret / PIN / session token. Admitted by token or explicit one-shot allow; MUST NEVER be written to `rememberedPeers`.
     - `"none"`: unauthenticated or self-asserted LAN identity. Fail-closed default whenever omitted by legacy v0.2 peers (never elevated); explicit non-empty invalid values MUST be rejected with `invalid_payload`.
7. **Zero-Install Source Consent Decision (`box HUD` → `hub` → `adapter`, v0.2/v0.3)**:
   ```json
   {"v":1,"type":"source.decision","req_id":"req-1","action":"allow|allow_remember|deny","base_rev":0}
   ```
   - Only authenticated local HUD / scene controllers may resolve a pending `req_id`; unknown or already-resolved `req_id` values MUST be rejected cleanly.
   - **Remember Hard Constraint (v0.3)**: If the pending request has `auth_strength != "cryptographic"` (`"none"` or `"token"`), `action == "allow_remember"` MUST be rejected with `error_code: "remember_forbidden"`, MUST NOT write `rememberedPeers`, and MUST preserve `pendingRequests[req_id]` so the operator can still choose single-use `allow` or `deny`.
   - **Remembered Auto-Allow Hard Constraint (v0.3)**: `submitSourceRequest` MAY auto-allow a remembered `(protocol, peer_id)` ONLY when `source.request.auth_strength == "cryptographic"`.
   - Optional `base_rev` participates in optimistic concurrency validation when `> 0`.
8. **FIFO / Capacity Eviction Notice (`hub` → `adapter` & `box HUD`, v0.2)**:
   ```json
   {"v":1,"type":"source.evict","tile_id":1,"reason":"fifo_capacity|operator_close|revoked","replaced_by_tile_id":4}
   ```
   - **3-Screen Surround & FIFO Hard Invariant**: The workspace defaults to 3 active surround slots (**Left / Center / Right**, expandable up to 6). When all active slots are occupied by online remote sources, accepting a newcomer MUST automatically evict the earliest-attached active source (`min(attached_seq)`).
   - **Anti-Stuck-Key Hard Invariant**: Before emitting `source.evict` to the displaced adapter, the hub MUST emit input release (`input.release_all` / `source.reset` / physical `CmdReleaseAll` / mobile `TouchCancel`) so no key, button, or touch remains held on the evicted peer.
9. **Multi-Screen Audio Routing (`box HUD` ↔ `hub`, v0.2/v0.3)**:
   ```json
   {"v":1,"type":"audio.route","mode":"focus|mix_all|lock","tile_id":1,"base_rev":0}
   ```
   - Default mode is `focus` (follow currently focused tile). When `mode` is `lock`, `tile_id` MUST be `> 0`; when `mode` is `focus` or `mix_all`, `tile_id` MUST be `0` (dynamic).
   - Optional `base_rev` (uint64, default `0`) participates in optimistic concurrency validation when `> 0`; omitted on the wire when `0`.
10. **Logical Box Button Abstraction (`BoxAction`, v0.2/v0.3)**:
    Shared across RK3588/NUC Linux BT/GPIO/air-mouse remotes, RK3566 onboard keys (`adc-key2s` + `adc-keys`), and HUD navigation.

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
    {"v":1,"type":"box.action","action":"nav_up|nav_down|nav_left|nav_right|confirm|back|back_long|menu_toggle|home_workspace|volume_up|volume_down|recenter_3dof","base_rev":0}
    ```

    | `BoxAction` | Wire Value | Linux Box Mapping (Flagship) | RK3566 Hardware Key | Primary Role |
    | :--- | :--- | :--- | :--- | :--- |
    | `NavUp/Down/Left/Right` | `nav_up` / `nav_down` / `nav_left` / `nav_right` | BT / GPIO D-pad | `KEY_UP/DOWN/LEFT/RIGHT` | Tile focus, zoom, HUD / OSK navigation |
    | `Confirm` | `confirm` | `KEY_ENTER` / `KEY_OK` | `KEY_SELECT` | Enter `TileControl` or activate focused item |
    | `Back` | `back` | `KEY_BACK` / `KEY_ESC` | `KEY_BACK` (short) | Close HUD/OSK, deny consent, or forward to tile |
    | `BackLong` | `back_long` | `KEY_BACK` (>= 1 s hold) | `KEY_BACK` (>= 1 s hold) | Always reclaim `BoxNav` and emit `release_all` |
    | `MenuToggle` | `menu_toggle` | `KEY_MENU` | `KEY_MENU` | Reclaim `BoxNav` (`release_all`) or toggle HUD |
    | `HomeWorkspace` | `home_workspace` | `KEY_HOMEPAGE` | `KEY_HOMEPAGE` | Return to 3-screen surround overview (`BoxNav`) |
    | `VolumeUp/Down` | `volume_up` / `volume_down` | `KEY_VOLUMEUP/DOWN` | `KEY_VOLUMEUP/DOWN` | Audio volume (or Menu+Vol workspace zoom) |
    | `Recenter3Dof` | `recenter_3dof` | `KEY_HOME` / recenter | `KEY_RECORD` | 3DoF workspace recenter |

11. **Authoritative State Snapshot & Optimistic Concurrency (`state.snapshot`, `hub` → `box HUD`/`scene`, v0.3)**:
    ```json
    {"v":1,"type":"state.snapshot","state_rev":1,"slot_limit":3,"focused_tile_id":0,"audio_route":{"v":1,"type":"audio.route","mode":"focus","tile_id":0},"tiles":[],"pending_requests":[]}
    ```
    - `hub/` maintains a monotonically increasing `state_rev: uint64` (initial value `1`, strictly `+1` on every state mutation: tile upsert/offline/evict, focus/QoS change, slot limit change, audio route change, pending request add/resolve, remembered peer change).
    - `state_rev` is carried in `state.snapshot`, authenticated `bus.Ack`, owner IPC `OwnerStatus` / `OwnerResponse`, and owner telemetry `Event`.
    - All HUD write operations (`source.decision`, `audio.route`, `tile.qos`, `box.action`, `input.release_all`, and owner IPC `source-decision`, `audio-route`, `set-slots`, `focus-tile`, `release-all`, `box-action`, `source-forget`) support optional `base_rev?: uint64`: `0` (or omitted) skips the check for v0.1/v0.2 compatibility; `base_rev > 0` MUST match `state_rev` atomically under `stateMu` or fail with `error_code: "stale_state_rev"` and the current `state_rev`.

---

## Contract 4 — Open-Source & Branding Hygiene Gate

Every PR / release branch MUST pass `tools/audit-public.sh`:
1. Zero hardcoded upstream domains (`crossdesk.cn`, official relay hosts) in default configs.
2. Zero private LAN IPs (`10.x.x.x`, `192.168.x.x`, `172.16-31.x.x`), personal emails, or local workstation home paths (macOS/Windows/Linux absolute user directories).
3. Intact `LICENSE` (`GPL-3.0-only`) and `THIRD_PARTY_NOTICES.md` with original upstream copyright notices preserved.

---

## Contract 5 — `LumeAudioFrame` & Tile Latency Sync

Unified 48 kHz stereo low-latency multi-screen audio ingress and per-tile A/V presentation latency reporting between `box/audio/`, ingress adapters, and spatial renderers (`box/crates/render`, `box/linux`, `box/android`).

Machine-readable ABI manifest: [audio-frame.schema.json](./contracts/audio-frame.schema.json).

### C11 ABI (v0.3 / ABI v1)

```c
#define LUME_AUDIO_FRAME_ABI_VERSION   1u
#define LUME_AUDIO_SAMPLE_RATE         48000u
#define LUME_AUDIO_CHANNELS            2u
#define LUME_AUDIO_MAX_TILE_LATENCY_US 500000u

typedef enum LumeAudioCodec {
    LUME_AUDIO_CODEC_PCM_F32 = 1,
    LUME_AUDIO_CODEC_PCM_S16 = 2,
    LUME_AUDIO_CODEC_OPUS    = 3
} LumeAudioCodec;

typedef struct LumeAudioFrame {
    uint32_t tile_id;
    uint32_t sample_rate_hz;
    uint16_t channels;
    uint16_t reserved;
    LumeAudioCodec codec;
    uint64_t pts_us;
    const void *data;
    size_t data_bytes;
    uint32_t frames;
} LumeAudioFrame;

typedef struct LumeTileLatencyReport {
    uint32_t tile_id;
    uint32_t decode_ready_us;
    uint32_t sensor_to_scanout_us;
    uint32_t tile_latency_us;
} LumeTileLatencyReport;
```

### Hard Invariants
- Internal mixer clock and format are frozen at **48 kHz** (`LUME_AUDIO_SAMPLE_RATE = 48000`) **stereo** (`LUME_AUDIO_CHANNELS = 2`), accepting interleaved PCM (`LUME_AUDIO_CODEC_PCM_F32`, `LUME_AUDIO_CODEC_PCM_S16`) or `LUME_AUDIO_CODEC_OPUS` payloads.
- `LumeAudioFrame.pts_us` uses `CLOCK_MONOTONIC` microseconds (`0` denotes untimed pass-through).
- Per-tile latency sync reports `LumeTileLatencyReport` keyed by `tile_id` with `tile_latency_us = decode_ready_us + sensor_to_scanout_us`, clamped at `LUME_AUDIO_MAX_TILE_LATENCY_US = 500000` us (500 ms).
- The real-time audio render callback thread MUST perform zero heap allocations, zero blocking mutexes, and zero syscalls.

---

## Contract 6 — `AdapterLifecycle`

Governs process isolation, on-demand activation, idle reclamation, health heartbeats, resource ceilings, and licensing boundaries for all external ingress adapters (`box/airplay`, `box/scrcpy`, `box/stream`, `box/miracast`, `box/moonlight`, `box/capture`).

Machine-readable JSON Schema: [adapter-lifecycle.schema.json](./contracts/adapter-lifecycle.schema.json).

### Lifecycle & Isolation Rules

1. **Activation (`activation`)**: `"on_demand"` | `"always_on"`. Every non-core ingress adapter MUST use `"on_demand"` (zero idle memory, CPU, and port footprint when unused).
2. **Idle Timeout (`idle_timeout_ms`)**: Default `30000` ms, valid range `1000..300000` ms. An idle on-demand adapter MUST transition `idle` → `draining` → `stopped` and exit cleanly when `idle_ms >= idle_timeout_ms`.
3. **Health Heartbeat (`adapter.heartbeat`)**: Emitted over `TileControlBus` (`"v": 1`) at `heartbeat_interval_ms` in `500..10000` ms, with `state` in `starting|active|idle|draining|stopped` and mandatory `auth_strength`:
   ```json
   {"v":1,"type":"adapter.heartbeat","adapter":"airplay","state":"starting|active|idle|draining|stopped","auth_strength":"cryptographic|token|none","idle_ms":0,"rss_mb":24,"open_fds":18,"active_tiles":1}
   ```
4. **Resource Limits & Mandatory Auth Declaration**: Every adapter manifest MUST declare `max_rss_mb`, `max_fds`, and `auth_strength` (`"cryptographic" | "token" | "none"`).
5. **Separate-Process Boundary (`isolation: "separate_process"`)**: External adapters MUST run in isolated OS processes communicating solely over Contracts 1, 3, and 5. Core self-built binaries (`box/crates/`, `box/linux/`, `box/audio/`, `box/android/`, `rtc/`, `direct/`, `hub/`, `desktop/hubbridge/`) MUST NEVER statically link upstream adapter libraries (`uxplay`, `mediamtx`, `miraclecast`, `moonlight-common-c`, `freerdp`, `libvncserver`, `vncserver`, `vncclient`, `GPL-2.0-only` `deskflow`) or APSL-2.0 `mDNSResponder` / `dns_sd`.
