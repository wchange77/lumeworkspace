# `box/` — Spatial Core, 3DoF & Vulkan Renderer

Shared Rust spatial workspace (`GPL-3.0-only`) powering both:
- **Dedicated ARM64 AR Box** (`DRM/KMS` direct scanout + `Vulkan` + `hidraw`/IPC 3DoF IMU)
- **Direct-Plug Windows / macOS** (native `Win32 Vulkan` / `MoltenVK` + cross-platform 3DoF)

Implements Contract 2 (`PoseProvider`), consumes Contract 1 (`FrameIngress`), and emits Contract 3 (`TileControlBus`) QoS directives defined in [../docs/CONTRACTS.md](../docs/CONTRACTS.md).

## Architecture Decision Record

- [ADR-002-3dof-low-latency-compositor.md](./ADR-002-3dof-low-latency-compositor.md):
  - **Decision B1**: 6-axis Mahony-style sensor fusion, online stationary yaw-drift suppression, adaptive jitter damping (zero hard deadzone), SO(3) scanout prediction (≤ 25 ms ceiling), and ≤ 1-frame smooth recenter.
  - **Decision B2**: RK3566 direct `DRM/KMS` VSync pacing, Just-in-Time late-latching, single-pass Mali-G52 curved composition, and fallback ATW reprojection (holding M2P ≤ 15 ms, target ≤ 10 ms).
  - **Decision B3**: Zero-NDA hardware confidentiality boundary separating external optics profiles and out-of-tree pose daemons/plugins from the open-source `PoseProvider` and shared cross-platform Vulkan compositor.

## Workspace Crates

Both Phase-1 crates are pure Rust (`edition = "2021"`), `#![forbid(unsafe_code)]`, and have **zero external crate dependencies**:

| Crate | Path | Responsibility |
| :--- | :--- | :--- |
| `lume-pose` | [`crates/pose`](./crates/pose) | Frozen `#[repr(C)]` `LumePoseSample` & `PoseProvider` trait (Contract 2), `Vec3` / unit `Quat` math, `predict_pose(sample, target_ns)` dead-reckoning, `StationaryDriftEstimator`, `RecenterController` (≤ 1-frame smooth Slerp), and deterministic `SyntheticPoseProvider`. |
| `lume-scene` | [`crates/scene`](./crates/scene) | Cylindrical curved spatial arc layout (up to 6 tiles with aspect preservation), 3D gaze/pointer ray hit-testing returning normalized `(nx, ny)` coordinates, horizontal FOV visibility classification (`Focus`, `Peripheral`, `Hidden` with inter-tile gap stickiness), and Contract 3 `TileQosDirective` generation + NDJSON serialization. |

*(Planned Phase-2 crates: `crates/render` for shared Vulkan curved-quad composition across `DRM/KMS`, `Win32`, and `MoltenVK`, and `crates/glasses` for generic runtime profile & IPC pose daemon clients.)*

## Building & Testing

Run all unit tests across the workspace (offline-safe, zero external crates required):

```bash
cd box
cargo test --workspace
```

Run tests for an individual crate with output:

```bash
cargo test -p lume-pose -- --nocapture
cargo test -p lume-scene -- --nocapture
```
