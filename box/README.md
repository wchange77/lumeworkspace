# `box/` — Spatial Core, 3DoF & Vulkan Renderer

Shared Rust spatial workspace (`GPL-3.0-only`) for the RK3566 Android ARM64 box and direct-plug Windows/macOS. Linux DRM/KMS is an optional native backend.

Implements Contract 2 (`PoseProvider`), consumes Contract 1 (`FrameIngress`), and reads and writes Contract 3 (`TileControlBus`) messages. [Interface contracts](../docs/CONTRACTS.md)

## Architecture Decision Record

[ADR-002](./ADR-002-3dof-low-latency-compositor.md) defines pose prediction, scanout pacing, hardware boundaries and the native Vulkan shell targets.

## Workspace Crates

All four crates build on a headless host without the Vulkan SDK.

| Crate | Path | Responsibility |
| :--- | :--- | :--- |
| `lume-pose` | [`crates/pose`](./crates/pose) | Contract 2, monotonic clock, drift suppression, recenter, prediction and synthetic pose input. |
| `lume-glasses` | [`crates/glasses`](./crates/glasses) | Runtime display profile and attachment to a host-supplied `PoseProvider`. |
| `lume-scene` | [`crates/scene`](./crates/scene) | Curved tile placement, gaze hit-testing, visibility and Contract 3 NDJSON. |
| `lume-render` | [`crates/render`](./crates/render) | Contract 1 frame leases, stereo tile draws, native surface hooks and fence retirement. |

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

Pass the profile and a Contract 2 provider to `Glasses::attach`. A concrete provider is owned by `Glasses`, and a mutable reference can be used for a borrowed provider. Device selection, eye offsets, calibration and optical warp data come from external runtime configuration or an out-of-tree backend.

## Native shell integration

Enable `lume-render/native-vulkan` for live surface creation and Android hardware-buffer queries. Construct `StereoProjection` using the runtime display and eye offsets. A `VulkanBackend` supplies external-image import, draw submission and fence polling. The default compositor prepares draw data on the CPU and can run against a mock backend.

After authentication and watch acknowledgement, feed `TileUpdates::next_update` into `VulkanCompositor::upsert_tile`. On each successful `render`, use `tile_bus::write_qos` to send changed directives. A backend error carries any changes already computed for that tick. Use `tile_bus::write_pointer` with the current scene and a gaze or pointer ray. The shell manages the authenticated connections and drains command acknowledgements.

## Building & Testing

```bash
cd box
RUSTFLAGS="-D warnings" cargo test --workspace
RUSTFLAGS="-D warnings" cargo test --workspace --all-features
```

The workspace tests replay stationary yaw, model late latching, and exercise four video streams. They also check stereo geometry, import and fence lifetimes, and Hub-compatible NDJSON. Live import and display latency require a native backend and a device.
