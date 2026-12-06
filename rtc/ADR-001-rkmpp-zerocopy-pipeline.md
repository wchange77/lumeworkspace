# ADR-001: ARM64 Zero-Copy Hardware Decode Pipeline (`MiniRTC` -> `MediaCodec` / `RKMPP` -> `Vulkan`)

- **Status**: Accepted, revision 6 (2026-12-03). Revision 6 adds transport adapters, Android tile admission and codec recovery. A2 remains conditional on the device's Vulkan import capabilities.
- **Target**: RK3566 AR box (4x Cortex-A55, Mali-G52 2EE, RK356x 4K60-class video decoder) running **Android ARM64** (primary). RK356x boards running Linux use the optional RKMPP worker.
- **Scope**: `rtc/`: MiniRTC export boundary, Android decode ingress (`lume_decode_ingress.h`), Android tile surface (`lume_rtc_android.h`, JNI), bring-up AU receiver (`lume_au_receiver.h`), per-tile QoS controller (`lume_tile_qos.h`), `lume-decode-worker` + ingress bridge (Linux), `FrameIngress` v0.1 ([CONTRACTS.md](../docs/CONTRACTS.md))
- **License context**: LumeWorkspace `GPL-3.0-only`; upstream MiniRTC `LGPL-3.0-only`; Android NDK platform libraries (`libmediandk`, `libnativewindow`); `librockchip_mpp` Apache-2.0
- **Evidence**: [BENCHMARKS.md](BENCHMARKS.md). Host numbers are measured; baseline RK3566 Android 11 decode, 30 min soak, and HEVC warm-resume numbers were measured on `v0.2.0`/`v0.3.0` hardware bring-up (glass-to-glass, Vulkan import, and post-`#98` re-measurements remain pending).

## Revision 6 — Transport, decode admission and recovery

`LumeVideoTransport` hands complete Annex-B AUs to the tile's existing ingress and converts the same QoS key-frame request into transport feedback. LAU1 uses its key request packet. A WebRTC adapter can do depacketization, authentication and loss repair in the transport, then send RTCP PLI or FIR through the same callback. Each adapter provides a single AU producer, monotonic receive timestamps and increasing sequence numbers with gaps for lost AUs. The tile C config, stats, JNI records and Contract 1 frame ABI keep their layouts.

Three UDP gap policies were prototyped with the same loopback receiver. Each trial delivered AU 1, then AU 3. In the reorder case AU 2 followed 2 ms later. In the loss case AU 2 stayed missing. Ranges cover five trials per policy.

| Policy | AUs delivered with reorder | Added wait with loss | Trade-off |
| :--- | :---: | :---: | :--- |
| Completion order | 2 of 3 | <0.01 ms | Immediate gap detection discards the reordered AU and interrupts the reference chain. |
| Fixed 20 ms hold | 3 of 3 | 20.06–20.13 ms | Recovers reorder at the cost of waiting the full window for each real gap. |
| Adaptive three-slot window | 3 of 3 | 4.06–4.10 ms | Recovers the same reorder and spends more time waiting only when arrival jitter warrants it. |

The adaptive receiver emits contiguous AUs immediately. A gap waits for 4 ms plus twice the EWMA of transit variation in focus, capped at 20 ms. Peripheral uses an 8 ms floor and a 40 ms cap. Expiry or slot pressure advances to the oldest complete AU and signals a gap. Pacing stats expose the estimate, chosen wait, actual hold and reorder or expiry counts. LAU1 retains its loopback default and is for trusted links.

The native scheduler admits one focus and five peripheral slots across at most six attached tiles. Sources provide 1080p60 focus and 720p15 peripheral streams. Tier changes that exceed admission leave the previous tier active. The hidden tier pauses the pool and source, parks decoder polling and releases the codec instance. The reader survives until the renderer returns any outstanding image. This releases the decode slot on hide while preserving the frame lease. Keeping codecs warm would avoid reconfiguration on wake at the cost of retaining decoder sessions for hidden tiles.

Android tiles send requests from the output thread with at least 40 ms between requests on a tile and 6 ms between dispatches across a scheduler. They retry twice at 45 ms intervals, then every second while the gate is closed. Shortening the former 60 ms interval put the third request inside the tested 150 ms recovery budget. A received IRAP or a hide cancels pending QoS feedback. Standalone Linux workers keep the original retry cadence.

MediaCodec recovery closes the output gate and pauses codec input. It first tries a flush after 5 ms, then can recreate the codec with 10 ms and 20 ms backoffs. The reader and any renderer leases survive these attempts. Input reports `-EAGAIN` during recovery and `-EIO` after the budget is exhausted. A hide and wake opens a fresh session. A valid post-recovery frame resets the attempt budget.

The host impairment lab measures a 200 ms blackout from the point at which delivery resumes. The host soak exercises four simultaneous losses and four simultaneous wakes with six active tiles. Device decode throughput and the SRTP adapter remain open verification items. See [BENCHMARKS.md](BENCHMARKS.md).

## Revision 5: Android packaging and a bring-up AU receiver

| Item | Rev 4 | Rev 5 | Why |
| :--- | :--- | :--- | :--- |
| What the app loads | Static `liblume_decode_ingress.a` | `liblume_rtc.so`: one `LumeRtcTile` = pool + ingress + optional receiver ([lume_rtc_android.h](include/lume_rtc_android.h)). The box renderer uses the C ABI in process, and the Java/Kotlin shell uses JNI (`org.lumeworkspace.rtc.LumeRtc`, [android/](android/README.md)) | One shared library, so the app needs no build-time knowledge of `rtc/` internals |
| Exported symbols | n/a | Only `lume_rtc_tile_*` and the 9 JNI entry points (version script). `NEEDED`: `libmediandk`, `libnativewindow`, `libm`, `libdl`, `libc` | Public NDK only; nothing internal leaks out |
| JNI | n/a | Thin. The handle is a `jlong` naming a slot plus generation in a 16-entry table, never a pointer. Results are `long[]` records, AUs come from direct `ByteBuffer`s. It never calls back into Java or attaches threads | Stale or forged handles cannot reach freed memory. Key-frame requests go to the receiver, or Java polls `STAT_IDR_REQUESTS` |
| AU source before MiniRTC | MiniRTC export shim only (not built yet) | "LAU1" receiver ([lume_au_receiver.h](include/lume_au_receiver.h)) over UDP (fragmented) or TCP. It feeds `push_au` and sends key-frame requests back on the same socket. `tools/lume_au_send.c` streams an Annex-B file and jumps to the next IRAP on request | Real streams on the box now. Bring-up only: no authentication or encryption, and it binds to loopback by default (`adb forward`) |
| Receiver sequencing | n/a | Delivers in completion order. Lateness is judged on the sender's `seq` within a stream: late AUs are dropped, and an AU overtaken by a newer complete one is abandoned. Delivered `seq`s are the receiver's own, dense from 1: +1 for the next AU, +2 after any gap or a new stream, so the ingress gates to the next IRAP. Another `stream_id` takes over only after 500 ms of silence, or at once on a new TCP connection | No reorder buffer and no added latency; the QoS controller already recovers from gaps. A sender `seq` that jumps or wraps cannot push decoder timestamps out of range, and a stray packet cannot interrupt a live stream |
| Receiver timestamps | n/a | Each AU is stamped with the box's `CLOCK_MONOTONIC` time at completion. The sender's `capture_ts_us` is carried on the wire but not used | `ready` stays decode + handoff on one clock |

Review fixes on revision 5 (PR #16):

| Issue | Fix |
| :--- | :--- |
| `lume_rtc_tile_destroy` could free the pool, then ignore the ingress's `-EBUSY` (a renderer release still inside the backend: the pool counts a frame as released before its `release_cb` returns) and free the tile, leaking the codec and reader | Stop, drain the pool, refuse while frames are consumed, then destroy the ingress first and return its `-EBUSY` with nothing freed; pool, receiver and tile go only after it succeeds |
| `start` published the ingress before the receiver had started, and its rollback destroyed it under concurrent `get_stats`; the tile's state fields were plain | The ingress stays local until both parts run, then is published with release ordering; `in` / `started` / `stopped` are atomics, `stopped` is set first, and `start` after `stop` is refused |
| A sender `seq` jump (≥ 2^54) or the top of the range overflowed the decoder's nanosecond timestamps, and a restart after it could wrap the numbering | Dense receiver-side numbering (above); `push_au` also refuses `seq` > 2^53 − 1 (`-ERANGE`), which covers JNI and the future MiniRTC shim |
| JNI handles were raw pointers: a stale, forged or concurrently destroyed handle meant a dangling pointer | Generational handle table: `-EINVAL` for stale/forged handles, `-EBUSY` from `nativeDestroy` while another call on the tile is in flight; negative `seq` / timestamps refused; `FindClass` references deleted |
| A packet that was then rejected could still become the UDP peer (key-frame requests sent elsewhere), and one stray `stream_id` packet could mute the live stream for good | The peer is taken only from packets that were used; a new `stream_id` must wait for 500 ms of silence (no blacklist of the old one) |
| `lume_rtc_tile_*` could be hidden by a parent build's `-fvisibility=hidden`; the library target had no public include path | `LUME_RTC_EXPORT` (visibility default) on the C ABI, checked with `-fvisibility=hidden`; `PUBLIC` include directory |
| Polish | `rx == NULL` guard in `request_idr`; stop checked inside the receive batch; overflow-safe fragment count and `EINTR` retry in `lume_au_send`; reserved header flag bits rejected |

PR #8 review, P2: `mc_release` freed its slot after `AImage_delete`. A saturated pool plus a concurrent renderer release could therefore race `AImageReader_acquireNextImage` into "no free slot", a spurious `-EIO`, and an IDR request. The slot is now cleared under the lock first. `test_saturated_release` catches the old order (1 decode error, 1 IDR request, a frame lost).

## Revision 4: Android primary, Linux RKMPP optional

| Item | Rev 3 | Rev 4 | Why |
| :--- | :--- | :--- | :--- |
| Box decode path | RKMPP in `lume-decode-worker` | AMediaCodec → AImageReader → AHardwareBuffer, in process ([Android path](#android-path-primary)) | The box runs Android ARM64 |
| Contract 1 handle | `DMABUF_FD` | `LUME_HANDLE_AHARDWAREBUFFER` (`AHardwareBuffer*`, one reference per frame until `release_cb`) | Contract 1 (main `0bcfcf3`) |
| Vendor isolation on the box | Our worker process | The platform's media codec service process; we link only NDK platform libraries | No vendor code in our process at all |
| QoS logic | Inside the worker | `lume_tile_qos`: one state machine used by the Android ingress and the Linux worker | One implementation of gate, retries and resume metrics |
| Errors | Gate + IDR | Gate + IDR, and frames still in the decoder are dropped until the next IRAP | No frame decoded from a broken reference is shown |
| Linux RKMPP | Primary | Optional backend, unchanged | Kept for Linux boards |

Review fixes on revision 4 (PR #8):

| Issue | Fix |
| :--- | :--- |
| `destroy()` could free the ingress while a `release_cb` was still inside the backend release | `release_cb` decrements the outstanding count only after the backend release returns; that decrement is its last touch of the ingress |
| A focus → hidden → focus toggle between the visibility check and the pool submit could let a pre-hidden frame into the resumed pool | Check + submit and visibility change + pool pause/resume are serialized (lock order `ctl_mu` → `mu`; key-frame requests outside both) |
| A resume counted as done although the pool refused the frame | A frame counts as shown, and ends a resume, only on `LUME_POOL_OK` |
| A codec stuck in error made the output thread spin a core | 5 ms back-off after each decoder error (also in the Linux worker) |
| Opaque (AFBC) buffers may report `AHardwareBuffer_Desc.stride == 0` | Stride falls back to the visible width; the crop is checked on both axes |
| Image-ready counter could drift; waits used `CLOCK_REALTIME` | A per-render notification flag; condition waits on `CLOCK_MONOTONIC` |
| peripheral (720p) → focus (1080p) could need a codec reset | `max-width`/`max-height` (default: the 1920x1080 focus tier) enable adaptive playback |
| An IRAP that revealed a `seq` gap still triggered an IDR request | No request when the AU after the gap is itself an IRAP |

## Revision 3: review hardening (PR #4)

| Item | Rev 2 | Rev 3 | Why |
| :--- | :--- | :--- | :--- |
| AU `seq` | Gaps detected; a repeat or step back counted as a gap | Strictly increasing. A repeated or backwards `seq` is rejected as malformed and never reaches the decoder. A decoder that outputs a `seq` already in flight has that frame dropped | RELEASE matches frames by `seq`, so an aliased `seq` could free the wrong buffer or pull `min_out_seq` back |
| Failed FRAME send | Worker always reclaimed the slot | Reclaims only if the slot still holds that buffer | A RELEASE racing the failed send would otherwise free the buffer twice |
| Release backlog | Retried by 2 ms polling, only while the bridge thread already knew about it | `eventfd` wakeup when the backlog goes 0 → 1, then `POLLOUT`. `stop`/`destroy` flush with a bounded wait (250 ms) | A `release_cb` that hit EAGAIN on the renderer thread could wait forever |
| 0-byte message with fds | Read as EOF; fd leaked | Rejected (`-EPROTO`), fds closed | A SEQPACKET 0-byte read is indistinguishable from EOF |
| Bridge geometry | Chroma row = `width` samples; modifier unchecked | Chroma row = `ceil(width/2) × 2` samples; only `modifier == 0` accepted | Odd widths; v0.1 describes linear layouts only |
| MPP setup | Output-timeout result ignored | Open fails without it; buffer group freed if attach fails; plane offset computed in 64 bits with overflow check | Without the timeout the worker cannot shut down |

## Revision 2 at a glance

| Item | Rev 1 | Rev 2 | Why |
| :--- | :--- | :--- | :--- |
| AU transport | `memfd` ring + `SOCK_SEQPACKET` metadata | AUs as ≤128 KB fragments directly over `SOCK_SEQPACKET` | No shared memory across the fault boundary, no ring reclamation protocol. The copy costs well under a millisecond (host: whole worker round trip p99 0.15–0.22 ms) |
| Frame handoff | `buf_id` registry + one-time `SCM_RIGHTS` | One `SCM_RIGHTS` fd per frame, closed on `release_cb` | The handle lives exactly as long as Contract 1 says. No registry, no generations, no fd-number reuse hazard in the renderer's import cache |
| Worker topology | Unspecified | One worker process per tile | One crash or VPU wedge costs one tile |
| Loss handling | PLI retry every 150 ms | Seq-gap → IDR gate; retries at 60 ms ×3, then every 1 s | One lost IDR with a 150 ms retry breaks the 150 ms SLA by itself |
| VPU load table | RK3588 figures | RK3566 figures | Wrong target |
| A2 fallback | RGA only | Two-plane zero-copy shader path first, RGA last | Keeps zero-copy if the driver lacks `samplerYcbcrConversion` |
| 10-bit | Unpack inside worker | v0.1 box profile is 8-bit only | Unpacking 1080p60 on the CPU would eat about one A55 core |
| Jitter buffer | Not specified | Per-tier policy (A3) | Required by the assignment |

---

## Android path (primary)

```
MiniRTC export shim ── push_au(seq, ts, AU) ──▶ lume_decode_ingress ──▶ AMediaCodec (vendor codec runs in the
     ▲                                              │  lume_tile_qos      platform media codec service)
     └──── request_idr → RTCP FIR/PLI ◀─────────────┘                          │ renders into
                                                                               ▼
 renderer (Vulkan) ◀── LumeFramePool (≤3) ◀── AHardwareBuffer ◀── AImageReader (PRIVATE, GPU_SAMPLED_IMAGE, 4 images)
```

**Process topology (A1 on Android).** The ingress runs in the renderer's process, and the decoder is driven through the public NDK (`libmediandk`, `libnativewindow`, API 28+). This meets A1's goals without our own worker process:
- **Vendor isolation.** The vendor's codec component already runs out of our process, inside the platform's media codec service. Our process loads only platform system libraries, dynamically, so no vendor code is part of what we build or ship.
- **Fault isolation.** A codec crash or reclaim reaches us as MediaCodec errors, not as a crash of the compositor.
- **Contract 1 fit.** Contract 1's `AHARDWAREBUFFER` handle is an `AHardwareBuffer*`, which only means something in-process. Moving frames across processes would add `AHardwareBuffer_sendHandleToUnixSocket` and a fresh Vulkan import per frame.

**Zero copy (A2 on Android).**
- **Producer.** The decoder renders into an `AImageReader` created with `AIMAGE_FORMAT_PRIVATE` and `AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE`. The codec picks the buffer layout, compressed formats included, and the GPU samples the same buffer.
- **Vulkan import.** `VK_ANDROID_external_memory_android_hardware_buffer` with a `VkExternalFormatANDROID` and an external-format `VkSamplerYcbcrConversion`. The layout comes from `vkGetAndroidHardwareBufferPropertiesANDROID`; the descriptor's stride and offset are informational (opaque buffers that report stride 0 get the visible width, because Contract 1 consumers require a non-zero stride). Imports are cached per buffer, using `AHardwareBuffer_getId` on API 31+, because the decoder cycles through a small fixed set. The format reported is `NV12`, the 8-bit box profile.

**Handle lifecycle.**
- **Per frame:** one `AImage` (acquired from the reader) and one explicit `AHardwareBuffer_acquire`.
- **`release_cb`:** `AHardwareBuffer_release`, then `AImage_delete`, which returns the buffer to the decoder. It runs once per frame, from any thread, in microseconds.
- **Every exit uses `release_cb`:** supersede in the pool, pause, drain, frames rejected by the pool, frames dropped by QoS, decode errors and teardown.
- **Teardown:** `lume_decode_ingress_destroy()` returns `-EBUSY` while frames are still in the pool, or while a `release_cb` is still running, so the decoder never closes under the renderer.

**Bounded memory.**

| Stage | Bound | Enforced by |
| :--- | :--- | :--- |
| FrameIngress pool | 3 frames per tile | `lume_frame_pool` |
| Ingress | 4 frames out (pool + the one being submitted); a repeated `seq` is dropped | `decode_ingress.c` |
| Image reader | 4 acquired images; beyond that `acquireNextImage` fails and the codec waits | `AImageReader` `maxImages` |
| Codec input | `max-input-size` 2 MB; larger AUs are refused and the tile gates to an IDR | `backend_mediacodec.c` |

**Codec setup.**
- **Mode.** Sync mode, `low-latency = 1` (API 30+, ignored before) and `priority = 0` (realtime). No vendor-specific keys.
- **Timestamps.** `pts = seq`, and the surface timestamp carries it back to the image, so each frame keeps its `frame_seq`.
- **Parameter sets.** IDR AUs carry SPS/PPS(/VPS) inline (A3).
- **Threads.** `push_au` runs on the RTC decode thread and waits at most 4 ms for an input buffer; on timeout the AU counts as lost and the tile gates to an IDR. Frames are submitted from the ingress's own output thread.
- **Visibility vs. submit.** A visibility change and a frame submit never interleave, so no frame decoded before a hide enters the pool after the next resume. A resume ends with the first frame the pool accepts.
- **Errors.** Revision 6 bounds recovery and parks a codec that exhausts its attempts.
- **Size changes.** `max-width`/`max-height` default to the 1920x1080 focus tier (or the config's own maximum), so promoting a tile from 720p to 1080p needs no codec reset.

**No software fallback.** AOSP software decoders (`c2.android.*`, `OMX.google.*`, `c2.google.*`) are refused at open (`-ENODEV`). This is a name check, because the NDK has no "is hardware" query before API 36 (`AMediaCodecInfo_getKind`); the check moves to that query once the box image is API 36+.

**Verification.**
- Built and link-checked with NDK r28 for `arm64-v8a`, `android-28`, with `--no-undefined`. The only `NEEDED` entries are `libmediandk`, `libnativewindow`, `libc` and `libdl`.
- `tests/test_mediacodec_ingress.c` runs the real `backend_mediacodec.c` and `decode_ingress.c` on Linux and macOS CI against a fake NDK (`tests/fake_ndk/`). The fake has refcounted buffers, a bounded reader, codec back-pressure, fault injection, and a decoder that emits a corrupt frame whenever it is fed a frame without its reference.

---

## Decision A1 (Linux RKMPP, optional): Raw AU export to an isolated per-tile decode worker

**Decision.** MiniRTC gets a thin export decoder (`LumeNaluExportDecoder`, about 150 LOC) in `video_decoder_factory`. It hands each reassembled Annex-B access unit to `lume-decode-worker`, a separate process per tile. MiniRTC never links `librockchip_mpp` or any SoC SDK.

| Criterion | In-process `rkmpp` in MiniRTC | **Chosen**: export shim + worker process |
| :--- | :--- | :--- |
| License / NDA isolation | Workable for Apache-2.0 MPP, but any NDA SoC SDK would end up inside a GPL-3.0 binary | Vendor code exists only in the worker. `librockchip_mpp` is linked **dynamically** (CMake accepts only `librockchip_mpp.so`). An NDA SoC backend is a separate program speaking [`lume_rtc_wire.h`](include/lume_rtc_wire.h) and is never linked into GPL-3.0 code |
| Upstream merge cost | High (MiniRTC assumes CPU/CUDA/CVPixelBuffer frames) | Minimal: SRTP, NACK/FEC, jitter buffer and depacketization stay upstream |
| Fault blast radius | VPU hang or malformed stream kills the compositor (3DoF freezes) | One tile freezes on its last frame; supervisor restarts the worker, which asks for an IDR on start |
| Added latency | ~0 | Measured on host: AU IPC + worker + frame IPC + pool submit p99 0.14–0.84 ms (the upper end on a loaded shared host), max ≤ 4.1 ms. A55 *estimate*: ≤ 1 ms, which leaves ≥ 9 ms of the 10 ms budget for decode |

**Wire protocol** ([`include/lume_rtc_wire.h`](include/lume_rtc_wire.h), v1). Two AF_UNIX `SOCK_SEQPACKET` channels per worker:

1. **AU channel** (RTC ⇄ worker). `LUME_WIRE_AU` fragments (40-byte header + ≤128 KB payload), `LUME_WIRE_CTRL` (pause / resume / stats), and `LUME_WIRE_IDR_REQUEST` back to the RTC side, which forwards it as RTCP PLI. All sends are `MSG_DONTWAIT`. EAGAIN drops the AU and never blocks the RTC thread.
2. **Frame channel** (worker ⇄ renderer bridge). `LUME_WIRE_FRAME` (72 bytes) carries exactly one DMA-BUF fd via `SCM_RIGHTS`. `LUME_WIRE_RELEASE` (16 bytes) returns it. The bridge ([`lume_ingress_bridge.h`](include/lume_ingress_bridge.h)) checks geometry against the buffer size (`lseek(fd, 0, SEEK_END)`), because the worker parses untrusted bitstreams. It then calls `lume_frame_pool_submit_direct()`. `release_cb` closes the fd and queues the RELEASE message, a few microseconds and never blocking. If the worker is not reading, the message waits in a bounded backlog; the bridge thread is woken through an `eventfd` and sends it as soon as the socket is writable (`POLLOUT`).

**Loss model.** AU `seq` is contiguous and strictly increasing. A repeated or backwards `seq` is rejected as malformed. Any gap, whether a dropped, truncated or network-lost AU, closes the worker's IDR gate. The worker discards AUs until the next IRAP and sends an IDR request. Frames decoded before the gate reopened are dropped (`min_out_seq`), so nothing stale reaches the screen.

**Zero software fallback.** This is structural. The worker contains no software decoder. Backends are `rkmpp` and `null`; the null backend is test-only, has to be requested explicitly, and emits `LUME_HANDLE_CPU_SHM`. `--gates` requires `backend == rkmpp`. When MPP fails, the worker reports decode errors, asks for an IDR, or exits for the supervisor. It never quietly burns CPU.

**Renderer obligations (documented in the bridge header).** `vkAllocateMemory` with `VkImportMemoryFdInfoKHR` takes ownership of the fd it is given, so the renderer must `dup()` first. It caches imports by dma-buf inode (`fstat().st_ino`), not by fd number. MPP cycles a small fixed set of buffers, so after warm-up there is zero per-frame Vulkan import work.

---

## Decision A2 (Linux RKMPP, optional): Direct DMA-BUF import into Vulkan, bounded pools

**Decision.** Decoded linear NV12 DMA-BUFs go straight into Vulkan, with no RGA pass:

1. **Primary**: a `VK_FORMAT_G8_B8R8_2PLANE_420_UNORM` image over the imported DMA-BUF (`VK_EXT_external_memory_dma_buf` + `VK_EXT_image_drm_format_modifier`, explicit `stride[]`/`offset[]`), sampled through `VkSamplerYcbcrConversion` (BT.709, range taken from the VUI).
2. **Fallback, still zero-copy**: if the driver lacks `samplerYcbcrConversion` for this format, import the same DMA-BUF as two linear images, `R8` (Y at `offset[0]`) and `R8G8` (CbCr at `offset[1]`), and convert in the tile fragment shader. This needs only DMA-BUF import plus explicit-layout modifiers.
3. **Last resort**: RGA NV12→RGBA. It adds a hardware hop of about 1.5–3.5 ms and roughly 3.6x DRAM traffic per frame (22.8 MB vs 6.2 MB at 1080p).

Which path ships is decided by `vulkan.txt` from `box-bench.sh` on the actual box image (vendor `libmali` or Mesa PanVK on Mali-G52). That check is the condition attached to this ADR.

**Formats.** Linear (`modifier = 0`; the bridge rejects any other modifier in v0.1), `offset[1] = hor_stride * ver_stride`. The v0.1 box profile is **8-bit only**. RK356x emits Rockchip compact 10-bit, which is not MSB-aligned P010, and repacking 1080p60 on A55 cores costs roughly one core. So the worker rejects 10-bit and AFBC output as a decode error, and senders encode 8-bit for the box. `LUME_FMT_P010` stays in the contract for other producers.

**Bounded memory (deterministic latency, no OOM):**

| Stage | Bound | Enforced by |
| :--- | :--- | :--- |
| FrameIngress pool | 3 frames per tile (≤1 pending + ≤2 held by GPU in the reference renderer cadence) | `lume_frame_pool` (supersede, never block) |
| Bridge | 8 fd slots per tile, 64-entry release backlog | `ingress_bridge.c` |
| Worker → bridge | ≤6 outstanding frames; excess frames are dropped, never queued | `decode_worker.c` `MAX_OUT` |
| MPP DRM buffer group | ≤20 buffers per tile (DPB ≤15 + 3 + 2). Worst case ≈ 62 MB focus + 3×28 MB peripheral | `mpp_buffer_group_limit_config` |

**RK3566 VPU budget (estimate).** A 4K60-class decoder is about 498 MP/s. Focus 1080p60 is 124 MP/s (25%) and three 720p15 peripheral tiles are 41 MP/s (8%), so about 33% total. Headroom covers IDR bursts and resolution switches.

---

## Decision A3 (both paths): Focus QoS, off-FOV pause and ≤150 ms flicker-free recovery

**Tiers** (driven by Contract 3 `tile.qos`; sender encodes CBR, no B-frames, zero-latency, 1-frame VBV):

| Tier | Resolution / FPS | H.264 / H.265 bitrate | Decode state |
| :--- | :--- | :--- | :--- |
| `focus` (1 tile) | 1920x1080 @ 60 | 8–12 / 5–8 Mbps | Active |
| `peripheral` (2–3) | 1280x720 @ 15 | 1.5–2.5 / 1–1.5 Mbps | Active; the pool mailbox absorbs cadence |
| `hidden` | 0 fps | 0 video (SRTP/RTCP keepalive only) | Paused, 0 DMA-BUFs pinned |

- **Hysteresis**: promotion to `focus` is immediate. `focus → peripheral` waits 1500 ms and `peripheral → hidden` waits 2500 ms. `scene` pre-wakes a hidden tile to `peripheral` when it enters an FOV+15° ring while the head is turning toward it. Dwell and hysteresis are applied in `scene` (ADR-002); `rtc/` applies each `tile.qos` directive as it arrives.
- **Bandwidth shortfall order**: peripheral 720p15 → 540p10 → hidden (least recently focused first), then focus 60 → 30 fps. Focus resolution never drops. The bandwidth estimate is smoothed with an EWMA and asymmetric hysteresis: step down after a ≥10% drop and ≥300 ms; step up after a ≥25% rise and ≥2 s.
- **Thermal**: SoC ≥ 85 °C caps peripheral at 10 fps; ≥ 95 °C hides peripheral tiles (they show their freeze frame). Focus is touched last.

**IDR (keyframe) policy.** There is no periodic IDR, because periodic IDRs put bitrate spikes on the focus tile. IDRs are on demand only: worker start, resume, seq gap and decode error. The receiver retries at 60 ms ×3 and then every 1 s until a key frame arrives. The sender coalesces requests that arrive within 40 ms of its last forced IDR and must emit the IDR on the next frame. IDR AUs carry inline SPS/PPS(/VPS). If an encoder only provides them out of band, the MiniRTC shim prepends the cached copies.

**Jitter buffer per tier** (MiniRTC side, implemented with the export shim):

| Tier | Target delay | Missing-packet wait | On transition |
| :--- | :--- | :--- | :--- |
| `focus` | 0 playout delay (render on completion); jitter estimate capped at 1 frame (16.7 ms) and decays back | min(RTT + 5 ms, 20 ms), then drop the frame → gap → IDR | `peripheral → focus`: drop queued frames older than the new target immediately |
| `peripheral` | ≤ 1 frame (66 ms at 15 fps) | 2 × RTT | — |
| `hidden` | — | — | Flush the jitter buffer and NACK/RTX history; send no PLI |
| resume | Reset estimator to tier defaults | — | Discard everything before the IDR (the worker gate enforces this too) |

The cap and decay are deliberate. A receiver that lets its jitter buffer grow after a loss burst and never shrinks it back gets stuck at 60–100 ms of glass-to-glass latency, which breaks the 35 ms focus budget silently.

**≤150 ms recovery budget (`hidden → focus`):**

| Stage | p50 | p95 | Status |
| :--- | :---: | :---: | :--- |
| `scene → hub → rtc` QoS IPC | <1 ms | 2 ms | estimate |
| Resume + IDR request (in-band CTRL, PLI) | 1 ms | 4 ms | estimate |
| Remote IDR encode | 10 ms | 20 ms | estimate (sender) |
| LAN transfer of 60–150 KB IDR | 6 ms | 25 ms | estimate |
| IDR gate + hardware decode + handoff | ≤ 10 ms | — | host-measured pipeline overhead; RK3566 decode pending |
| Next vsync | ≤ 16.7 ms | 16.7 ms | measured (host) |
| **Total** | **~45 ms** | **~85 ms** | SLA 150 ms |

Self-test, host (null decoder, 40 ms simulated IDR delay, 8 ms simulated decode): worst resume to first displayed frame 66.7 ms over 19 cycles ([BENCHMARKS.md](BENCHMARKS.md)). Android path on the host (fake NDK, 30 ms simulated IDR delay, 3 ms simulated decode): worst hidden → first frame in the pool 36.8 ms over 3 resumes per run.

**No black frames.**
- Before hiding, the renderer keeps a small freeze-frame copy (e.g. 480x270 RGBA), then pauses the pool and releases every held frame: 0 DMA-BUFs pinned while hidden. The self-test checks that 0 AUs reach the worker while hidden.
- On resume, the freeze frame stays on screen and is swapped in one step for the first post-IDR frame. Pre-pause frames cannot surface, because the worker sets `min_out_seq = ∞` on pause and the bridge drops anything the pool rejects.
- On `peripheral ↔ focus` resolution changes, MPP reports `info_change`. The renderer keeps sampling the last frame it holds until the new-resolution IDR arrives.

---

**Per-tile QoS controller ([`lume_tile_qos.h`](include/lume_tile_qos.h)).** A pure state machine with a caller-supplied clock, used by both the Android ingress and the Linux worker. It consumes Contract 3 `tile.qos` visibility and the tile's decode events:

| Event | Effect |
| :--- | :--- |
| → `hidden` | Pause the pool (pending frames are released), refuse every AU (0 decode work), send no key-frame requests, mark everything decoded so far stale |
| `hidden` → `focus` / `peripheral` | Resume the pool, request an IDR **immediately** (reason RESUME), refuse non-IRAP AUs until a clean IRAP |
| `focus` ↔ `peripheral` | Nothing: the sender changes resolution with an IDR of its own |
| `seq` gap / decoder error | Gate + IDR request (GAP / DECODE_ERROR); on error, frames already inside the decoder are dropped until the IRAP. No request when the AU after a gap is itself an IRAP |
| Repeated or backwards `seq` | Refused (STALE) |
| IDR not arriving | Retry at 60 ms ×3, then every 1 s |
| First frame shown after resume | Records the resume latency (count, max, mean, over-budget count against 150 ms). "Shown" = accepted by the pool (Android) or sent to the bridge (Linux) |

## Verification status

| Claim | Verified where | How |
| :--- | :--- | :--- |
| ≤3 in flight, exact `release_cb` accounting, pause/drain/resume | mac (clang) + Linux (gcc), ASan/UBSan, TSan | `tests/test_frame_pool.c` |
| AU splitting matches the encoder's frame count | mac, real x264/x265 streams (AUD, SEI, repeated headers) | `tests/test_annexb.c` + ffprobe cross-check |
| End-to-end zero-copy identity, no fd/frame/memory leaks, 0 traffic while hidden, recovery after every resume and every simulated loss, multi-fragment AU reassembly | Linux, ASan/UBSan and TSan, CI | `lume-rtc-selftest` (`ctest`) |
| IPC edge cases: 0-byte `SCM_RIGHTS`, duplicate and backwards `seq`, release backlog wakeup and teardown drain | Linux, ASan/UBSan and TSan, CI. Each case fails when its fix is reverted | `tests/test_ipc.c` |
| QoS controller: gate, retries, hidden/resume, stale `seq`, resume metrics | mac + Linux, CI | `tests/test_tile_qos.c` (virtual clock) |
| Android path: AHardwareBuffer lifecycle on supersede/pause/drain/error/teardown, 0 decode work while hidden, IDR on resume, no corrupt or pre-resume frame shown, software codecs refused | mac + Linux, ASan/UBSan and TSan, CI; 15 mutations of the guarantees (8 + 7 for the PR #8 review fixes) each fail a test | `tests/test_mediacodec_ingress.c` (real backend on the fake NDK) |
| Bring-up receiver: reordered, duplicate and lost fragments, late AUs, oversize/malformed/other-tile packets, TCP framing, sender restart, `seq` jumps to 2^55 and `UINT64_MAX`, a stray stream, key-frame requests back to the live sender only | mac + Linux, ASan/UBSan and TSan, CI; real loopback sockets | `tests/test_au_receiver.c` |
| Tile teardown while a renderer release is still inside the backend: `-EBUSY` until it finishes, no leak | mac + Linux, ASan/UBSan and TSan, CI | `tests/test_au_receiver.c` |
| JNI layer: handle table (forged, stale, destroyed handles; destroy while a call is in flight; a caller racing destroy; full table), argument checks, local references, records | mac + Linux with a JDK's `<jni.h>` and a fake `JNIEnv`, ASan/UBSan and TSan, CI | `tests/test_rtc_jni.c` |
| UDP → receiver → `LumeRtcTile` → ingress → AHardwareBuffer frames; key-frame requests (start, gap, resume) reach the sender; 0 decode work while hidden; `destroy` blocks while a frame is held | mac + Linux, ASan/UBSan and TSan, CI | `tests/test_au_receiver.c` (fake NDK) |
| Real x264/x265 streams through `lume-au-send` → receiver, UDP and TCP | mac, loopback, 1080p60 H.264 (≈8.6 Mbps) and H.265 (≈19 Mbps) for 4 s: every AU arrived in order and complete, and each key-frame request moved the sender to the next IRAP | manual run (not in CI) |
| Android build against the real NDK | NDK r28 and r29, `arm64-v8a`, `android-28`, linked with `--no-undefined`; JNI prototypes match `javac -h` output for `LumeRtc.java` | local cross-build and JNI check (not in CI: workflows are outside `rtc/`) |
| RKMPP backend | **compiled only against a local API stub** | needs a Linux box build (`-DLUME_RTC_WITH_RKMPP=ON`) |
| Decode + handoff ≤ 10 ms, resume ≤ 150 ms, 30 min soak, CPU, thermal on the RK3566 (Android) | **pending** | needs the box over adb: an app (or test runner) loading `liblume_rtc.so`, fed by `lume-au-send` |
| 35 ms glass-to-glass | **pending** | needs sender + `box/crates/render` + camera/photodiode rig |
| Transport seam and adaptive gap policy | Host loopback and adapter tests | `test_network_lab`, `test_tile_scheduler` |
| MiniRTC SRTP adapter | **pending** | The adapter supplies the `LumeVideoTransport` callbacks |

## Consequences

- Positive: no vendor code in any of our processes (Android: platform codec service; Linux: our worker); one faulty tile can't freeze 3DoF; memory and latency are bounded at every stage; both box paths share one QoS controller and are testable offline without hardware.
- Costs: Linux needs one worker process per tile (host Release RSS about 1.8 MB per worker) and a supervisor. Android depends on the platform choosing a hardware codec (refused otherwise) and on the Vulkan driver's AHardwareBuffer import. A 10-bit box profile is deferred until a zero-copy P010 path exists.
