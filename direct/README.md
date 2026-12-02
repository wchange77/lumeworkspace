# `direct/` — Direct-Plug Windows & macOS Zero-Copy Capture Bridge

Form Factor 2 host bridge connecting local physical/virtual displays (`ScreenCaptureKit` / `IOSurface` on macOS, WGC / `DXGI_SHARED` on Windows) straight into Contract 1 (`LumeFramePool`) with zero network encode/decode.

## Architecture

- Reuses the frozen Contract 1 `LumeFrameDescriptor` and bounded `LumeFramePool` (`<= 3` in-flight frames/tile) directly from `rtc/include/lume_frame_ingress.h`.
- Enforces strict 1:1 native handle ownership (`retain_handle` on entry, `release_handle` exclusively via `LumeFrameDescriptor.release_cb` outside pool locks; zero hot-path heap allocations).
- Supports up to 6 concurrent local displays / single-window captures (`LUME_DIRECT_MAX_TILES = 6`), matching `box/crates/scene::MAX_TILES`.
- Emits Contract 3 `tile.upsert` (`kind: "local"`) NDJSON envelopes for `hub/` and `box/crates/scene`.
- Includes a native macOS `IOSurfaceRef` backend (`src/lume_direct_iosurface.c`) verified with real `IOSurfaceCreate` + `CFGetRetainCount` 1:1 accounting.
- Includes a Swift 6 `ScreenCaptureKit` → `IOSurfaceRef` bridge and CLI (`direct/macos/`) supporting full display and single-window capture, dynamic visibility/FPS scaling, automatic resize reconfiguration, and headless `--self-test`.

## Build & Verify

```bash
cmake -S direct -B direct/build -DCMAKE_C_STANDARD=11
cmake --build direct/build
ctest --test-dir direct/build --output-on-failure

# macOS ScreenCaptureKit -> IOSurfaceRef bridge (Darwin only)
bash ./direct/macos/build_and_test.sh
```
