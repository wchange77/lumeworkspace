# ADR-002: 3DoF Sensor Fusion, Low-Latency Compositor Pacing & Hardware Isolation Boundary

- **Status**: Accepted (Android ARM64 primary, portable Vulkan compositor and control bus)
- **Date**: 2026-12-02
- **Owner**: Principal Spatial Systems, 3DoF & Low-Latency Compositor Architect
- **Scope**: `box/crates/pose`, `box/crates/scene`, `box/crates/render`, `box/crates/glasses`, `box/crates/runtime`
- **Contracts**: Implements Contract 2 (`PoseProvider`), consumes Contract 1 (`FrameIngress`) and reads and writes Contract 3 (`TileControlBus`) messages under Contract 4.

---

## 中文决策摘要（给创始人的精简版）

这份架构决策解决三个直接决定 AR 眼镜「戴着晕不晕、画面跟不跟手、开源合不合规」的核心问题：

1. **决策 B1（3DoF 防飘移与跟手算法）**：
   - **默认只用 6 轴（陀螺仪 + 加速度计），默认不开磁力计**：室内桌面电脑、音箱和眼镜扬声器磁场干扰极强，开磁力计反而会突然「甩头」。俯仰/横滚靠重力自动拉正；水平偏航（Yaw）靠「静止检测 + 在线零偏学习」自动把慢慢飘走的漂移锁死。
   - **不设硬死区，消除抖动靠自适应平滑 + 焦点滞回**：硬死区会让轻轻转头时有「粘滞卡顿感」；改用随角速度变化的平滑滤波压住静止读字时的微抖，同时给凝视选屏加角度滞回，既跟手又不乱跳焦。
   - **只预测到下一次扫描中点（上限 25 ms，常态 8–14 ms）**：靠 `SO(3)` 指数映射外推，把头部转动到像素点亮的体感延迟压进 10 ms 目标线。
   - **一键回正（Recenter）**：默认只回正水平朝向（保留地平线不歪），在 1 帧内（≤ 15 ms）用四元数球面插值顺滑过渡，不闪屏、不跳变。

2. **决策 B2（Android ARM64 显示与低延迟节拍）**：
   - **RK3566 主路走 Android**。MediaCodec 硬解输出 `AHardwareBuffer`，由 Vulkan 导入，并通过 `ANativeWindow` 向眼镜显示。根据平台的显示节拍安排渲染，在提交前读姿态并预测到扫描中点。
   - **视频更新与姿态刷新独立**。合成器按姿态生成双眼视图和弧面网格，用 GPU 围栏确认读完才归还帧。M2P ≤ 15 ms（目标 ≤ 10 ms）留给硬件验证。

3. **决策 B3（硬件保密隔离与跨平台 Vulkan 边界）**：
   - **开源仓库零私有信息**：公开代码绝不包含任何眼镜厂商的 USB VID/PID、私有 HID 协议、保密光学畸变表或校准文件。
   - **两层可插拔边界**。运行时从外部加载通用显示参数，硬件后端通过 `PoseProvider` 提供姿态。Android 后端使用 USB Host 接入，设备描述、私有包格式和校准留在外部。
   - **跨平台目标**。优先实现 Android ARM64 和眼镜直插的 Windows/macOS 外壳。Linux `DRM/KMS + DMA-BUF` 是可选后端。

---

## Context

LumeWorkspace renders up to 6 virtual desktop and mobile screens arranged on a curved spatial arc inside lightweight AR glasses, from either:

1. **Dedicated ARM64 AR Box (Primary, RK3566 / Mali-G52)**: Android box receiving hardware-decoded video via `AHardwareBuffer` (`FrameIngress`) and presenting to the glasses display.
2. **Direct-Plug Windows / macOS**: Local GPU zero-copy capture (`DXGI` / `IOSurface`) composited alongside remote streams.

Because virtual screens contain dense code and text, even modest rotational latency (> 18 ms), slow yaw creep (> 0.5°/min), micro-jitter, or focus flicker immediately degrades readability and causes eye strain. Simultaneously, AR glasses hardware often carries vendor NDA obligations around USB HID report descriptors and optical calibration tables that must **never** leak into a `GPL-3.0-only` public repository.

---

## Decision B1: 3DoF IMU Sensor Fusion, Drift Suppression, Jitter Tuning & Scanout Prediction

### B1.1 Sensor Fusion Topology
- **Choice**: **6-axis Mahony-style nonlinear complementary quaternion filter** (gyroscope integration + gravity-gated accelerometer PI feedback) running at native IMU rate (**500–1000 Hz**, hard minimum **200 Hz** per Contract 2) on a dedicated non-blocking reader thread. The platform pose backend owns reader scheduling and device timestamps.
- **Magnetometer Policy**: **Disabled by default.** Indoor desks, laptops, power bricks, and micro-speakers inside glasses temples create 15°–60° transient magnetic anomalies that are visually far more disruptive than slow MEMS yaw drift. Magnetometer heading aid is strictly opt-in via external hardware profile only when verified hard/soft-iron calibration is present.
- **Gravity Gating**: Accelerometer tilt correction is smoothly attenuated whenever `|‖a‖ - g| > 0.15 g` so linear head translations or walking vibrations do not induce false pitch/roll horizon tilt.
- **Coordinate Frame**: Right-handed spatial convention (`+X` right, `+Y` up, `-Z` forward; `+yaw` left around `+Y`, `+pitch` up around `+X`, `+roll` counter-clockwise around `+Z`), represented by unit quaternions `[x, y, z, w]` (`LumePoseSample.quat_xyzw`).

### B1.2 Stationary Yaw-Drift Suppression
- **Problem**: Without a magnetometer, raw MEMS gyroscope bias `b_y` (typically 0.1–0.5°/s, shifting with temple temperature) integrates into distracting horizontal workspace creep.
- **Choice**: **Dual-Criterion Hysteresis Stationary Detector + Online Leaky-EMA Gyro Bias Estimator** (`lume_pose::StationaryDriftEstimator`):
  - **Entry condition**: Both bias-corrected angular speed `‖ω_raw - b‖ < ω_enter` (default `0.025 rad/s` ≈ `1.43°/s`) AND local gyro variation `‖ω_raw - ω_mean‖ < σ_enter` (default `0.008 rad/s` ≈ `0.46°/s`) must hold continuously for `T_hold = 250 ms`.
  - **Immediate exit condition**: Triggered on the **first sample** exceeding `ω_exit` (`0.035 rad/s`) OR `σ_exit` (`0.015 rad/s`), guaranteeing zero breakaway latency at head-motion onset.
  - **Online Bias Estimation**: While `POSE_FLAG_STATIONARY` is asserted, 3-axis gyro bias `b` updates via rate-independent discrete EMA (`α = 1 - exp(-Δt / τ)`, default `τ = 2.0 s`), clamped component-wise to `±0.10 rad/s` so deliberate slow head pans can never poison the bias estimate.
  - **Stationary Residual Clamp**: While confirmed stationary, residual yaw/angular noise below the stationary floor is clamped to zero so static text remains completely anchored.

### B1.3 Deadzone vs. Micro-Jitter Tuning
- **Choice**: **No hard velocity deadzone on raw orientation integration.** Hard deadzones create a perceptible "sticky breakaway" notch when scanning across wide virtual monitors.
- **Two-Layer Stabilization**:
  1. **Display Pose Layer**: Micro-tremor (< `0.005 rad/s` from MEMS noise and physiological pulse/breathing) is damped using an adaptive velocity-dependent One-Euro-style rotational filter on the rendered pose that reaches unity gain (zero added phase lag) above `0.03 rad/s`.
  2. **Scene Focus Layer (`lume-scene`)**: Focus stability is decoupled from display smoothing via explicit **inter-tile gap stickiness** (retaining focus across the narrow ~4° gap between adjacent tiles) and configurable dwell/hysteresis before QoS transitions, preventing bandwidth thrashing without sluggish head tracking.

### B1.4 Scanout Prediction Horizon & Recenter Semantics
- **Scanout Prediction (`lume_pose::predict_pose`)**:
  - Target timestamp: `t_target = t_next_vsync + t_mid_scanout_offset`.
  - Horizon clamp: `Δt = clamp(t_target - sensor_ts_ns, 0, MAX_PREDICTION_HORIZON_NS)` where `MAX_PREDICTION_HORIZON_NS = 25 ms` (normal operating range **8–14 ms** at 60 Hz with late-latching; **4–8 ms** at 90–120 Hz). If `target_ns <= sensor_ts_ns`, no backward extrapolation occurs.
  - Kinematics: Exact SO(3) body-frame right-multiplication exponential map `q(t + Δt) = normalize(q(t) ⊗ exp(½ · ω_body · Δt))` using a singularity-free 2nd-order Taylor expansion for `‖ω‖·Δt < 1e-4` and hemisphere sign alignment (`dot(q_pred, q0) >= 0`). Overshooting `MAX_PREDICTION_HORIZON_NS` smoothly decays `confidence`.
  - Accuracy bound: At typical rapid head angular acceleration `α = 5 rad/s²` and `Δt = 10 ms`, the unmodeled 2nd-order term `½ α Δt² = 0.00025 rad (0.014°)`, which is sub-pixel even on 45 PPD displays.
- **Smooth Recenter (`lume_pose::RecenterController`)**:
  - **Default mode (`YawOnly`)**: Zeroes horizontal yaw (`q_offset = R_y(-yaw)`) while preserving gravity-leveled pitch and roll so looking slightly up/down or tilting the head does not permanently bank the virtual horizon. An opt-in `FullOrientation` mode supports reclined use.
  - **Continuity**: Transitions via C¹ smoothstep Slerp over `12 ms` (hard ceiling `15 ms < 16.67 ms`, strictly **≤ 1 frame at 60 Hz** per Contract 2), maintaining shortest-arc quaternion hemisphere continuity and emitting `POSE_FLAG_RECENTER_ACK` on acknowledgement.

---

## Decision B2 — Scanout pacing and video ingress

### B2.1 Shared timing

The platform shell supplies the next presentation time, display interval, and render budget. The portable `FramePacer` schedules wakeup at `vsync - render_budget` and prediction at `vsync + interval / 2`. `Compositor::prepare_frame` reads the current `PoseProvider` at that wakeup, predicts to the scanout midpoint, and evaluates the curved scene and QoS changes. `set_pacer` applies display refresh and thermal budget changes to future ticks. A missed presentation is skipped and the next timestamp comes from the platform.

Pose timestamps and presentation targets use the same monotonic clock. `lume_pose::monotonic_now_ns()` provides a process-local epoch for in-process adapters. Platform clocks and out-of-process providers require an explicit mapping to that epoch.

### B2.2 Bounded video updates

The compositor owns one pending update per tile and accepts up to two unretired presentations. A newer sequence replaces a pending update immediately. Hidden tiles discard pending updates and reject new submissions until visible. Every submission transfers a frame lease, so rejected and superseded updates release their handles. Prepared updates keep their leases until the platform signals the final GPU read fence or cancels before submission.

A presentation includes the latest predicted pose and scene even when a tile has no fresh video. The native backend may reuse its own previous output. The Linux adapter returns C pool checkout tokens via the lease retirement path.

### B2.3 Vulkan draws and buffer lifetime

`VulkanCompositor` turns each `PreparedFrame` into visible tile meshes using `TilePlacement::point_at_uv`, the same cylinder used by pointer hit-testing. Each eye gets a view from the late-latched quaternion and externally supplied eye offset. The projection uses Vulkan's zero-to-one depth and a viewport for each eye in the packed output. Both SBS modes split the declared output width in half.

The backend borrows ready descriptors and imports their memory without a staging copy. Each tile caches up to four imports by allocation identity and layout metadata and evicts the least recently used entry when full. Going offline, becoming hidden, or removing the tile clears its cache. A file descriptor number or pointer alone cannot establish identity. The backend can request a fresh import when identity is unavailable. Cache hits still synchronize each producer handoff before sampling.

The driver returns a fence for all GPU reads. `VulkanCompositor` pins the import and frame lease through that fence, including after cache eviction. An import failure or rejected submission cancels the prepared frame. The backend settles any uncertain submission before returning an error. Shutdown quiesces outstanding work before releasing leases.

### B2.4 Hardware acceptance

The Android shell schedules curved-tile draws before the final display deadline and can reproject the last completed output at that deadline (B5). Use platform presentation deadlines and the smallest supported swapchain depth. The display path, queue depth and M2P budget (≤ 15 ms, target ≤ 10 ms) require measurement on the glasses.

The headless replays check stationary yaw over 15 simulated minutes, pose prediction at 60/90/120 Hz, and four asynchronous video streams. Mock submission also checks geometry, Vulkan projection, import reuse and out-of-order fence retirement. Native USB, video decode, GPU import, display deadlines and photon timings require device tests.

---

## Decision B3: Hardware Confidentiality Plugin/Profile Boundary & Cross-Platform Vulkan WSI

### B3.1 Zero NDA Leakage Principle
Open-source crates (`lume-pose`, `lume-scene`, `lume-render`, `lume-glasses`) **MUST NEVER** contain:
- Proprietary glasses USB VID/PID tables or vendor model codenames
- NDA-encumbered USB HID packet parsers or firmware blobs
- Confidential per-model optical distortion lookup tables or calibration dumps

### B3.2 Runtime profiles and pose drivers

- `lume_glasses::DisplayProfile::read` accepts [external display geometry](README.md#runtime-display-profiles). The platform loads private optical warp and calibration parameters through its external profile or out-of-tree backend.
- `lume_glasses::Glasses::attach` can own a Contract 2 `PoseProvider`, including a `Box<dyn PoseProvider>`, or borrow it through `&mut P`. Hardware backends normalize private IMU reports and calibration into `LumePoseSample`. An Android backend uses the [Android USB Host API](https://developer.android.com/develop/connectivity/usb/host) to enumerate devices and obtain permission. Device selection and packet decoding live in the out-of-tree backend.
- A local pose service or runtime plugin can implement the same contract. `lume_pose::SyntheticPoseProvider` supplies deterministic input for the public tests.

### B3.3 Native shell targets

The `native-vulkan` feature exposes live surface creation through the host's Vulkan dispatch. The host provides the window, layer or display plane and implements image import, GPU submission and presentation through `VulkanBackend`. A native handle belongs to its receiving process. IPC adapters obtain a local handle through OS buffer transport before building the descriptor.

| Platform | Display output | Zero-copy `FrameIngress` import | Timing source |
| :--- | :--- | :--- | :--- |
| **Android ARM64 (primary RK3566)** | `ANativeWindow` + `VK_KHR_android_surface` | `LUME_HANDLE_AHARDWAREBUFFER` (`5`), from MediaCodec via `VK_ANDROID_external_memory_android_hardware_buffer` | Android display frame timeline |
| **Windows (Direct-Plug)** | `VK_KHR_win32_surface` on the glasses monitor | `LUME_HANDLE_DXGI_SHARED` (`2`), via `VK_KHR_external_memory_win32` | Display refresh timing from DXGI |
| **macOS (Direct-Plug)** | MoltenVK with `VK_EXT_metal_surface` and `CAMetalLayer` | `LUME_HANDLE_IOSURFACE` (`3`), via Metal/MoltenVK | Display link |
| **Linux ARM64 (optional)** | DRM/KMS with Vulkan display extensions | `LUME_HANDLE_DMABUF_FD` (`1`), via Vulkan DMA-BUF import | Hardware CRTC VBlank |

For Android, enable `VK_ANDROID_external_memory_android_hardware_buffer` and `VK_EXT_queue_family_foreign`. Query `AHardwareBuffer` allocation size, memory types and format properties before creating and binding the sampled image. For an external format, use its nonzero token in the image and the sampler conversion. The query helper builds conversion parameters from the returned color model, range, swizzles and chroma offsets. Enable `samplerYcbcrConversion` when needed and use the same conversion on the sampler and image view. The shell waits for the producer's acquire fence before reading the buffer.

Windows imports the shared DXGI handle with its producer's Win32 external-memory handle type. MoltenVK uses the IOSurface through Metal objects. Linux duplicates the lease's file descriptor before Vulkan takes ownership and uses modifier support when the buffer is non-linear. `LUME_HANDLE_CPU_SHM` (`4`) is available for headless tests and the low-FPS fallback allowed by Contract 1.

[Android Vulkan surfaces](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_android_surface.html) · [Android Vulkan buffer import](https://docs.vulkan.org/refpages/latest/refpages/source/VK_ANDROID_external_memory_android_hardware_buffer.html) · [Android frame timelines](https://developer.android.com/ndk/reference/group/choreographer) · [Win32 Vulkan surfaces](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_win32_surface.html) · [MoltenVK guide](https://github.com/KhronosGroup/MoltenVK/blob/main/Docs/MoltenVK_Runtime_UserGuide.md)

---

## Decision B4 — TileControlBus event pump

`TileUpdates` reads the authenticated `tile.watch` stream after the Hub acknowledges subscription. It enforces the v1 schema and 64 KiB line limit. The shell applies each `tile.upsert` through the compositor. A mobile rotation changes the existing tile's width and height. An offline update discards pending video and resets the frame sequence for reconnect.

On the authenticated command connection, send `tile.qos` from the frame's changed directives before forwarding input for its focus. Derive a gaze ray from the late-latched pose or pass a pointer ray. A focused hit becomes a `pointer_abs` or `mouse_btn` event with normalized tile coordinates. A button release in the gap still goes to the online tile that retains focus, with both coordinates set to zero. The shell owns transport, response handling and resubscription.

## Decision B5 — Render once and late-latch scanout

| Approach | Trade-off |
| :--- | :--- |
| Direct tile pass to the swapchain | Reads each source once and saves intermediate storage. Head pose is fixed by the scene submission deadline. |
| Redraw the complete scene at scanout | Uses the most recent geometry and pose but repeats tile work, changes the late-pass duration with tile count and extends imported-buffer lifetimes. |
| Reproject a completed scene and composite a head layer | Adds two packed RGBA layers and a small scanout pass. The scanout pass is independent of source count and can run while a new scene is still in flight. |

Use the third approach for ATW. The scene fence releases the external frame leases and makes its layer pair eligible for presentation. The runtime picks the newest completed pair by its source vsync, including when fences signal out of order. The final pose query targets the next scanout midpoint. Backward reprojection rotates each final eye ray by `inverse(render_pose) * final_scanout_pose`, projects into the source eye, and blackens pixels outside the original eye footprint. The head layer uses the optical map without the orientation delta. This is rotational 3DoF reprojection. Eye-origin parallax, moving content and newly exposed scene areas require a fresh scene draw.

The external JSON profile stores an optional per-eye inverse Brown–Conrady map. Center and coefficients operate in normalized UV. For each coordinate use `2 * (uv - center)` before evaluating the radial and tangential polynomial, then scale by `0.5` and restore the center. The mesh uses one quad for identity or 64 × 64 cells per eye otherwise. Positive finite UV triangle areas are required. Per-fragment perspective division follows interpolation of the lens map, preserving the projection of a thin stroke under head rotation.

### Vulkan pipeline layout

Both passes use indexed triangle lists with `UINT16` indices, a single-sample color attachment, no culling and dynamic viewport and scissor. Set each viewport and scissor from the ABI and keep viewport height positive. Both SBS modes use half the packed image width per eye. Clamp warp sampling to a half texel inside the source eye to prevent sampling the other eye.

| Pass | Vertex binding 0 | Push constants at offset 0 | Fragment descriptors in set 0 |
| :--- | :--- | :--- | :--- |
| `tile` | 20 bytes. Location 0 `R32G32B32_SFLOAT` at 0, location 1 `R32G32_SFLOAT` at 12 | 80 bytes in vertex and fragment. Column-major `clip_from_world` at 0 and style `vec4` at 64 | Binding 0 is one `COMBINED_IMAGE_SAMPLER` for the tile |
| `warp` | 16 bytes. Locations 0 and 1 `R32G32_SFLOAT` at 0 and 8 | 80 bytes in fragment. Column-major reprojection matrix at 0 and packed eye UV rectangle at 64 | Bindings 0 and 1 are one `COMBINED_IMAGE_SAMPLER` each for world and head |

For `LUME_BOX_SAMPLE_RGBA`, bind a regular sampled image view and sampler. For `LUME_BOX_SAMPLE_YCBCR`, create the combined descriptor with the conversion sampler immutable at binding 0. The view must use the same conversion. Keep separate pipeline layouts for distinct immutable sampler configurations. Budget pool descriptors using the device's `combinedImageSamplerDescriptorCount`. On Android external formats also key the conversion by the queried external format and its conversion parameters. [Vulkan descriptor sets](https://docs.vulkan.org/spec/latest/chapters/descriptorsets.html) · [YCbCr conversion layout and pool sizing](https://docs.vulkan.org/guide/latest/extensions/VK_KHR_sampler_ycbcr_conversion.html)

Tile fragments feather alpha inward across one pixel using UV derivatives and tint the narrow rim when focused. Use premultiplied alpha blending with `ONE` and `ONE_MINUS_SRC_ALPHA` for both RGB and alpha. Render the world and head in a common RGB color space into sampled RGBA targets, with an RGBA8 color attachment as the lab baseline. Clear world to black and head to transparent. Draw the head over the world in the warp shader with blending disabled for the final attachment.

Transition the layers from color-attachment writes to shader reads with the corresponding Vulkan memory dependency. If scene and final draws use different queues, pass completion through a semaphore and transfer image ownership as needed. The host retains the latest completed pair and keeps any pair being sampled alive through its scanout read fence. It can keep a transparent sampled image at the head binding when there are no head tiles. Only reuse a render target after all of its reads have completed. The runtime clears the source on offline or removal, detach and quiesce. See the [shell callback sequence](README.md#vulkan-shader-and-final-scanout-integration).

## Decision B6 — Workspace geometry and focus

One cylinder per coordinate frame drives vertex placement and pointer intersection. The theater packs all tiles in one arc. The grid packs the upper and lower rows separately with a vertical gap. The packing preserves 16:9, portrait and ultrawide pixel aspect by fitting each tile's width and height together. A head-locked tile rotates with head yaw, pitch and roll and takes hit-test priority where it overlays a world tile.

Distance, scale and world yaw use a 250 ms cubic ease that begins at the current placement and follows the shortest yaw arc. Workspace recenter moves the tiles into view. Contract 2 pose recenter continues to settle within one 60 Hz frame. Optional focus dwell waits for continuous gaze on a candidate. The angular snap margin holds focus for small edge crossings. Commands still use Contract 3 visibility and deduplicated QoS. A button release follows retained focus when the pointer leaves its tile, including when it has already crossed into a neighbor.

## v0.2.0 replay and shader checks

| Lab check | Result |
| :--- | :--- |
| Stereo pipeline creation | Vulkan 1.1 SPIR-V link and reflection, RGBA tile, immutable YCbCr tile and warp pipeline creation on software Vulkan |
| Rotation and lens map | 25,165 comparisons against an analytic ray at 280–600°/s and 4–16 ms. Maximum 0.187 px and 0.00508° mapping error at 1920 px per eye. The unwarped reference reached 322.36 px. |
| 60-minute synthetic wear | 216,001 display frames, 1,800,001 IMU samples and 1,200 phone rotations. Zero focus errors in steady gaze windows. Jitter and yaw drift below 0.00001° after stationary lock in this replay. |
| Recenter | Pose acknowledgement at 2 ms and completion at 12 ms at 60 Hz. The 250 ms workspace ease had no same-frame jump and a 2.872° maximum frame-to-frame step for a roughly 29° move. |
| Timing | 9.667 ms maximum estimated sensor-to-scanout-midpoint age at 60 Hz in replay. One host debug soak measured C ABI step p50 2.4 µs and p99 31.6 µs. |
| Hub and ABI soak | 8 seeds × 1,024 ticks, 219 transient acknowledgements, 4 fatal acknowledgements, 1,213 interrupted writes, 10,834 pending fence polls and 2,401 tokens returned once. The mock reported 220 release errors after accounting for the returned token. |

The analytic warp test measures projection error under the supplied poses and synthetic optics. Optical readability, physical sensor-to-photon latency and real Android image import remain hardware acceptance measurements.

## Consequences & Trade-Offs

### Positive
- The default workspace builds and runs without a Vulkan SDK. The control bus uses Serde for JSON decoding, and Vulkan dispatch through Ash is opt-in.
- Strict runtime profile + IPC/ABI driver isolation ensures the public `GPL-3.0-only` repository passes Contract 4 (`tools/audit-public.sh`) cleanly while still supporting arbitrary third-party or vendor-supplied AR glasses.

### Risks & Mitigations
- **Slow temperature-induced yaw drift when continuously moving head**: Because online bias updates require 250 ms stationary windows, continuous head motion delays bias convergence. *Mitigation*: Allow users to trigger 1-click recenter (≤ 1 frame) anytime, and support optional factory static bias loaded from the external runtime profile.
- **Thermal throttling and display queuing**. RK3566 clock changes and the native window compositor can extend the time between submission and scanout. Measure GPU completion and actual presentation timing to set the render budget and identify when reprojection is needed.
- **Desktop presentation latency**. Measure the ≤ 16 ms Win/Mac M2P target on the glasses display under the native window compositor.
