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
| `lume-scene` | [`crates/scene`](./crates/scene) | Curved workspaces, tile anchors, gaze hit-testing, visibility and Contract 3 NDJSON. |
| `lume-render` | [`crates/render`](./crates/render) | Stereo tile and warp shaders, Contract 1 leases, native surface hooks and fence retirement. |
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

Add an optional `"distortion": [{}, {}]` array in left-eye, right-eye order. Each entry accepts `center` (two normalized display UV coordinates), `radial` (three radial coefficients) and `tangential` (two tangential coefficients). The inverse map takes display UV with origin at the top left and returns UV in an undistorted eye image. Omitted coefficients are zero and the default center is `[0.5, 0.5]`. Omit the array for identity optics. In mono the first eye is used. The runtime rejects non-finite or folded maps during creation. Keep calibrated profiles in the host's private configuration.

## Spatial workspace controls

`lume_box_configure_workspace` selects a theater arc or two centered rows and sets distance, scale, gaze dwell and angular snap margin. Both layouts fit 1–6 screens at their source aspect. Distance and scale settle over 250 ms. `lume_box_recenter_workspace` eases the world layout toward the latest evaluated head yaw over the same interval. `lume_box_set_tile_anchor` pins an individual tile to the head (1) or world (0). Tile resizes preserve the anchor. Zero dwell and snap use the default direct-hit and sticky-gap behavior.

## Android ARM64 bringup

The [installable LumeBox Android app](android/README.md) builds and packages the Vulkan host, RTC decoder and Hub together. The following steps also support custom native shells.

Set `ANDROID_NDK`, `CC` (the ARM64 Android API 28 Clang driver from the NDK), `BUILD` and `CARGO_TARGET_DIR` for your build environment. Run the following from the repository root with the `aarch64-linux-android` Rust target installed.

```sh
CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER="$CC" \
  cargo build --manifest-path box/Cargo.toml -p lume-box --release \
  --target aarch64-linux-android --features native-vulkan
cmake -S rtc -B "$BUILD/rtc" \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 \
  -DLUME_RTC_BUILD_TESTS=OFF
cmake --build "$BUILD/rtc" --target lume_rtc_android
(cd hub && GOOS=android GOARCH=arm64 CGO_ENABLED=1 CC="$CC" \
  go build -o "$BUILD/lumehub" ./cmd/lumehub)
```

1. Package `liblume_box.so` from the Cargo target's Android release directory and `liblume_rtc.so` in the same native process. Compile the host against `box/include` and `rtc/include`. Start `lumehub` under the app's OS identity with its Unix socket in an owner-only directory. Enroll the renderer with `lumehub admin … trust-local` and supply the corresponding Ed25519 signer, device ID, socket path and JSON profile path in `LumeBoxConfig`. The runtime authenticates separate watch and command connections. An empty socket path selects standalone mode and enables `lume_box_set_local_tile`. [Hub local bus and identity setup](../hub/README.md#local-tilecontrolbus)
2. On the render thread, pass the host's Vulkan callbacks to `lume_box_create`. Obtain `ANativeWindow*` from the Android Surface bridge and pass it to `lume_box_attach_window`. The runtime retains the window and calls `set_window` to let the host create its surface and swapchain. Enable `VK_KHR_surface` and `VK_KHR_android_surface` on the instance, and `VK_ANDROID_external_memory_android_hardware_buffer` and `VK_EXT_queue_family_foreign` on the device. Import buffers with their queried format and matching YCbCr conversion. The host synchronizes each producer handoff and submits the supplied meshes and eye matrices to its Vulkan queue, returning a fence that covers all reads.
3. Create and start a `LumeRtcTile` per source in the same process. Register the tile pointer as the opaque pool context in `LumeBoxFrameSource`. Use callbacks of the declared type that cast the context back to `LumeRtcTile*`. Translate `lume_rtc_tile_consume_latest_ahb` results of `1` and `0` to `LUME_POOL_OK` and `LUME_POOL_EMPTY`, respectively. The release callback passes the token to `lume_rtc_tile_release_frame`. Route the Hub's QoS through `lume_rtc_tile_set_visibility`. The renderer pulls only visible tiles and returns each checkout token after its fence or when it rejects an unused frame. [RTC Android C API](../rtc/include/lume_rtc_android.h)
4. Queue timestamped IMU samples from the sensor layer onto the render thread and call `lume_box_push_imu`. Convert samples and display callbacks to the same monotonic clock before feeding the runtime. Call `lume_box_step` in the render window before vsync with the current time and the display's upcoming vsync. The runtime processes up to eight watch updates per step, predicts pose to the scanout midpoint and sends only changed QoS. `lume_box_gaze_button` queues mouse button changes for the current gaze and preserves release in a sticky gap. Commands wait for prior acknowledgements. `lume_box_get_stats` reports submitted draws, active tiles, returned tokens, sample age at late latch and an estimated sample-to-scanout interval.
5. A transient tile rejection acknowledges the command and leaves the Hub session active. On a transport or protocol failure, the runtime closes both sockets, quiesces the GPU and returns all checked-out tokens before reporting `LUME_BOX_HUB_ERROR`. Create a new runtime to establish a fresh Hub watch. At surface loss call `lume_box_detach_window` so the host destroys its swapchain and surface after leases retire. Stop stepping and call `lume_box_destroy` before freeing callback contexts, pools or Vulkan device state. A detach or release error during destruction still consumes the runtime handle. JNI should store the numeric handle as a `jlong` and pass copied samples.

### Vulkan shader and final scanout integration

1. Compile the four GLSL modules in [`crates/render/shaders`](./crates/render/shaders) for Vulkan 1.1. Use the pipeline and synchronization requirements in [ADR-002](./ADR-002-3dof-low-latency-compositor.md#decision-b5--render-once-and-late-latch-scanout).
2. In `LumeBoxGpu.submit`, draw the supplied meshes and matrices into undistorted, packed RGBA targets. Put tiles marked `LUME_BOX_TILE_HEAD_LOCKED` in the head layer and clear that layer to transparent. Set `LumeBoxTilePush.style[0]` to 1 for `LUME_BOX_TILE_FOCUSED`. Label the pair with `LumeBoxDraw.vsync_ns`. The scene fence covers the imported frame reads and both layer writes. The external-image lease may be returned once that fence signals.
3. Near the final display deadline, feed the latest IMU sample on the render thread and call `lume_box_present_warp` with the upcoming vsync. The callback names a completed layer pair by `source_vsync_ns` and supplies the display mesh and pose delta for each eye. Draw the final pass into the acquired swapchain image. Upload or copy the borrowed arrays during the callback. Keep the layers alive through the final read fence and include final passes in `wait_idle`. Present a clear image when the runtime returns `LUME_BOX_SKIPPED` after an invalidation or before the first scene completes.

## Building & Testing

```bash
cd box
RUSTFLAGS="-D warnings" cargo test --workspace
RUSTFLAGS="-D warnings" cargo test --workspace --all-features
```

From the repository root, validate the C header and compile the shaders. The optional Vulkan check uses the SDK headers, loader and a Vulkan 1.1 device with two-plane YCbCr support. Software Vulkan is sufficient.

```sh
cc -std=c11 -Wall -Wextra -Werror -fsyntax-only -Ibox/include -Irtc/include box/tools/check-shell-abi.c
bash box/tools/check-shaders.sh "$BUILD/shaders"
bash box/tools/check-shaders.sh "$BUILD/shaders" --vulkan
./tools/audit-public.sh
```

Use `-- --nocapture` on the relevant Cargo test to print the 60-minute replay, warp accuracy or seeded soak summary. The tests cover rotation, focus stability, Contract 3 wire parity, fatal and transient acknowledgements, interrupted writes, GPU fence delays and exactly-once release. Live buffer import, optical readability and photon timing require device measurements.
