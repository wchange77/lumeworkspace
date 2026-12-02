# `box/` — Spatial Core, 3DoF & Vulkan Renderer

Shared Rust spatial workspace powering both:
- **Dedicated ARM64 AR Box** (`DRM/KMS` direct scanout + `Vulkan` + `hidraw` 3DoF IMU)
- **Direct-Plug Windows / macOS** (native `Vulkan` / `MoltenVK` + cross-platform HID 3DoF)

Implements `PoseProvider` and consumes `FrameIngress` + `TileControlBus` defined in [../docs/CONTRACTS.md](../docs/CONTRACTS.md).
