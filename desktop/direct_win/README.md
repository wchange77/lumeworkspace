# Windows direct capture prototype

`WgcSource` binds one tile to an explicit `HWND` or `HMONITOR`. Initialize COM on a dedicated capture thread so the target's window message loop can keep running. Pass a D3D11 device with BGRA support, set focus or peripheral visibility and call `Poll()` on the capture thread to publish new frames. Hidden visibility drains pending frames and closes the capture session. A closed window ends the source. A content-size change drops queued frames from the old size and starts a fresh capture pool. [Windows Graphics Capture](https://learn.microsoft.com/en-us/windows/uwp/audio-video-camera/screen-capture)

`DxgiTile::ConsumeLatest` checks out a frozen Contract 1 descriptor with `LUME_HANDLE_DXGI_SHARED`. It carries a read-only NT handle to the original BGRA8 WGC texture. The bridge uses the frozen FrameIngress pool with three slots and replaces stale pending frames when a newer one arrives. Every accepted frame owns one handle duplicate, one texture reference and its original WGC frame until retirement.

Import the handle on a D3D11 device on the same adapter with `ID3D11Device1::OpenSharedResource1`. Finish GPU use before calling `DxgiTile::Release` with the checkout token. Stop all producer and consumer calls before destroying the tile. The handle is valid in the publishing process. The prototype uses WGC surfaces that Windows can export as NT shared handles and returns an error if export fails. The test exercises an in-process consumer and the installed desktop continues to use its existing capture path. [D3D11 shared resource import](https://learn.microsoft.com/en-us/windows/win32/api/d3d11_1/nf-d3d11_1-id3d11device1-opensharedresource1)

## Offline Windows self-test

From an x64 MSVC Developer Command Prompt in an interactive Windows desktop, set `LUME_TEST_DIR` to a scratch directory and run the following. The optional second argument adds the MIT VDD provider test using the pinned desktop source prepared by `desktop/scripts/build_desktop.py --prepare-only`.

```bat
desktop\direct_win\test_msvc.cmd "%LUME_TEST_DIR%" "%LUME_BUILD_DIR%\source"
```

The script compiles the unchanged FrameIngress C implementation and runs the native tests under C++17 and C++20 with `/W4 /WX`. The test imports real shared textures on a separate D3D11 device, checks window pixels, hide and resume, resize, monitor capture and handle closure, and submits 4096 frames while holding two consumer leases to verify latest-frame eviction. The one-pixel readback is confined to the generated test window.
