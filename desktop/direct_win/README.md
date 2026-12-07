# Windows direct capture

From an x64 MSVC Developer Command Prompt with Windows SDK 10.0.26100.0 or newer, build the standalone CLI with `/W4 /WX`. The build directory holds `lume-direct-win.exe`.

```bat
desktop\direct_win\build_msvc.cmd "%LUME_TEST_DIR%" c++17
"%LUME_TEST_DIR%\lume-direct-win.exe" --self-test
"%LUME_TEST_DIR%\lume-direct-win.exe" --doctor --json
"%LUME_TEST_DIR%\lume-direct-win.exe" --restore-displays
"%LUME_TEST_DIR%\lume-direct-win.exe" --list-displays
"%LUME_TEST_DIR%\lume-direct-win.exe" --capture-display 0 --fps 60 --seconds 3
```

Pass `c++20` to build with that standard. `--restore-displays` is a local display-layout repair, not a driver uninstall. If an administrator passes a protected Lume VDD recovery journal with `--journal`, the CLI uses its bound device and leaves the journal in place so the helper can still verify PnP cleanup. No journal is a no-op. `--self-test` uses D3D11 WARP textures and checks each successful NT handle duplication and closure. It works without access to a display. Display indices start at zero with the primary display first. Live capture uses the interactive desktop and opens every published texture on a second D3D11 device on the same adapter.

`fps` measures published frames per second. Capture-to-pool p50 and p99 measure from WGC's compositor timestamp to successful FrameIngress submission. The CLI reports how many timestamps came from after submission and excludes those timestamps from the percentiles. `dropped_frames` counts delivered frames discarded before or inside FrameIngress. `paced_frames` counts frames skipped by software pacing on systems without WGC interval control. `target_shortfall` reports the gap from the requested number of frames. A static display can deliver fewer updates.

## Frame ownership

`WgcSource` binds one tile to an explicit `HWND` or `HMONITOR`. Initialize COM on a dedicated capture thread so the target's window message loop can keep running. Pass a D3D11 device with BGRA support, set focus or peripheral visibility and call `Poll()` on the capture thread to publish new frames. Hidden visibility drains pending frames and closes the capture session. A closed window ends the source. A content-size change drops queued frames from the old size and starts a fresh capture pool. [Windows Graphics Capture](https://learn.microsoft.com/en-us/windows/uwp/audio-video-camera/screen-capture)

`DxgiTile::ConsumeLatest` checks out a frozen Contract 1 descriptor with `LUME_HANDLE_DXGI_SHARED`. It carries a read-only NT handle to the original BGRA8 WGC texture. The bridge uses the frozen FrameIngress pool with three slots and replaces stale pending frames when a newer one arrives. Every accepted frame owns one handle duplicate, one texture reference and its original WGC frame until retirement.

Import the handle on a D3D11 device on the same adapter with `ID3D11Device1::OpenSharedResource1`. Finish GPU use before calling `DxgiTile::Release` with the checkout token. Stop all producer and consumer calls before destroying the tile. The handle is valid in the publishing process. The source publishes the original GPU textures and fails if Windows cannot export them as NT shared handles. [D3D11 shared resource import](https://learn.microsoft.com/en-us/windows/win32/api/d3d11_1/nf-d3d11_1-id3d11device1-opensharedresource1)

## Native Windows regression tests

From an x64 MSVC Developer Command Prompt in an interactive Windows desktop, set `LUME_TEST_DIR` to a scratch directory and run the following. The optional second argument adds the MIT VDD provider test using the pinned desktop source prepared by `desktop/scripts/build_desktop.py --prepare-only`.

```bat
desktop\direct_win\test_msvc.cmd "%LUME_TEST_DIR%" "%LUME_BUILD_DIR%\source"
```

The script builds both CLI variants and runs the headless and interactive regressions under C++17 and C++20 with `/W4 /WX`. The tests import real shared textures on a separate D3D11 device, check the generated window's pixels, hide and resume, resize, monitor capture and handle closure, and submit 4096 frames while holding two consumer leases to verify latest-frame eviction.

## RTX 5090 laptop validation

Both MSVC 14.51 builds passed `--self-test` with 4098 submissions, 4098 releases and zero outstanding NT handles. Display enumeration reported one 2560 × 1600 display at 240 Hz. The live runs used `--capture-display 0 --fps 60 --seconds 3` on Windows 11 build 26200 with an animated D3D11 window presenting on the display.

| Build | Frames | FPS | p50 (ms) | p99 (ms) | Timed frames | Observed drops | Target shortfall | NT handle leaks |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| C++17 | 4 | 1.332 | 1.868 | 2.568 | 2 | 0 | 176 | 0 |
| C++20 | 4 | 1.326 | 1.207 | 1.991 | 3 | 0 | 176 | 0 |

Each run imported and released all four frames and closed its WGC export. A reference run using only the WGC APIs also received four display frames in three seconds. Window capture on the same system received 171 frames in three seconds. The 60 FPS display throughput target remains unverified.
