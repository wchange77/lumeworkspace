# `box/capture` — Physical Capture & Offline Wired Auto-Discovery Adapter

Isolated Contract 6 (`separate_process`, `on_demand`) C11 ingress adapter for physical HDMI/UVC video capture, automatic ESP32-S3 TinyUSB physical HID binding, and zero-router wired auto-discovery in LumeWorkspace.

## Components

1. **Contract 6 On-Demand Adapter Lifecycle (`adapter-manifest.json`, `lume_capture_lifecycle.h`)**:
   - Strict schema conformance to `docs/contracts/adapter-lifecycle.schema.json` (`adapter: "capture"`, `activation: "on_demand"`, `isolation: "separate_process"`, `idle_timeout_ms: 30000`, `heartbeat_interval_ms: 2000`, `max_rss_mb: 128`, `max_fds: 128`, `auth_strength: "none"`).
   - State machine (`starting -> active -> idle -> draining -> stopped`), idle-zero exit, periodic `adapter.heartbeat` NDJSON emission, and live RSS/FD ceiling telemetry.
2. **Zero-Copy Capture Backends & D2 Dual-Fence Reclamation (`lume_capture_backend.h`)**:
   - **Linux V4L2 UVC (`capture_backend_v4l2.c`)**: `/dev/video*` enumeration, `VIDIOC_QUERYCAP`, `VIDIOC_S_FMT` (`NV12`/`YUYV`/`H264`), `VIDIOC_REQBUFS`, `VIDIOC_EXPBUF` zero-copy `DMA-BUF` export (`LUME_HANDLE_DMABUF_FD`), `VIDIOC_QBUF`/`VIDIOC_DQBUF`, emitting Contract 1 v0.3 `LumeFrameDescriptor` with strictly decoupled `frame_seq` and `CLOCK_MONOTONIC` `media_pts_us`.
   - **Linux RK3588 Native HDMI-RX (`capture_backend_v4l2.c`)**: `rk_hdmirx` `V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE`, `VIDIOC_QUERY_DV_TIMINGS`/`VIDIOC_S_DV_TIMINGS`, `V4L2_EVENT_SOURCE_CHANGE` resolution/cable-hotplug safe drain and renegotiation, zero-copy `DMA-BUF` export.
   - **Virtual/Mock Backend (`capture_backend_virtual.c`)**: Always compiled on Linux and macOS; produces synthetic NV12/RGBA8 frames backed by real anonymous OS fds (`memfd` / unlinked `shm_open`), simulated HDMI-RX `SOURCE_CHANGE` hotplug/resolution switching, and bounded 3-in-flight backpressure tracking.
   - **D2 Dual-Condition Reclamation Fence**: Directly reuses `rtc/src/tile_fence.c` (`LumeTileFence`). Guarantees native capture handles (`DMA-BUF` fds / mappings) are NEVER closed until BOTH `BUS_EVICTED` and `RENDER_FRAMES_RELEASED` are satisfied (in either order) and zero frames remain in flight.
   - **Encoded H.264 Egress**: Optional D2 `SOCK_SEQPACKET + memfd` (`rtc/src/local_media_transport.c`) with automatic `LAU1` TCP fallback (`rtc/src/au_wire.c`) for H.264 UVC capture devices.
3. **Automatic `hw/esp-hid` Discovery & Anti-Stuck-Key Binding (`lume_capture_esp_hid.h`)**:
   - Auto-discovers ESP32-S3 TinyUSB CDC+HID serial devices (Linux `/sys/class/tty/*/device`, `/dev/serial/by-id`, macOS `/dev/cu.usbmodem*`, plus injectable CI hooks) with strict path traversal and shell-metacharacter validation.
   - Reuses `hw/esp-hid/src/lume_ehid_frame.c` and `hw/esp-hid/src/lume_ehid_bridge.c` directly to translate Contract 3 `input.event` messages (`pointer_abs`, `pointer_rel`, `mouse_btn`, `wheel`, `key`) into binary `lume-esp-hid-v1` wire frames.
   - **Anti-Stuck-Key Hard Invariant**: Always emits `LUME_EHID_CMD_RELEASE_ALL` (`0x11`) on `input.release_all`, `source.evict`, capture hotplug signal loss, and adapter teardown.
4. **Offline Zero-Router Wired Auto-Discovery & Honest Guidance (`offline/`, `lume-offline-net`)**:
   - **iPhone USB (`offline/iphone_usb.c`)**: Non-destructively probes Linux sysfs `ipheth` interfaces (carrier + IPv4/IPv6 link readiness) and `/var/run/usbmuxd` (read-only `ListDevices` plist check).
   - **PC Ethernet Direct-Connect (`offline/ipv4ll_mdns.c`)**: RFC 3927 IPv4LL state machine strictly in `169.254.1.0`–`169.254.254.255` (excluding `.0.0/24` and `.255.0/24`, deterministic MAC-seeded selection, ARP probe/announce/conflict backoff) + wired Ethernet carrier probe.
   - **Clean-Room RFC 6762 / RFC 6763 mDNS (`offline/ipv4ll_mdns.c`)**: Wire encoder/decoder for `_lumeworkspace._tcp.local.` and `_lumehub._tcp.local.` (`PTR`/`SRV`/`TXT`/`A`) with strict bounds and compression-pointer loop rejection; prefers system Avahi (`LGPL`) on Linux, OS Bonjour on macOS, or clean-room RFC 6762 UDP multicast (`224.0.0.251:5353`, compatible with Rust `mdns-sd`) — zero `APSL-2.0` static linking.
   - **Honest Platform Guidance (`offline/offline_guidance.c`)**: Structured JSON and human-readable disclosure comparing `rk3588`, `nuc`, `rk3566_android_nonroot` (disclosing OS `LocalOnlyHotspot` ephemeral credentials, mandatory first-time Android USB Host user consent prompts, and absence of kernel `ipheth`), and `rk3566_android_provisioned`.

## Build & Test (Strict C11 + ASan/UBSan)

```bash
cmake -S box/capture -B box/capture/build -DLUME_CAPTURE_ENABLE_SANITIZERS=ON
cmake --build box/capture/build
ctest --test-dir box/capture/build --output-on-failure -V
```

## CLI Quick Reference

```bash
# Inspect Contract 6 manifest or run virtual self-test
./box/capture/build/lume-capture --manifest
./box/capture/build/lume-capture --self-test
./box/capture/build/lume-capture --list-devices --json
./box/capture/build/lume-capture --probe-esp-hid --json

# Honest offline platform guidance & wired probes
./box/capture/build/lume-offline-net --guide rk3588
./box/capture/build/lume-offline-net --guide rk3566_android_nonroot --json
./box/capture/build/lume-offline-net --guide all --json
./box/capture/build/lume-offline-net --probe-iphone --json
./box/capture/build/lume-offline-net --probe-ipv4ll --json
./box/capture/build/lume-offline-net --mdns-probe --json
```
