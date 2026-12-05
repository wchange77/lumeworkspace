# `direct/` — Direct-Plug Zero-Copy Capture, Single-Window & 3DoF IMU Bridge

Form Factor 2 host bridge connecting local physical/virtual displays and individual application windows (`WGC`/`DXGI_SHARED` on Windows, `ScreenCaptureKit`/`IOSurface` on macOS, `xdg-desktop-portal` + `PipeWire`/`DMA-BUF` on Linux) straight into Contract 1 (`LumeFramePool`) with zero network encode/decode, alongside unified cross-platform USB HID 3DoF IMU tracking (Contract 2 `LumePoseSample`).

## Architecture

- **Zero-Copy Capture (`lume_direct_capture.{h,c}`)**: Reuses the frozen Contract 1 `LumeFrameDescriptor` and bounded `LumeFramePool` (`<= 3` in-flight frames/tile) directly from `rtc/include/lume_frame_ingress.h`, supporting `LUME_HANDLE_DXGI_SHARED`, `LUME_HANDLE_IOSURFACE`, `LUME_HANDLE_DMABUF_FD`, and `LUME_HANDLE_CPU_SHM` with strict 1:1 handle retain/release ownership.
- **Cross-Platform Single-Window Catalog & Lifecycle (`lume_direct_window.{h,c}`)**: Unified window descriptors (`window_id`, `pid`, `title`, `app_name`, bounds, DPI, visibility/minimized/cloaked flags), filtering, ID/title/app selection, DPI-aware coordinate mapping, and `ACTIVE`/`RESIZED`/`MINIMIZED`/`CLOSED` lifecycle state machine emitting Contract 3 `tile.upsert` (`"single_window":true`).
- **macOS `ScreenCaptureKit` Bridge (`direct/macos/`)**: Swift `ScreenCaptureKit` → `IOSurfaceRef` bridge and CLI (`--list-windows`, `--window-id`, `--window-title`, `--capture-display`, `--self-test`) with resize reconfiguration and offline `tile.upsert` emission on window closure.
- **Linux `xdg-desktop-portal` + `PipeWire` Bridge (`lume_direct_portal_linux.{h,c}`)**: `org.freedesktop.portal.ScreenCast` (`CreateSession` → `SelectSources(WINDOW)` → `Start` → `OpenPipeWireRemote`) state machine delivering zero-copy `DMA-BUF` (`LUME_HANDLE_DMABUF_FD`) frames via dynamic `dlopen("libpipewire-0.3.so.0")` probing (zero compile-time link dependency) and injectable `LumePortalOps` tests.
- **Unified Direct-Plug 3DoF HID IMU (`lume_direct_imu.{h,c}`)**: Strict Contract 2 `LumePoseSample` C ABI (64 bytes, `_Static_assert`-checked), >= 200 Hz (500 Hz default) 6-axis Mahony fusion, stationary zero-bias calibration, smooth <= 1 frame recenter, external JSON/KV profile parser + generic HID endpoint matching (zero vendor VID/PIDs), and dynamic runtime `hidapi` loading across Windows (`hidapi.dll`), macOS (`libhidapi.dylib`), and Linux (`libhidapi-hidraw.so.0` / `libhidapi-libusb.so.0`).

## Build & Verify

```bash
cmake -S direct -B direct/build -DCMAKE_C_STANDARD=11 \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
cmake --build direct/build
ctest --test-dir direct/build --output-on-failure -V

# macOS ScreenCaptureKit -> IOSurfaceRef & single-window bridge (Darwin only)
bash ./direct/macos/build_and_test.sh
```
