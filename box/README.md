# `box/` — Spatial Core, 3DoF & Vulkan Renderer

Shared Rust spatial workspace (`GPL-3.0-only`) for the RK3566 Android ARM64 box and direct-plug Windows/macOS. Linux DRM/KMS is an optional native backend.

Implements Contract 2 (`PoseProvider`), consumes Contract 1 (`FrameIngress`), and reads and writes Contract 3 (`TileControlBus`) messages. [Interface contracts](../docs/CONTRACTS.md)

## Architecture Decision Record

[ADR-002](./ADR-002-3dof-low-latency-compositor.md) defines pose prediction, scanout pacing, hardware boundaries and the native Vulkan shell targets.

## Workspace Crates

All five crates build on a headless host without a Vulkan installation.

| Crate | Path | Responsibility |
| :--- | :--- | :--- |
| `lume-pose` | [`crates/pose`](./crates/pose) | Contract 2, monotonic clock, drift suppression, recenter, prediction and synthetic pose input. |
| `lume-glasses` | [`crates/glasses`](./crates/glasses) | Runtime display profile and attachment to a host-supplied `PoseProvider`. |
| `lume-scene` | [`crates/scene`](./crates/scene) | Curved tile placement, gaze hit-testing, visibility and Contract 3 NDJSON. |
| `lume-render` | [`crates/render`](./crates/render) | Contract 1 frame leases, stereo tile draws, native surface hooks and fence retirement. |
| `lume-box` | [`crates/runtime`](./crates/runtime) | Pose and display setup, bounded Hub I/O, frame scheduling and the native C ABI. |

## Runtime display profiles

`lume_box_create` loads an external JSON file of up to 4 KiB using `GlassesProfile::read_json`. It requires a display description and two eye positions in head coordinates, in meters. This profile uses synthetic geometry for replay.

```json
{
  "display": {
    "panel_width": 800,
    "panel_height": 480,
    "refresh_hz": 60,
    "horizontal_fov_deg": 50,
    "vertical_fov_deg": 30,
    "stereo_layout": "sbs_full"
  },
  "eye_offsets_m": [[0, 0, 0], [0, 0, 0]]
}
```

Use positive dimensions and refresh, and FOV angles between 0 and 180 degrees. Stereo layout is `mono`, `sbs_half` or `sbs_full`. Side-by-side layouts require even panel width. Rust shells can pass their own `PoseProvider` to `BoxRuntime::new` or load the six display fields in key/value format with `DisplayProfile::read`. The native host supplies device selection, sensor orientation and display correction through external configuration.

## Android ARM64 bringup

Set `ANDROID_NDK`, `CC` (the ARM64 Android API 28 Clang driver from the NDK), `BUILD` and `CARGO_TARGET_DIR` for your build environment. Run the following from the repository root with the `aarch64-linux-android` Rust target installed.

```sh
CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER="$CC" \
  cargo build --manifest-path box/Cargo.toml -p lume-box --release \
  --target aarch64-linux-android --features native-vulkan
cmake -S rtc -B "$BUILD/rtc" \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DLUME_RTC_BUILD_TESTS=OFF
cmake --build "$BUILD/rtc" --target lume_decode_ingress
"$CC" -shared -o "$BUILD/liblume_rtc.so" -Wl,--whole-archive \
  "$BUILD/rtc/liblume_decode_ingress.a" "$BUILD/rtc/liblume_frame_ingress.a" \
  "$BUILD/rtc/liblume_tile_qos.a" "$BUILD/rtc/liblume_annexb.a" \
  -Wl,--no-whole-archive -lmediandk -lnativewindow
(cd hub && GOOS=android GOARCH=arm64 CGO_ENABLED=1 CC="$CC" \
  go build -o "$BUILD/lumehub" ./cmd/lumehub)
```

1. Package `liblume_box.so` from the Cargo target's Android release directory and `liblume_rtc.so` in the same native process. Compile the host against `box/include` and `rtc/include`. Start `lumehub` under the app's OS identity with its Unix socket in an owner-only directory. Enroll the renderer with `lumehub admin … trust-local` and supply the corresponding Ed25519 signer, device ID, socket path and JSON profile path in `LumeBoxConfig`. The runtime authenticates separate watch and command connections. An empty socket path selects standalone mode and enables `lume_box_set_local_tile`. [Hub local bus and identity setup](../hub/README.md#local-tilecontrolbus)
2. On the render thread, pass the host's Vulkan callbacks to `lume_box_create`. Obtain `ANativeWindow*` from the Android Surface bridge and pass it to `lume_box_attach_window`. The runtime retains the window and calls `set_window` to let the host create its surface and swapchain. Enable `VK_KHR_surface` and `VK_KHR_android_surface` on the instance, and `VK_ANDROID_external_memory_android_hardware_buffer` and `VK_EXT_queue_family_foreign` on the device. Import buffers with their queried format and matching YCbCr conversion. The host synchronizes each producer handoff and submits the supplied meshes and eye matrices to its Vulkan queue, returning a fence that covers all reads.
3. In the same process, create a `LumeFramePool` and `LumeDecodeIngress` per tile. Register `{pool, lume_frame_pool_consume_latest, lume_frame_pool_release}` with `lume_box_set_frame_source`. Route the Hub's QoS from the source adapter to `lume_decode_ingress_set_visibility` using the focus, peripheral and hidden tiers. RTC pauses hidden decode and requests a clean keyframe on resume. The renderer pulls only visible tiles and returns each checkout token after its fence or immediately when it rejects an unused frame. [RTC frame pool](../rtc/include/lume_frame_ingress.h) · [Decode ingress](../rtc/include/lume_decode_ingress.h)
4. Queue timestamped IMU samples from the sensor layer onto the render thread and call `lume_box_push_imu`. Convert samples and display callbacks to the same monotonic clock before feeding the runtime. Call `lume_box_step` in the render window before vsync with the current time and the display's upcoming vsync. The runtime processes up to eight watch updates per step, predicts pose to the scanout midpoint and sends only changed QoS. `lume_box_gaze_button` queues mouse button changes for the current gaze and preserves release in a sticky gap. Commands wait for prior acknowledgements. `lume_box_get_stats` reports submitted draws, active tiles, returned tokens, sample age at late latch and an estimated sample-to-scanout interval.
5. On Hub failure, the runtime closes both sockets, quiesces the GPU and returns all checked-out tokens before reporting `LUME_BOX_HUB_ERROR`. Create a new runtime to establish a fresh Hub watch. At surface loss call `lume_box_detach_window` so the host destroys its swapchain and surface after leases retire. Stop stepping and call `lume_box_destroy` before freeing callback contexts, pools or Vulkan device state. JNI should store the numeric handle as a `jlong` and pass copied samples. The native host provides trusted callback tables and window references.

## Building & Testing

```bash
cd box
RUSTFLAGS="-D warnings" cargo test --workspace
RUSTFLAGS="-D warnings" cargo test --workspace --all-features
```

The workspace tests replay stationary yaw and late latching, and exercise stereo geometry and import and fence lifetimes. The Unix host integration runs the C ABI against a real Unix socket and four synthetic frame pools. It verifies byte-exact QoS and gap release, Android buffer descriptors, token return on fences and disconnect, and stale handle rejection. Live import and photon timing require device tests.
