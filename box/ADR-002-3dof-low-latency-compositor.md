# ADR-002: 3DoF Sensor Fusion, Low-Latency Compositor Pacing & Hardware Isolation Boundary

- **Status**: Accepted (Phase 1 Baseline)
- **Date**: 2026-12-02
- **Owner**: Principal Spatial Systems, 3DoF & Low-Latency Compositor Architect
- **Scope**: `box/crates/pose`, `box/crates/scene`, `box/crates/render`, `box/crates/glasses`
- **Contracts**: Implements Contract 2 (`PoseProvider`), consumes Contract 1 (`FrameIngress`), emits Contract 3 (`TileControlBus` QoS directives), obeys Contract 4 (Public Hygiene Gate).

---

## 中文决策摘要（给创始人的精简版）

这份架构决策解决三个直接决定 AR 眼镜「戴着晕不晕、画面跟不跟手、开源合不合规」的核心问题：

1. **决策 B1（3DoF 防飘移与跟手算法）**：
   - **默认只用 6 轴（陀螺仪 + 加速度计），默认不开磁力计**：室内桌面电脑、音箱和眼镜扬声器磁场干扰极强，开磁力计反而会突然「甩头」。俯仰/横滚靠重力自动拉正；水平偏航（Yaw）靠「静止检测 + 在线零偏学习」自动把慢慢飘走的漂移锁死。
   - **不设硬死区，消除抖动靠自适应平滑 + 焦点滞回**：硬死区会让轻轻转头时有「粘滞卡顿感」；改用随角速度变化的平滑滤波压住静止读字时的微抖，同时给凝视选屏加角度滞回，既跟手又不乱跳焦。
   - **只预测到下一次扫描中点（上限 25 ms，常态 8–14 ms）**：靠 `SO(3)` 指数映射外推，把头部转动到像素点亮的体感延迟压进 10 ms 目标线。
   - **一键回正（Recenter）**：默认只回正水平朝向（保留地平线不歪），在 1 帧内（≤ 15 ms）用四元数球面插值顺滑过渡，不闪屏、不跳变。

2. **决策 B2（RK3566 低延迟直显与重投影策略）**：
   - **跳过 Wayland/X11，直连 `DRM/KMS` + Vulkan 双缓冲**：普通桌面合成器自带 1–2 帧（16–33 ms）排队延迟，直接超标。AR 盒直接接管眼镜显示输出，按 VSync 倒推唤醒时间（Just-in-Time），在提交 GPU 渲染前最后一刻读取最新陀螺仪姿态（Late-Latching）。
   - **视频解码与 3DoF 刷新解耦**：远端视频丢包或降到 15 fps 绝不拖慢眼镜 60/90/120 Hz 的头部追踪；常态走单次渲染直出（省下 RK3566 宝贵内存带宽），仅在极端负载掉帧时触发异步时间扭曲（ATW）兜底，确保 M2P ≤ 15 ms（目标 ≤ 10 ms）。

3. **决策 B3（硬件保密隔离与跨平台 Vulkan 边界）**：
   - **开源仓库零私有信息**：公开代码绝不包含任何眼镜厂商的 USB VID/PID、私有 HID 协议、保密光学畸变表或校准文件。
   - **两层可插拔边界**：通用光学/显示器参数由运行期外部配置文件加载；受保密协议保护的私有眼镜驱动作为独立本地进程（通过 `LumePoseSample` 共享内存/IPC）或外部动态库接入，与开源渲染器彻底解耦。
   - **一套空间与 Vulkan 渲染核心跑三端**：RK3566 走 `DRM/KMS + DMA-BUF`，Windows 走原生 `Win32 Vulkan + DXGI`，macOS 走 `MoltenVK + IOSurface`。

---

## Context

LumeWorkspace renders up to 6 virtual desktop and mobile screens arranged on a curved spatial arc inside lightweight AR glasses, from either:

1. **Dedicated ARM64 AR Box (Primary — RK3566 / Mali-G52)**: Headless Linux box receiving hardware-decoded video via `DMA-BUF` (`FrameIngress`) and driving the glasses directly over DisplayPort/HDMI/USB-C Alt-Mode.
2. **Direct-Plug Windows / macOS**: Local GPU zero-copy capture (`DXGI` / `IOSurface`) composited alongside remote streams.

Because virtual screens contain dense code and text, even modest rotational latency (> 18 ms), slow yaw creep (> 0.5°/min), micro-jitter, or focus flicker immediately degrades readability and causes eye strain. Simultaneously, AR glasses hardware often carries vendor NDA obligations around USB HID report descriptors and optical calibration tables that must **never** leak into a `GPL-3.0-only` public repository.

---

## Decision B1: 3DoF IMU Sensor Fusion, Drift Suppression, Jitter Tuning & Scanout Prediction

### B1.1 Sensor Fusion Topology
- **Choice**: **6-axis Mahony-style nonlinear complementary quaternion filter** (gyroscope integration + gravity-gated accelerometer PI feedback) running at native IMU rate (**500–1000 Hz**, hard minimum **200 Hz** per Contract 2) on a dedicated non-blocking high-priority reader thread (`SCHED_FIFO` on Linux box, MMCSS `Pro Audio` / `Games` on Windows).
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

## Decision B2: RK3566 `DRM/KMS` VSync Pacing, Late-Latching & ATW Reprojection

### B2.1 Direct Display Ownership (No Desktop Compositor)
- **Choice**: On the dedicated RK3566 AR box, `box/crates/render` acquires the glasses display directly via **Vulkan `VK_KHR_display` / `VK_EXT_acquire_drm_display`** backed by atomic `DRM/KMS` page flips — **no Wayland compositor (Weston/Sway) and no X11 server** in the display path.
- **Rationale**: General-purpose desktop compositors introduce 1–2 frames (16.7–33.3 ms) of intermediate buffer queueing, immediately violating the 15 ms M2P gate.
- **Swapchain Discipline**: Strict **2-image swapchain** (`VK_PRESENT_MODE_FIFO_KHR`) locked to hardware CRTC VBlank completion timestamps (`drmCrtcGetSequence` / `VK_EXT_display_control`). Never allow 3+ queued swapchain images.

### B2.2 Just-in-Time (JIT) Pacing & Late-Latching Budget (60 Hz / 16.67 ms Period)
Rather than starting the next frame immediately after VBlank (which ages the head pose by ~14 ms before scanout), the compositor runs a **Just-in-Time wakeup loop**:

```text
|<------------------------ 16.67 ms VSync Period ------------------------>|
VBlank(N)                                                           VBlank(N+1)
|--- Sleep until T_wake (adaptively ~11.2 ms) ---|== Late-Latch + Render ==|-> Scanout
                                                 ^                         ^
                                        T_vsync - 5.5 ms           Atomic Flip Latch
                                   (Read 500-1000 Hz IMU pose,
                                    predict to T_mid_scanout)
```

| Pipeline Stage (60 Hz RK3566 Primary) | Budget | Notes |
| :--- | :---: | :--- |
| IMU sampling + USB HID arrival | `1.0–2.0 ms` | Dedicated 500–1000 Hz reader thread |
| JIT render window (`W_render`) | `4.0–5.5 ms` | Adaptive: `p99(GPU_time) + 1.5 ms` safety margin |
| Mali-G52 TBDR curved-quad pass | `(2.0–3.5 ms)` | Inside `W_render`; zero-copy `DMA-BUF` NV12 via `VK_KHR_sampler_ycbcr_conversion` |
| KMS commit guardband | `(1.5 ms)` | Inside `W_render`; guarantees latch before VBlank |
| Display scanout + OLED pixel response | `4.0–8.3 ms` | Compensated by `predict_pose` targeting `T_mid_scanout` |
| **Unpredicted Raw M2P** | **`9.0–15.0 ms`** | Meets hard **≤ 15 ms** ceiling even without prediction |
| **Predicted Effective M2P** | **`<= 10.0 ms`** | Meets **≤ 10 ms** target; drops to `6–8 ms` on 90/120 Hz panels |

### B2.3 Single-Pass Late-Latched Composition + Fallback ATW Reprojection
- **Decode / Compositor Decoupling**: Remote `RKMPP` decoders push `DMA-BUF` frames asynchronously into a bounded 3-slot ring per tile (Contract 1). The compositor always renders at native display refresh using the newest completed `DMA-BUF` per tile — network jitter or 15 fps peripheral throttling **never** stalls 3DoF head tracking.
- **Primary Fast Path (Single-Pass Direct Render)**: On RK3566's bandwidth-constrained shared LPDDR4 bus, rendering into an offscreen eye-buffer and then running a second full-screen ATW warp pass wastes ~300–600 MB/s of memory bandwidth per eye. Because our scene consists of low-poly curved cylindrical strips (≤ 6 tiles, ~64 triangles/tile, zero depth store), we record static draw commands early, update the camera MVP UBO via a host-coherent late-latched write immediately before `vkQueueSubmit`, and shade directly to the swapchain image in a **single Mali-G52 tile-local pass**.
- **Fallback ATW Reprojection Path**: If GPU render duration exceeds 70% of the frame interval or 2 consecutive VBlanks miss (e.g., during transient thermal throttling or complex overlay menus), the compositor engages a dedicated high-priority (`VK_QUEUE_GLOBAL_PRIORITY_REALTIME_EXT` when supported) **3DoF rotational TimeWarp pass** applying `H = K · R_new · R_old⁻¹ · K⁻¹` to the last completed swapchain surface right before VBlank. This preserves smooth head tracking during burst contention without paying extra DRAM bandwidth in steady state.

---

## Decision B3: Hardware Confidentiality Plugin/Profile Boundary & Cross-Platform Vulkan WSI

### B3.1 Zero NDA Leakage Principle
Open-source crates (`lume-pose`, `lume-scene`, `lume-render`, `lume-glasses`) **MUST NEVER** contain:
- Proprietary glasses USB VID/PID tables or vendor model codenames
- NDA-encumbered USB HID packet parsers or firmware blobs
- Confidential per-model optical distortion lookup tables or calibration dumps

### B3.2 Two-Tier Hardware Abstraction Boundary

```text
+-----------------------------------------------------------------------+
| Open-Source Core (GPL-3.0-only)                                       |
|  lume-pose (PoseProvider trait, LumePoseSample #[repr(C)], math)      |
|  lume-scene (Curved arc layout, gaze hit-test, FOV QoS)               |
|  lume-render (Shared Vulkan curved-quad compositor + WSI backends)    |
+-------------------+-----------------------------------+---------------+
                    |                                   |
     [Tier 1: Runtime Profiles]          [Tier 2: Pluggable Pose Backends]
     External JSON/TOML loaded at        (A) Preferred: Out-of-process pose
     runtime from system/user config         daemon publishing LumePoseSample
     (panel res, stereo layout, FOV,         over local SHM seqlock / IPC
     axis remap, optional generic        (B) Optional: Dynamic C-ABI plugin
     distortion coeffs / LUT path).          (lume_pose_driver_v1) loaded via
     Default: distortion-free pinhole        dlopen/LoadLibrary from explicit
     profile (hardware-corrected             runtime path (never compile-time
     birdbath optics).                       linked).
```

1. **Tier 1 — Declarative External Optics & Display Profiles**:
   - Loaded strictly from user/system runtime paths (e.g., `LUME_GLASSES_PROFILE` env var or standard OS config directories) — never baked into source control.
   - Expresses only hardware-agnostic geometry: panel dimensions, stereo packing (`mono`, `sbs_half`, `sbs_full`), nominal refresh rate, horizontal/vertical FOV, IMU-to-head mounting rotation matrix, and optional generic radial/tangential Brown-Conrady coefficients or external UV warp mesh path.
   - Built-in fallback is a clean distortion-free rectilinear profile suitable for optically corrected birdbath AR glasses and CI harnesses.
2. **Tier 2 — Out-of-Tree Pose Driver Isolation**:
   - **Preferred (Out-of-Process Pose Daemon)**: Hardware-specific USB HID drivers run as an isolated local service with minimal `hidraw`/USB privileges and stream `LumePoseSample` (`#[repr(C)]`, Contract 2) over a lock-free shared-memory seqlock ring or Unix socket / Windows Named Pipe. This delivers process crash isolation, clean privilege separation, and zero compile-time or link-time coupling to proprietary vendor SDKs.
   - **Optional (Dynamic C-ABI Backend `lume_pose_driver_v1`)**: For single-binary embedded deployments where licensing permits, a minimal versioned C vtable (`create`, `poll_latest`, `recenter`, `destroy`) exchanging only `LumePoseSample` structs may be loaded dynamically at runtime via an explicit path.
   - **CI & Offline Testing**: `lume_pose::SyntheticPoseProvider` implements `PoseProvider` deterministically in pure Rust, allowing full compositor, scene, and latency tests with zero physical glasses attached.

### B3.3 Cross-Platform Vulkan Surface & Zero-Copy Texture Parity
`box/crates/render` isolates platform WSI and `FrameIngress` memory import behind a minimal `DisplaySurfaceBackend` trait while keeping 100% of scene geometry, curved-strip shaders, late-latch UBO updates, and QoS logic shared:

| Platform | Display Output Backend | Zero-Copy `FrameIngress` Import | VSync Reference |
| :--- | :--- | :--- | :--- |
| **Linux ARM64 (RK3566)** | `VK_KHR_display` + `VK_EXT_acquire_drm_display` (`DRM/KMS`) | `LUME_HANDLE_DMABUF_FD` (`VK_EXT_external_memory_dma_buf` + `VK_KHR_sampler_ycbcr_conversion`) | Hardware CRTC VBlank (`drmCrtcGetSequence`) |
| **Windows (Direct-Plug)** | `VK_KHR_win32_surface` (borderless exclusive/direct swapchain on glasses monitor) | `LUME_HANDLE_DXGI_SHARED` (`VK_KHR_external_memory_win32` from WGC / D3D11) | `IDXGIOutput::WaitForVBlank` / DXGI frame latency waitable object |
| **macOS (Direct-Plug)** | `MoltenVK` (`VK_EXT_metal_surface` / `CAMetalLayer`) | `LUME_HANDLE_IOSURFACE` (`VK_EXT_metal_objects` / Metal `IOSurface` from ScreenCaptureKit / VideoToolbox) | `CVDisplayLink` / `CADisplayLink` |

---

## Consequences & Trade-Offs

### Positive
- Pure-Rust `#![forbid(unsafe_code)]` math and scene crates (`lume-pose`, `lume-scene`) run identically across ARM64 Linux, Windows, and macOS with zero external crate dependencies and deterministic unit tests.
- Single-pass JIT late-latching achieves **≤ 10 ms** effective M2P on modest RK3566 Mali-G52 hardware without wasting DRAM bandwidth on unnecessary intermediate warp buffers.
- Strict runtime profile + IPC/ABI driver isolation ensures the public `GPL-3.0-only` repository passes Contract 4 (`tools/audit-public.sh`) cleanly while still supporting arbitrary third-party or vendor-supplied AR glasses.

### Risks & Mitigations
- **Slow temperature-induced yaw drift when continuously moving head**: Because online bias updates require 250 ms stationary windows, continuous head motion delays bias convergence. *Mitigation*: Allow users to trigger 1-click recenter (≤ 1 frame) anytime, and support optional factory static bias loaded from the external runtime profile.
- **RK3566 GPU variance under thermal throttling**: Mali-G52 clock scaling can stretch render time beyond initial `W_render`. *Mitigation*: Continuously track rolling 99th-percentile GPU completion time to expand `W_render` adaptively (capped at `10 ms`), and engage fallback ATW if 2 consecutive VBlanks miss.
- **macOS MoltenVK compositor latency**: macOS window server enforces display pipelining that can add ~1 frame vs bare-metal `DRM/KMS`. *Mitigation*: Keep `ARCHITECTURE.md` desktop M2P budget at `≤ 16 ms` and enable direct-display fullscreen mode on the extended glasses screen where supported.
