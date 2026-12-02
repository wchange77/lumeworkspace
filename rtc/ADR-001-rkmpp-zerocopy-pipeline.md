# ADR-001: ARM64 Zero-Copy Hardware Decode Pipeline (`MiniRTC` -> `RKMPP` -> `Vulkan`)

- **Status**: Accepted
- **Scope**: `rtc/` media transport, hardware decode boundary, and `FrameIngress` v0.1 (`../docs/CONTRACTS.md`)
- **License Context**: LumeWorkspace core (`GPL-3.0-only`), upstream MiniRTC (`LGPL-3.0-only`)
- **Related Docs**: [ARCHITECTURE.md](../docs/ARCHITECTURE.md), [CONTRACTS.md](../docs/CONTRACTS.md)

---

## 核心决策摘要（中文速览）

为了让 ARM64 眼镜盒在 3–4 块虚拟屏并发下做到 **焦点屏端到端 <= 35 ms、转头零卡顿、不黑屏且开源合规**，本 ADR 拍板以下三项架构决策：

1. **A1（解码进程隔离，而非硬塞进 MiniRTC）**：不在 MiniRTC 内部直接链接 `rkmpp` 或芯片厂商 SDK，而是只在 MiniRTC `video_decoder_factory` 里加一个极薄的“裸码流导出插件”，把拼好的 H.264/H.265/AV1 帧通过共享内存交给独立的解码工作进程（`lume-decode-worker`）。这样既彻底隔离 `GPL-3.0` 与闭源/NDA 芯片驱动，又避免单路解码异常拖垮整个 3DoF 渲染进程，且几乎不改动上游 MiniRTC，额外跨进程开销仅约 `0.08–0.25 ms`。
2. **A2（`DMA-BUF` 直进 Vulkan 采样，跳过 RGA，每屏严格 <= 3 帧在途）**：硬件解码产出的 `NV12` / `P010` 图像不经过 RGA 转成 RGBA，而是通过 `DMA-BUF` 文件描述符直接导入 Vulkan（`VK_KHR_sampler_ycbcr_conversion`），由 GPU 在 3DoF 曲面合成时一次完成色彩转换，省下约 3 倍内存带宽并消除一次额外延迟。每块屏通过固定 3 槽位有界帧池（`lume_frame_pool`）管理在途帧：新帧到达立即淘汰未消费的旧帧并触发 `release_cb`，确保零内存泄漏、零阻塞解码线程。
3. **A3（三档动态 QoS 与 <= 150 ms 无黑屏关键帧恢复）**：按视野将每块屏分为 `focus`（焦点 1080p60）、`peripheral`（余光 720p15）和 `hidden`（视野外暂停发流、0 码率）。隐藏前由渲染器留存一份轻量级冻结帧副本，立即释放全部硬解 `DMA-BUF`；转头回看时通过“视野边缘 +15° 提前预唤醒 + RTCP PLI 与控制通道双路催发 IDR 关键帧 + 冻帧无缝衔接”，将恢复时间压在 `<= 150 ms`（典型 35–45 ms），全程不黑屏、不闪烁。

---

## Context & Hard Budgets

Per [ARCHITECTURE.md](../docs/ARCHITECTURE.md) and [CONTRACTS.md](../docs/CONTRACTS.md), the primary ARM64 AR Box must sustain:

- **Focus tile glass-to-glass latency (LAN)**: `<= 35 ms` at `1080p60`.
- **3DoF motion-to-photon latency**: `<= 15 ms` (target `<= 10 ms`), completely decoupled from remote decode stalls.
- **Concurrent load**: 1 `focus` tile (`1080p60`) + 2–3 `peripheral` tiles (`720p15`), with `hidden` tiles paused at `0` video packets and zero software H.264/H.265 fallback under normal load.
- **Contract 1 (`FrameIngress` v0.1)**: Zero-copy `DMA-BUF` handles, bounded `<= 3` in-flight frames per tile, and non-blocking `release_cb` (`<= 1 ms`).
- **Open-source & NDA isolation**: `GPL-3.0-only` application code MUST NOT depend on NDA-encumbered vendor blobs at compile or link time, and upstream MiniRTC (`kunkundi/minirtc`, `LGPL-3.0-only`) deltas must stay minimal for easy upstream merges.

---

## Decision A1: Raw Access-Unit Export to an Isolated Decode Worker

### Decision

**Adopt a thin `LumeNaluExportDecoder` shim inside MiniRTC's `video_decoder_factory` that exports reassembled Annex-B Access Units (AUs) to an isolated out-of-process decode worker (`lume-decode-worker`), instead of linking `librockchip_mpp` directly inside MiniRTC.**

### Alternatives Considered

| Criterion | Option 1: In-Process `rkmpp` in MiniRTC `video_decoder_factory` | Option 2 (Chosen): `LumeNaluExportDecoder` Shim + Isolated Decode Worker |
| :--- | :--- | :--- |
| **GPL-3.0 / NDA Isolation** | Fails Architecture Principle 3 whenever a SoC BSP ships NDA decode SDKs or non-GPL-compatible media libraries alongside or instead of Apache-2.0 `librockchip_mpp`. | Clean OS process boundary over an open IPC protocol (Annex-B AUs + Contract 1 metadata + `DMA-BUF` FDs). Open-source `lume-decode-worker-rkmpp` links `librockchip_mpp` out-of-process; proprietary/NDA SoC workers can implement the same wire contract out-of-tree without linking into GPL-3.0 binaries. |
| **Upstream MiniRTC Maintenance** | High merge burden: MiniRTC's native video pipeline assumes CPU NV12 / CUDA / `CVPixelBuffer` ownership and lacks Linux `DMA-BUF` release-fence lifecycles. | Minimal (~150 LOC) passthrough backend registered in `video_decoder_factory`, plus PLI/IDR and pause hooks. SRTP, FEC, NACK, jitter buffer, and RTP depacketization remain untouched in upstream MiniRTC. |
| **Fault Blast Radius** | A VPU driver hang, firmware timeout, or malformed bitstream crash kills the entire AR compositor (freezing 3DoF head tracking). | Worker crash or VPU wedge is isolated per-worker; supervisor restarts the worker and requests a fresh IDR while 3DoF rendering continues uninterrupted at display refresh rate. |
| **Handoff Latency** | ~0 ms (direct function call). | ~0.08–0.25 ms (`memfd` AU write + `SOCK_SEQPACKET` / `eventfd` wakeup), `< 0.8%` of the 35 ms focus budget. |

### Wire & Buffer Ownership Protocol

1. **Ingress Path (MiniRTC -> Worker)**:
   - MiniRTC runs normal SRTP decryption, NACK/FEC recovery, jitter buffering, and RTP depacketization.
   - `LumeNaluExportDecoder` writes the assembled Access Unit (Annex-B framing with inline SPS/PPS/VPS on keyframes) into a per-tile lock-free POSIX `memfd_create` ring buffer and notifies the worker via a 32-byte metadata packet `(tile_id, frame_seq, codec, flags, au_offset, au_len, capture_ts_us)` over a local Unix `SOCK_SEQPACKET` socket.
2. **Decode & Zero-Copy Egress (Worker -> `FrameIngress` Pool -> Vulkan)**:
   - On Rockchip ARM64 Linux, `lume-decode-worker-rkmpp` feeds packets to `RKMPP` (`MPP_DEC_SET_ENABLE_FAST_PLAY`, low-latency immediate output, zero B-frame reordering delay) backed by a bounded `MppBufferGroup`.
   - **One-time `DMA-BUF` registration**: Whenever a new `MppBuffer` is allocated (startup or resolution `INFO_CHANGE`), the worker registers `(buf_id, dmabuf_fd)` once via `SCM_RIGHTS` with the renderer bridge. Hot-path frame handoffs send only a 64-byte `LumeFrameDescriptor` envelope referencing `buf_id` (zero per-frame `SCM_RIGHTS` FD dup/close churn!).
   - When `release_cb(ctx, frame_seq)` fires from `lume_frame_pool`, the bridge sends a non-blocking 16-byte ack `(tile_id, frame_seq)` back to the worker, which decrements the `MppFrame` / `MppBuffer` reference count.

---

## Decision A2: Direct Vulkan `DMA-BUF` Import (`VK_KHR_sampler_ycbcr_conversion`) & Bounded `<= 3` Frame Pool

### Decision

**Import decoded `NV12` / `P010` `DMA-BUF` surfaces directly into Vulkan using `VK_KHR_sampler_ycbcr_conversion` (no RGA color-conversion pass), backed by a strict bounded `<= 3` in-flight per-tile frame pool (`lume_frame_pool`).**

### Why Direct Vulkan YCbCr Beats RGA Conversion

For a single `1080p` (`1920x1080`) frame:

- **RGA YUV->RGBA path (Rejected as primary path)**:
  - VPU writes NV12 (`3.11 MB`) -> RGA reads NV12 (`3.11 MB`) + writes RGBA8888 (`8.29 MB`) -> Mali GPU reads RGBA8888 (`8.29 MB`) = **`22.8 MB` DRAM traffic/frame**.
  - Adds a full synchronous RGA hardware queue hop (`+1.5–3.5 ms`), an extra 3-slot RGBA buffer pool (`~25 MB/tile` at 1080p, `~100 MB/tile` at 4K), and tight coupling to Rockchip-specific `librga` (including legacy DMA32 4 GB address constraints on older RGA cores).
- **Direct Vulkan `VK_KHR_sampler_ycbcr_conversion` (Chosen)**:
  - VPU writes NV12 (`3.11 MB`) -> Mali GPU samples bi-planar Y+UV directly inside the 3DoF curved-quad fragment shader (`3.11 MB` read) = **`6.22 MB` DRAM traffic/frame (~3.6x less bandwidth)**.
  - **0 extra hardware passes**, **0 extra intermediate RGBA surfaces**, and vendor-neutral Vulkan 1.1+ standard extensions (`VK_KHR_external_memory_fd`, `VK_EXT_external_memory_dma_buf`, `VK_EXT_image_drm_format_modifier`, `VK_KHR_sampler_ycbcr_conversion`).

### Pixel Formats, Strides, Modifiers & Cache Rules

1. **Vulkan Format Mapping**:
   - `LUME_FMT_NV12` -> `VK_FORMAT_G8_B8R8_2PLANE_420_UNORM` (`DRM_FORMAT_NV12`).
   - `LUME_FMT_P010` -> `VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16` (`DRM_FORMAT_P010`).
   - YCbCr conversion objects are immutable and cached per `(format, color_model=BT.709, range=ITU_NARROW|ITU_FULL)` parsed from stream VUI/SPS.
2. **Rockchip Compact 10-bit Handling**:
   - Some Rockchip VPU cores emit tightly packed 10-bit YUV420SP rather than MSB-aligned 16-bit-container `P010`. When a 10-bit stream cannot be emitted directly in standard `DRM_FORMAT_P010`, the **isolated decode worker** either negotiates 8-bit `NV12` output or performs the single-purpose unpack to standard `P010` internally before crossing Contract 1—guaranteeing `LUME_FMT_P010` is strictly standard MSB-aligned P010 for all Vulkan renderers.
3. **DRM Modifiers**:
   - Baseline interoperable layout is **linear (`modifier = 0`, `DRM_FORMAT_MOD_LINEAR`)** with explicit hardware-aligned `stride[2]` and `offset[2]` (`offset[0] = 0`, `offset[1] = hor_stride * ver_stride`).
   - AFBC (`DRM_FORMAT_MOD_ARM_AFBC(...)`) is opt-in at runtime only when `vkGetPhysicalDeviceImageFormatProperties2` reports `VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT` for the exact modifier.
4. **Zero Per-Frame Vulkan Import Churn**:
   - `box/crates/render` caches `(VkDeviceMemory, VkImage, VkImageView)` keyed by `(buf_id, width, height, format, modifier)` and destroys cached entries only on `INFO_CHANGE` reallocation or tile teardown.

### Bounded `<= 3` In-Flight Per-Tile Frame Pool (`lume_frame_pool`)

To enforce Contract 1's hard invariant (*max 3 in-flight frames per tile, immediate `release_cb` on supersede or scanout completion, `< 1 ms` non-blocking callback*), `rtc/include/lume_frame_ingress.h` and `rtc/src/frame_pool.c` define a deterministic 4-state slot pool (`capacity` in `1..3`, default `3`):

```
                    acquire()                  submit()
  [ FREE ]  ----------------------> [ ACQUIRED ] -------------> [ PENDING ] (max 1)
     ^                                   |                         |    |
     |        cancel_acquire() /         |                         |    | supersede / pause / drain
     |        stale epoch on submit      |                         |    +--> release_cb() -> [ FREE ]
     +-----------------------------------+                         |
     |                                                             | consume_latest()
     |                      release(token)                         v
     +<------------------ (after GPU VkFence) ---------------- [ CONSUMED ]
```

Key design invariants:
- **Strict capacity bound**: `acquired + pending + consumed <= capacity <= 3` at all times.
- **Latest-frame mailbox (`pending <= 1`)**: Submitting a newer frame immediately supersedes any unconsumed `PENDING` frame and fires its `release_cb` so stale buffers return to RKMPP immediately rather than waiting for the next vsync.
- **Non-blocking under GPU backpressure**: If all `capacity` slots are actively `CONSUMED` by GPU scanout (zero `FREE`, zero `PENDING`), `acquire`/`submit` returns `LUME_POOL_ERR_FULL` immediately—never blocking the decode thread and never freeing a `DMA-BUF` currently sampled by Vulkan.
- **Callback execution outside lock**: `release_cb` is ALWAYS invoked after releasing the pool mutex, preventing deadlocks and keeping mutex hold time `< 2 µs`.
- **Generational `LumeFrameToken` + monotonic `epoch`**: Tokens encode `(generation << 32) | (slot_index + 1)`, preventing double-release (`LUME_POOL_ERR_INVALID_TOKEN`). `pause()`, `resume()`, and `drain()` increment `epoch`, ensuring pre-pause acquired slots cannot inject stale frames after resume (`LUME_POOL_ERR_STALE_EPOCH`).

---

## Decision A3: Multi-Stream QoS Transitions & `<= 150 ms` Flicker-Free IDR Recovery

### Decision

**Drive per-tile codec and pool state strictly from Contract 3 (`tile.qos`) with asymmetric anti-thrash hysteresis, predictive `+15°` FOV pre-wake, dual-path IDR signaling, and a renderer-owned freeze-frame snapshot during `hidden` and resolution transitions.**

### Tier Allocation & Resource Budget

| Visibility Tier | Resolution / FPS Target | Bitrate Share | Pool & Decode State | VPU Load (RK3588) |
| :--- | :--- | :--- | :--- | :--- |
| `focus` (1 tile) | `1920x1080 @ 60 fps` | Priority (`8–12 Mbps`, ~65–70% budget) | Active; immediate IDR on promotion if resolution/tier changes | ~124 MP/s (~6% RKVDEC2) |
| `peripheral` (2–3 tiles) | `1280x720 @ 15 fps` | Bounded (`1.5–2.5 Mbps` each) | Active; latest-frame mailbox absorbs cadence mismatch | ~14 MP/s each (~2% total) |
| `hidden` (off-FOV) | `0 fps` (paused) | `0 kbps` video (`~2 kbps` SRTP/RTCP keepalive) | `lume_frame_pool_pause()` drains pending; renderer releases consumed `DMA-BUF` after freeze copy -> `0` in-flight buffers | `0 MP/s` |

### Anti-Thrash Hysteresis & Predictive Pre-Wake

- **Immediate promotion**: `peripheral -> focus` promotes immediately (`0 ms` delay) upon gaze/pointer focus lock.
- **Demotion damping**:
  - `focus -> peripheral`: `1500 ms` hold timer prevents brief head glances from churning encoder resolution.
  - `peripheral -> hidden`: `2500 ms` off-FOV grace timer before pausing stream and releasing VPU buffers.
- **Predictive `+15°` pre-wake band**: `box/crates/scene` monitors an expanded frustum (`FOV + 15°` margin). When a `hidden` tile enters the outer ring while rotating toward the viewport, `scene` proactively emits `tile.qos` (`visibility: "peripheral"`), overlapping 50–100 ms of IDR round-trip latency with head rotation before the tile pixels physically cross the display edge.

### `<= 150 ms` IDR Recovery Latency Budget (`hidden -> focus/peripheral`)

| Pipeline Stage | Typical (p50) | Congested LAN / Wi-Fi (p95) | Mechanism |
| :--- | :---: | :---: | :--- |
| 1. `scene` -> `hub` -> `rtc` QoS IPC | `< 1 ms` | `2 ms` | Local NDJSON Unix socket (`TileControlBus`) |
| 2. Pool resume + dual-path IDR request | `1 ms` | `4 ms` | `lume_frame_pool_resume()`, arm worker IDR gate; send both **RTCP PLI (RFC 4585)** and reliable control-channel resume/IDR request |
| 3. Remote hardware IDR encode | `10 ms` | `20 ms` | NVENC / VideoToolbox / VAAPI forced immediate IDR (zero B-frames, low-latency CBR/VBR) |
| 4. LAN IDR transmission (60–150 KB) | `6 ms` | `25 ms` | Paced RTP packetization; Ethernet preferred over Wi-Fi |
| 5. MiniRTC reassembly + RKMPP IDR decode | `8 ms` | `18 ms` | `memfd` handoff + VPU single-frame decode (`FAST_PLAY`), non-IDR tail packets discarded by IDR gate |
| 6. Pool submit -> Vulkan scanout | `8 ms` | `16 ms` | Next display vsync (`60–90 Hz`) |
| **Total Recovery Time** | **~34 ms** | **~85 ms** | **Hard SLA ceiling: `<= 150 ms`** (PLI retry debounce at `150 ms`, max 3 retries) |

### Eliminating Black-Screen Flicker

1. **`visible -> hidden -> visible` transitions**:
   - Right before releasing the last `CONSUMED` `DMA-BUF` upon `hidden`, `box/crates/render` blits one downscaled freeze-frame copy (e.g., `480x270` RGBA, `~500 KB` in GPU VRAM) into a tile-owned fallback `VkImage` and immediately calls `lume_frame_pool_release()`.
   - Result: **`0` RKMPP `DMA-BUF`s pinned during `hidden`**, yet when the user turns back toward the tile, the compositor renders the cached freeze-frame immediately (optionally with a subtle dim/resuming cue) and atomically swaps to live video the instant the first fresh IDR frame arrives via `consume_latest()`.
2. **`peripheral <-> focus` resolution transitions**:
   - When the remote encoder steps between `720p15` and `1080p60`, RKMPP signals `MPP_FRAME_FLAG_INFO_CHANGE` and reallocates its `MppBufferGroup`.
   - The compositor continues sampling the last `CONSUMED` frame (or freeze copy) during reconfiguration and swaps seamlessly once the new-resolution IDR frame is submitted—guaranteeing zero blank/black frames on resolution changes.

---

## Consequences & Verification Plan

### Positive Consequences
- Full compliance with `GPL-3.0-only` and NDA vendor isolation across Rockchip and future ARM64 SoCs.
- ~3.6x lower memory bandwidth on ARM64 SoCs vs RGA RGB conversion, leaving thermal headroom for 3–4 concurrent tiles.
- Strictly bounded memory and leak-free frame ownership enforced by unit-tested C11 primitives.

### Trade-offs & Mitigations
- **Extra worker process lifecycle management**: Mitigated by a lightweight supervisor in `rtc/` that monitors worker health and auto-respawns on crash with an immediate IDR request.
- **Compact 10-bit SoC quirks**: Mitigated by keeping any vendor-specific 10-bit repack strictly inside `lume-decode-worker-rkmpp` so `FrameIngress` v0.1 stays clean.

### Phase-1 Verification
- Canonical C11/C++17 header: [include/lume_frame_ingress.h](include/lume_frame_ingress.h).
- Reference bounded pool implementation: [src/frame_pool.c](src/frame_pool.c).
- Sanitizer-verified unit tests (ASan + UBSan): [tests/test_frame_pool.c](tests/test_frame_pool.c) verifying `<= 3` in-flight bound, exact `release_cb` accounting with zero leaks, concurrent producer/consumer safety, and `hidden` pause/drain/resume semantics.
