# LumeWorkspace Desktop Extensions Specification

> **Goal**: Layer practical multi-screen AR workstation extensions cleanly on top of upstream [`kunkundi/crossdesk`](https://github.com/kunkundi/crossdesk) (`mcp` branch, `GPL-3.0-only`) while keeping upstream merges and rebases low-conflict.

---

## 0. Upstream-Clean Layering Strategy

To avoid merge pain across upstream `mcp` updates:

1. **Isolate new logic** under `apps/desktop/src/lume_ext/` (new files never collide during `git rebase upstream/mcp` or `git merge upstream/mcp`).
2. **Restrict upstream edits** to minimal 1–5 line seam hooks (factory dispatch, guard checks, config fields) and generated `#include "branding/lume_branding.h"` references.
3. **Separate commit series** per [`../docs/BRANDING_SPEC.md`](../docs/BRANDING_SPEC.md):
   - `brand:` — automated output of `desktop/scripts/apply_branding.py`
   - `feat(window-capture):` — Extension A (Windows WGC single-window capture)
   - `feat(input-coexist):` — Extension B (third-party KM sharing coexistence)
   - `feat(vdisplay):` — Extension C.1 (`usbmmidd_v2` virtual multi-display toggle)
   - `feat(macos-signing):` — Extension C.2 (macOS stable local self-signing)

---

## 1. Windows Single-Window Capture (WGC `HWND` Target)

### Motivation
AR spatial workspaces benefit from pulling individual apps (IDE, browser, terminal, docs) as independent tiles (`"single_window": true` in `Contract 3: TileControlBus` `tile.upsert`) without dedicating an entire physical or virtual display per app.

### Isolated Implementation (`apps/desktop/src/lume_ext/window_capture_win.{h,cpp}`)
- **Window Enumeration (`ListCapturableWindows`)**:
  - Enumerate top-level windows via `EnumWindows`.
  - Filter out invisible windows (`!IsWindowVisible`), minimized-only placeholders without surface, tool windows (`WS_EX_TOOLWINDOW`), empty titles, and DWM-cloaked UWP/virtual-desktop windows (`DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, ...)`).
  - Return structured descriptors: `{ hwnd, pid, process_name, title, client_rect_px, dpi }`.
- **WGC Capture Item Creation**:
  - Acquire `IGraphicsCaptureItemInterop` via `RoGetActivationFactory` for `Windows.Graphics.Capture.GraphicsCaptureItem`.
  - Call `CreateForWindow(hwnd, IID_PPV_ARGS(&item))` to obtain a `GraphicsCaptureItem` directly bound to the window's DWM composition tree (captures occluded windows cleanly without stealing Z-order).
  - Feed frames through the existing `Direct3D11CaptureFramePool` so the captured DXGI shared texture (`LUME_HANDLE_DXGI_SHARED` in `Contract 1: FrameIngress`) reuses the exact same zero-copy GPU encode/render path as full-monitor capture.
- **Resize & Lifecycle Handling**:
  - Compare `frame.ContentSize()` against the pool's current dimensions; on change, call `FramePool::Recreate` and force an IDR keyframe on the encoder.
  - Subscribe to `GraphicsCaptureItem::Closed`; on window close, tear down the capture session cleanly and emit `tile.upsert` with `"online": false` on `TileControlBus`.
  - On minimize, emit one empty frame to invalidate the previous image. Keep the capture session alive and request an IDR when frames resume.
- **DPI-Aware Input Coordinate Mapping**:
  - Enforce `DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2`.
  - Map normalized `input.event` coordinates `(nx, ny)` against `GetClientRect(hwnd)` + `ClientToScreen(hwnd, ...)` so pointer clicks land accurately regardless of window position or mixed-DPI monitors.
  - Note: Targeting elevated (Administrator) windows from a non-elevated host is blocked by Windows UIPI; surface a clear UI hint rather than failing silently, or route injection via `LumeWorkspaceService`.

### Minimal Upstream Seam
- Add `CaptureTargetKind { kMonitor, kWindow }` + `uint64_t window_handle` to the desktop capture config struct.
- In the Windows capture factory, branch on `kWindow` to instantiate `lume_ext::WindowCaptureWin`.
- Propagate `single_window: true` in `TileControlBus` `tile.upsert` messages.

---

## 2. Third-Party Keyboard/Mouse Sharing Coexistence

### Motivation
Multi-computer developers frequently run Input Leap, Deskflow, Barrier, Synergy, ShareMouse, or Logitech Flow alongside LumeWorkspace. Unconditional global hooks (`WH_MOUSE_LL`, `WH_KEYBOARD_LL`, `CGEventTap`) or pointer grabs (`ClipCursor`, `XGrabPointer`) collide with those tools, causing frozen cursors, double-typed characters, or stuck modifier keys.

### Isolated Implementation (`apps/desktop/src/lume_ext/input_coexist.{h,cpp}`)
- **Coexistence Modes (`InputCoexistenceMode`)**:
  - `native` (default): Full LumeWorkspace remote input capture and injection.
  - `view_only`: Install **zero** global keyboard/mouse hooks and drop inbound `input.event` messages; LumeWorkspace acts purely as a low-latency spatial display while the user's existing KM tool drives input.
  - `coexist_yield`: Install non-grabbing hooks only while a LumeWorkspace tile explicitly holds `visibility == "focus"` (`Contract 3: tile.qos`), yielding immediately on cursor edge-exit or configurable escape chord.
- **Platform Rules**:
  - **Windows**:
    - Never call `ClipCursor` or return `1` (swallow) from `WH_MOUSE_LL`/`WH_KEYBOARD_LL` unless focus lock is explicitly active; always chain `CallNextHookEx`.
    - Inspect `MSLLHOOKSTRUCT::flags & LLMHF_INJECTED` and `KBDLLHOOKSTRUCT::flags & LLKHF_INJECTED` (plus tag LumeWorkspace's own `SendInput` events via `dwExtraInfo = LUME_INPUT_TAG`) to prevent echo loops with third-party KM daemons.
    - Track depressed modifier keys (`VK_CONTROL`, `VK_SHIFT`, `VK_MENU`, `VK_LWIN`, `VK_RWIN`) and synthesize key-up releases whenever focus yields or a session disconnects.
  - **macOS**:
    - Use `kCGEventTapOptionListenOnly` in `view_only` and unfocused states.
    - Tag injected `CGEvent`s via `kCGEventSourceUserData = LUME_INPUT_TAG` and ignore foreign synthetic events when yielding.
  - **Linux (X11 / Wayland)**:
    - Prefer `uinput` or `xdg-desktop-portal` RemoteDesktop injection gated by `TileControlBus` focus state; never call `XGrabPointer` / `XGrabKeyboard` in `coexist_yield` or `view_only` modes.

### Minimal Upstream Seam
- Persist `input_coexistence_mode` in `config_center` (defaulting to `native`, overridable per host or globally).
- Wrap upstream hook installation and `input.event` sink entrypoints with `lume_ext::InputCoexistGuard`.

---

## 3. Integrated `usbmmidd_v2` Virtual Multi-Display Toggle & macOS Stable Self-Signing

### 3.1 Windows Virtual Multi-Display Toggle (`usbmmidd_v2`)

#### Motivation
Headless or single-monitor Windows hosts need 1–4 virtual displays to project multiple spatial screens into AR glasses without physical HDMI/DP dummy plugs.

#### Licensing & Distribution Rule
- **Do NOT commit third-party `usbmmidd_v2` binary driver payloads into the GPL-3.0 LumeWorkspace repository.**
- The open-source wrapper accepts an administrator-provisioned package at `%ProgramFiles%\LumeWorkspace\usbmmidd_v2`. Before invoking its installer or control utility, it requires canonical paths, rejects reparse points, and checks the owner and DACL on the installation directories and each payload. Only SYSTEM, Administrators and TrustedInstaller may own these paths or have write access.
- Run the host policy tests from an x64 MSVC Developer Command Prompt at the repo root. The test uses in-memory security descriptors and requires no driver installation.

  ```bat
  cl /nologo /std:c++20 /EHsc /Fo"%TEMP%\lume_driver_acl_test.obj" /Fe"%TEMP%\lume_driver_acl_test.exe" desktop\extensions\windows_driver_acl_test.cpp Advapi32.lib
  "%TEMP%\lume_driver_acl_test.exe"
  ```

#### Isolated Implementation (`apps/desktop/src/lume_ext/vdisplay_win.{h,cpp}`)
- **Driver Detection**: Query installed Indirect Display Drivers via SetupAPI (`SetupDiGetClassDevs` on `GUID_DEVCLASS_DISPLAY`) or `pnputil /enum-drivers` to verify `usbmmidd` presence before enabling UI toggles.
- **Privilege-Safe Toggle via `LumeWorkspaceService`**:
  - Execute `deviceinstaller64 enableidd 1` (add virtual display, up to 4) and `deviceinstaller64 enableidd 0` (remove virtual display) through the installed `LumeWorkspaceService` IPC channel (`branding.json -> windows_service_name`) so toggling displays from the desktop UI or AR Box Hub does not spam UAC prompts.
- **Display Profile & Lifecycle**:
  - Apply requested resolution/refresh (e.g., `1920x1080@60`, `2560x1440@60`) using `EnumDisplayDevicesW` + `ChangeDisplaySettingsExW`.
  - Map each active virtual `HMONITOR` deterministically to a `TileControlBus` `tile_id`.
  - On graceful host shutdown, disable created virtual displays automatically unless `persist_virtual_displays = true` is configured, preventing orphaned off-screen windows when returning to a physical monitor.

#### MIT Virtual Display Driver migration

`extensions/vdd_mit_win.h` implements the MIT backend for `--virtual-displays status|0..4`. Standard builds use the existing provider. A build with MIT support selects it only when the session helper reads an administrator-managed device binding.

1. Build on Windows with `python desktop/scripts/build_desktop.py --work-dir "$env:LUME_BUILD_DIR" --mit-vdd`. In a prepared source tree, the equivalent Xmake option is `--LUME_ENABLE_MIT_VDD=true`.
2. Provision one signed MttVDD device for LumeWorkspace. Use `Get-PnpDevice -PresentOnly -Class Display` to find its instance ID and assign it to `$OwnedInstanceId`. From elevated PowerShell, write the ID followed by `require-pipe-dacl` on its own line to enable the production pipe check. The file and its parent directories must have privileged owners and DACLs that grant write access only to privileged identities.

   ```powershell
   $binding = Join-Path $env:ProgramFiles 'LumeWorkspace\vdd-mit-device.txt'
   Set-Content -LiteralPath $binding -Value @($OwnedInstanceId, 'require-pipe-dacl') -Encoding Ascii
   icacls $binding /setowner '*S-1-5-32-544'
   ```

3. Restart the session helper through the service and run `lumeworkspace.exe --virtual-displays status`. Look for `"provider":"mit_vdd"` and `"require_pipe_dacl":true` for a production binding. Use `--virtual-displays 1..4` to set a count and `--virtual-displays 0` to drain the device before switching providers. An absent binding selects the existing provider. Invalid, redirected and writable bindings fail closed before work is queued. A one-line binding retains compatibility with independently provisioned upstream drivers.

The provider requires a single present MttVDD instance matching that ID. It sends UTF-16LE `PING` and `SETDISPLAYCOUNT 1..4` to the fixed local pipe, verifies the Windows driver host and limits named-pipe impersonation to identification. SetupAPI monitor enumeration confirms the count for the owned device before the operation succeeds. [MIT license](https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/master/LICENSE) · [Driver pipe implementation](https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/d2ad2d565a740b47db2f890fdd31b3e65e6952e7/Virtual%20Display%20Driver%20%28HDR%29/MttVDD/Driver.cpp#L2220-L2253)

An explicit `0` disables the owned PnP device and waits for zero attached monitors, including after the session helper restarts. The upstream settings loader treats a configured zero as one. A nonzero request re-enables the device as needed. Matching counts avoid a reload, and the provider attempts to restore the previous count or disabled state after failure. [Driver count handling](https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/d2ad2d565a740b47db2f890fdd31b3e65e6952e7/Virtual%20Display%20Driver%20%28HDR%29/MttVDD/Driver.cpp#L2596-L2602)

Commercial driver pipe DACL checklist

The upstream pipe grants Everyone full access. With `require-pipe-dacl` enabled, the helper verifies the connected pipe object's owner and allow ACEs before sending any command. Only SYSTEM, LocalService and Administrators are accepted. A missing or unreadable DACL or a broader allow entry fails closed. The helper also checks the hosting process and probes the pipe before reporting any nonzero count successful, including a matching count. A zero request uses SetupAPI to disable the owned device and clean up orphaned displays even if the pipe fails the check. Apply the checklist to the signed driver build selected for commercial deployment. [Upstream pipe security descriptor](https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/d2ad2d565a740b47db2f890fdd31b3e65e6952e7/Virtual%20Display%20Driver%20%28HDR%29/MttVDD/Driver.cpp#L2274-L2293)

- [ ] Use a signed driver build that creates `MTTVirtualDisplayPipe` with an explicit protected DACL and `PIPE_REJECT_REMOTE_CLIENTS`. Keep its owner and allow entries within SYSTEM, LocalService and Administrators. Give the SYSTEM helper `READ_CONTROL` to inspect the connected object.
- [ ] Inspect the pipe owner and effective DACL on a connected handle via `GetSecurityInfo`. Confirm that ordinary user, Authenticated Users, Everyone and anonymous tokens lack connection, write, DACL change, ownership change and pipe-instance creation rights. `FILE_GENERIC_WRITE` includes `FILE_CREATE_PIPE_INSTANCE`. [Windows named-pipe access rights](https://learn.microsoft.com/en-us/windows/win32/ipc/named-pipe-security-and-access-rights)
- [ ] On a clean release image, verify the approved helper can send `PING` and set a count. Verify a standard user and a remote client cannot open the vendor pipe. Check that a local process posing as the endpoint fails the helper's driver-host check. Repeat after driver restart and upgrade.
- [ ] Protect the device binding and driver settings with administrator-owned ACLs. Record the verified driver package hash, approved pipe DACL and access test results for the release.

After preparing the pinned source, run the provider test from the repo root in an x64 MSVC Developer Command Prompt. Set `LUME_BUILD_DIR` to the build workspace. The test checks real named pipes with explicit DACLs and runs 128 switch and orphan cleanup cycles against a simulated display device.

```bat
cl /nologo /std:c++17 /EHsc /I"%LUME_BUILD_DIR%\source\apps\desktop\src" /Fo"%TEMP%\lume_vdd_mit_test.obj" /Fe"%TEMP%\lume_vdd_mit_test.exe" desktop\extensions\vdd_mit_test.cpp Setupapi.lib Cfgmgr32.lib Advapi32.lib Uuid.lib
"%TEMP%\lume_vdd_mit_test.exe"
```

Commercial release checklist

- [ ] Pin the upstream revision and include its MIT copyright and license in the release notices. Review licenses of the selected source and package contents, and record the release package hash for each supported architecture.
- [ ] Build and stage a properly signed PnP package through the elevated installer. Verify the package catalog and expected publisher on the release image. Run HLK and submit through the Windows Hardware Compatibility Program for retail Windows Update distribution when applicable. [Microsoft driver signing options](https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/driver-signing-offerings)
- [ ] Verify the install tree, settings and pipe permissions. Run on clean supported Windows images with Secure Boot and Memory Integrity enabled. Exercise standard-user status/set-count through the service and verify that unexpected paths, writable packages and invalid commands fail.
- [ ] Verify `0 → 2 → 3 → 0`, repeated toggles, helper and OS restart, sleep/resume, physical monitor hot-plug, display capture through each change, upgrade, and uninstall. Confirm that Windows removes every owned display without touching unrelated monitors.
- [ ] Drain owned legacy displays before switching providers. Leave user-managed devices to their administrator. Verify rollback to the previous signed release. Run the installer scan to reject USBMMIDD and MttVDD payloads. Provision the signed driver separately.

### 3.2 macOS Stable Local Self-Signing Workflow

#### Motivation
macOS TCC binds **Screen Recording** and **Accessibility** permissions to an app's **Code Signing Designated Requirement**. Rebuilding with ad-hoc signing (`codesign -s -`) mutates the binary's CDHash every compile, forcing developers and self-builders to repeatedly remove and re-grant TCC permissions. Meanwhile, upstream official SignPath signing attribution cannot be reused by independent LumeWorkspace builds.

#### Workflow
1. **Strip Upstream SignPath Attribution**: `desktop/scripts/apply_branding.py` automatically strips SignPath code-signing references from `xmake.lua` and `apps/desktop/resources/Info.plist` and rewrites `CFBundleIdentifier` to `io.lumeworkspace.desktop` (`branding.json -> macos_signing.bundle_id`).
2. **One-Time Local Code-Signing Certificate**:
   - Create a self-signed Code Signing certificate in the login Keychain with Common Name `LumeWorkspace Local Development` (`branding.json -> macos_signing.certificate_cn`), marked **Always Trust** for Code Signing.
3. **Stable Reproducible Sign Step (`desktop/scripts/` or `xmake` post-build hook)**:
   ```bash
   # Resolve signing identity: prefer release Developer ID in CI, else local stable cert
   IDENTITY="${APPLE_DEVELOPER_ID:-LumeWorkspace Local Development}"
   BUNDLE_ID="io.lumeworkspace.desktop"

   # Extract SHA-256 fingerprint of the chosen certificate to pin the Designated Requirement
   CERT_HASH=$(security find-certificate -c "$IDENTITY" -Z -p | awk '/SHA-256 hash:/{print $3; exit}')

   codesign --force --deep --options runtime \
     --identifier "$BUNDLE_ID" \
     --requirements "=designated => identifier \"$BUNDLE_ID\" and certificate root = H\"$CERT_HASH\"" \
     --sign "$IDENTITY" \
     build/LumeWorkspace.app
   ```
   - Pinning the designated requirement to `identifier "io.lumeworkspace.desktop"` + stable certificate hash preserves Screen Recording and Accessibility grants across incremental rebuilds.
   - Headless CI jobs without a keychain certificate may fall back to `codesign --force --deep --sign -` strictly for compile/link verification (never for release packaging).

---

## 4. Upstream Merge Surface Summary

| Extension | New Isolated Files (`apps/desktop/src/lume_ext/`) | Upstream Hook Seam (1–5 lines each) |
| :--- | :--- | :--- |
| Branding Layer | `apps/desktop/src/branding/lume_branding.h` (generated) | `apply_branding.py` automated touchpoints |
| A. Single-Window Capture | `window_capture_win.{h,cpp}` | Capture config enum + Windows capture factory dispatch |
| B. KM Sharing Coexistence | `input_coexist.{h,cpp}` | `config_center` mode field + hook/sink guard wrapper |
| C.1 `usbmmidd_v2` Toggle | `vdisplay_win.{h,cpp}` | `LumeWorkspaceService` IPC handler + display settings panel |
| C.2 macOS Stable Signing | `xmake` post-build hook / CI release step | `Info.plist` bundle ID (handled by `apply_branding.py`) |
| D. LumeBox Dark Theme | none: `desktop_theme.py` recolours the generated `.slint` copies from `branding.json` → `desktop_theme` | `--style fluent-light` → `fluent-dark` in `apps/desktop/xmake/rules/slint.lua` |

## 5. Hub desktop source bridge

The opt-in [desktop Hub bridge](hubbridge/README.md) attaches a `desktop` tile to the owner's local TileControlBus. A configured native capture process applies encoder limits, video pause and IDR, plus focused input and release operations. The backend protocol runs over stdin and stdout with acknowledgments after application.

## 6. Windows direct capture prototype

The [WGC/D3D11 bridge](direct_win/README.md) publishes selected window or monitor surfaces as Contract 1 DXGI shared handles in a bounded FrameIngress tile.
