# Direct-Plug Windows & macOS Spatial Workspace Architecture

> **Status**: Frozen Chief Architect integration spec (Form Factor 2)  
> **Contracts**: Implements **Contract 1 (`FrameIngress`)**, consumes **Contract 2 (`PoseProvider`)**, and routes control via **Contract 3 (`TileControlBus`)**.

---

## 1. Objective

When AR glasses plug directly into a Windows or macOS computer (no ARM64 AR box in between), local desktop displays and virtual monitors MUST enter `box/crates/render` **without network encode/decode**. Remote computers and mobile devices join the exact same 3DoF curved arc via `rtc/` and `hub/`.

| Display Source | Path in Direct-Plug Mode | `LumeHandleKind` | Target Glass-to-Glass |
| :--- | :--- | :--- | :--- |
| **Local physical / virtual monitor (Windows)** | WGC / D3D11 shared `IDXGIResource1` handle → Vulkan `VK_KHR_external_memory_win32` | `LUME_HANDLE_DXGI_SHARED` (2) | <= 16 ms |
| **Local physical / virtual display (macOS)** | `ScreenCaptureKit` (`CMSampleBuffer` → `IOSurfaceRef`) → Metal / MoltenVK external image | `LUME_HANDLE_IOSURFACE` (3) | <= 16 ms |
| **Remote PC / Mac tile** | `LumeWorkspace Desktop` → `MiniRTC` → hardware decode (`WMF`/`NVDEC`/`VideoToolbox`) | `LUME_HANDLE_DXGI_SHARED` / `IOSURFACE` | <= 30 ms (LAN) |
| **Android / iPhone / Miracast tile** | `hub/` source gateway → hardware decode → `FrameIngress` + `hw/esp-hid` (iOS input) | Platform GPU handle | <= 45 ms (LAN) |

---

## 2. Shared Core Reuse Boundary

One Rust spatial workspace (`box/crates/pose`, `box/crates/scene`, `box/crates/render`) runs on all three targets:

```text
+-------------------------------------------------------------------+
|  OS Capture & Virtual Display Host Shell (Win32 / macOS AppKit)   |
|  - Windows: WGC capture + single-window HWND + virtual displays   |
|  - macOS:   ScreenCaptureKit + CGVirtualDisplay + TCC self-sign   |
+-------------------------------+-----------------------------------+
                                | Contract 1: LumeFrameDescriptor
                                | (DXGI_SHARED / IOSURFACE, <=3 in-flight)
                                v
+-------------------------------------------------------------------+
|  Shared Spatial Core (box/: pose + scene + render)                |
|  - Consumes PoseProvider (external hardware profile / HID daemon) |
|  - Evaluates curved arc layout + emits tile.qos over Contract 3   |
|  - Renders to glasses display (VK_KHR_win32_surface / MoltenVK)   |
+-------------------------------+-----------------------------------+
                                | Contract 3: TileControlBus NDJSON v1
                                | (Named Pipe on Win / Unix socket on macOS)
                                v
+-------------------------------------------------------------------+
|  hub/ (Go Control Plane) + hw/esp-hid/ (Physical HID Bridge)      |
+-------------------------------------------------------------------+
```

---

## 3. Platform-Specific Zero-Copy Rules

### 3.1 Windows Direct-Plug (`LUME_HANDLE_DXGI_SHARED`)
1. Capture runs on a D3D11 device created on the same DXGI adapter (`LUID`) that drives the glasses Vulkan `VkPhysicalDevice`.
2. Captured textures are created with `D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX` (or Vulkan fence-synchronized shared handle) and passed in `LumeFrameDescriptor.native_handle` as an `NT HANDLE` cast to `int64_t`.
3. Every submitted descriptor passes through `LumeFramePool` (capacity <= 3). `release_cb` releases the pooled texture slot back to the capture ring; handles are never closed while the renderer holds a checkout token.
4. Virtual monitors integrate with `desktop/`'s virtual display manager. Pre-commercial-shipping builds acknowledge Amyuni `usbmmidd_v2` in `THIRD_PARTY_NOTICES.md`; commercial hardware bundles MUST migrate to a permissively licensed open-source Windows Virtual Display Driver (MIT IDD).

### 3.2 macOS Direct-Plug (`LUME_HANDLE_IOSURFACE`)
1. `ScreenCaptureKit` outputs `BGRA8` (`LUME_FMT_BGRA8`) or `NV12` (`LUME_FMT_NV12`) frames backed by an `IOSurfaceRef`.
2. Producer retains the `IOSurfaceRef` (or stores its `IOSurfaceID` / retained pointer in `release_ctx` + `native_handle`), submits into `LumeFramePool`, and releases it exclusively inside `release_cb`.
3. Local development and distribution builds MUST use stable local code-signing (`desktop/scripts/mac-local-sign.sh` or Developer ID) so Screen Recording and Accessibility permissions persist across rebuilds.

### 3.3 Input Coexistence & Focus Safety
- When focus leaves any tile (e.g., head gaze moves from an iPhone or remote Windows tile back to local host), `scene` emits focus change over Contract 3, and both remote desktop hosts and `hw/esp-hid` MUST issue an explicit `release_all` to prevent stuck modifier keys or mouse buttons.
