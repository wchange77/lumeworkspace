# `box/` — Spatial Core, 3DoF & Vulkan Renderer

Shared Rust spatial workspace (`GPL-3.0-only`) for the RK3566 Android ARM64 box and direct-plug Windows/macOS. Linux DRM/KMS is an optional native backend.

Implements Contract 2 (`PoseProvider`), consumes Contract 1 (`FrameIngress`), and emits Contract 3 (`TileControlBus`) QoS directives defined in [../docs/CONTRACTS.md](../docs/CONTRACTS.md).

## Architecture Decision Record

[ADR-002](./ADR-002-3dof-low-latency-compositor.md) defines pose prediction, scanout pacing, hardware boundaries and the native Vulkan shell targets.

## Workspace Crates

All four crates build on a headless host with the Rust standard library.

| Crate | Path | Responsibility |
| :--- | :--- | :--- |
| `lume-pose` | [`crates/pose`](./crates/pose) | Contract 2, monotonic clock, drift suppression, recenter, prediction and synthetic pose input. |
| `lume-glasses` | [`crates/glasses`](./crates/glasses) | Runtime display profile and attachment to a host-supplied `PoseProvider`. |
| `lume-scene` | [`crates/scene`](./crates/scene) | Curved tile placement, gaze hit-testing, visibility and Contract 3 QoS. |
| `lume-render` | [`crates/render`](./crates/render) | Contract 1 descriptors, bounded video leases, presentation pacing and late-latched scene evaluation. |

## Runtime display profiles

The native shell opens an external profile and passes a reader to `DisplayProfile::read`. Supply each of the six keys once in a UTF-8 file of up to 4 KiB. Use positive panel dimensions in pixels, a nominal refresh rate in Hz, and horizontal and vertical FOV in degrees between 0 and 180. Stereo layout is `mono`, `sbs_half` or `sbs_full`. Side-by-side layouts require an even panel width.

```ini
# Synthetic geometry for offline use
panel_width = 800
panel_height = 480
refresh_hz = 60
horizontal_fov_deg = 50
vertical_fov_deg = 30
stereo_layout = mono
```

Pass the profile and a Contract 2 provider to `Glasses::attach`. Device selection, calibration and optical warp data come from external runtime configuration or an out-of-tree backend.

## Building & Testing

```bash
cd box
RUSTFLAGS="-D warnings" cargo test --workspace
```

The workspace tests replay 15 simulated minutes of stationary yaw, model late latching at 60/90/120 Hz, and exercise four streams with slow presentation completion. On-device display latency is a native-shell acceptance test.
