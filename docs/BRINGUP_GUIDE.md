# LumeWorkspace Five-Platform Release & Real-Device Bringup Playbook (`v0.6.0`)

This playbook defines the end-to-end verification, packaging, installation, and hardware bringup sequence for LumeWorkspace `v0.6.0` (`GPL-3.0-only`) across all five target platforms (Windows, macOS, Linux, Android, and iOS) and both supported form factors.

---

## 0. Automated Full-Stack Host Gate (Run First)

Run the unified verification script from repository root:

```bash
bash ./tools/check_release_readiness.sh
```

Every host-installed suite MUST report `PASS` with `FAIL=0` (covering public hygiene & Contract 1/2/3 conformance, Python desktop tests, C11 ASan/UBSan suites, Go `-race` tests, Rust `--all-features`, and on macOS the `direct/macos/build_and_test.sh` bridge plus `ios/LumeCast/scripts/build_ios.sh --test` when present). GitHub Actions MUST show all CI jobs green on `main` before tagging a release.

---

## 1. `v0.6.0` Five-Platform Installable Package Matrix

The unified workflow [`.github/workflows/release-packages.yml`](../.github/workflows/release-packages.yml) builds, smoke-tests, ban-checks (zero closed-source virtual display drivers, unpinned `mttvdd` binaries, `deviceinstaller`, or legacy `crossdesk` payloads), and hashes all platform deliverables into a single sorted LF `SHA256SUMS.txt`.

| Platform | Release Artifacts (`<ver>` e.g. `0.6.0`) | Local Build Command | Install / Deployment Path |
| :--- | :--- | :--- | :--- |
| **Hub Control Plane** (Linux, macOS, Windows) | `lumehub-{linux,darwin}-{amd64,arm64}`, `lumehub-windows-amd64.exe` | `bash hub/scripts/build-targets.sh --version 0.6.0` | Copy binary to host; verify `lumehub --version` and owner-only IPC socket/pipe. |
| **Windows Desktop** (x64) | `lumeworkspace-win-x64-<ver>-hubbridge.exe`, optional `lume-direct-win-x64-<ver>.exe` | `python desktop/scripts/build_desktop.py --work-dir <DIR> --version 0.6.0 --bundle-hubbridge` | Run NSIS `.exe` installer; `LumeWorkspaceService` starts at boot with unattended OFF by default. |
| **macOS Desktop** (Apple Silicon & Intel) | `lumeworkspace-macos-{arm64,x86_64}-<ver>-hubbridge[-adhoc-test].dmg`, `lume-direct-macos-{arm64,x86_64}-<ver>` | `python3 desktop/scripts/build_desktop.py --work-dir <DIR> --version 0.6.0 --bundle-hubbridge` | Mount `.dmg`, drag `LumeWorkspace.app` to `/Applications`; grant Screen Recording & Accessibility. Local dev signing uses `desktop/scripts/mac-local-sign.sh`. |
| **Linux Desktop** (Ubuntu 24.04 x64) | `lumeworkspace-linux-amd64-<ver>-hubbridge.deb`, `lumeworkspace-virtual-desktop-xfce-linux-amd64-<ver>-hubbridge.deb` | `python3 desktop/scripts/build_desktop.py --work-dir <DIR> --version 0.6.0 --wayland --bundle-hubbridge` | `sudo apt install ./lumeworkspace-linux-amd64-0.6.0-hubbridge.deb` (add the `-virtual-desktop-xfce` `.deb` for Xfce virtual sessions). |
| **Android AR Box** (ARM64, API 28+) | `lumebox-android-arm64-<ver>.apk` (`box/android/build/lumebox-android-arm64.apk`) | `bash box/android/scripts/stage_native.sh --apk --release` (the release variant; a local build has no release key and is signed with a throwaway one whose certificate says "NOT FOR RELEASE"; plain `--apk` is the debuggable build) | `adb install lumebox-android-arm64-0.6.0.apk` (the published package: non-debuggable release variant signed with the project's release key; a box that still has the debug-signed v0.5.0 package, or a self-built one, must `adb uninstall org.lumeworkspace.box` first, which clears its pairing data; from v0.6.0 on, one release installs over another with `adb install -r`; bundles `liblume_box.so`, `liblume_box_jni.so`, `liblume_rtc.so`, `liblumehub.so` PIE). |
| **Android Mobile Cast** (`arm64-v8a` + `armeabi-v7a`, API 33+) | `lumecast-android-<ver>.apk` (published: R8-shrunk release variant signed with the project's release key; a local build writes `mobile/android/dist/lumecast-android-release.apk`, throwaway-signed) + `lumecast-android-<ver>-release-unsigned.apk` (the same build, unsigned) | `bash mobile/android/scripts/build_apk.sh` | `adb install -r lumecast-android-0.6.0.apk`, or sign `lumecast-android-0.6.0-release-unsigned.apk` with your own keystore via `apksigner`. |
| **iOS Mobile Cast** (`arm64`, iOS 16+) | `lumecast-ios-unsigned-<ver>.ipa` | `bash ios/LumeCast/scripts/build_ios.sh --unsigned-ipa --version 0.6.0 --out <DIR>` | Unsigned CI `.ipa` verifies Xcode/XcodeGen packaging; install onto an iPhone/iPad over USB via `--sideload --team-id <TEAM_ID>` (see Section 4.2). |

Verify downloaded artifacts against the unified manifest before installing:

```bash
sha256sum -c SHA256SUMS.txt          # Linux
shasum -a 256 -c SHA256SUMS.txt      # macOS
```

---

## 2. Form Factor 1 (Primary) — Dedicated RK3566 Android ARM64 AR Box

### 2.1 Pre-Bringup Checklist
- [ ] **Installable Box APK (`box/android/`)**: Build and stage all native ARM64 libraries (`liblume_box.so`, `liblume_box_jni.so`, `liblume_rtc.so`, and Android PIE `liblumehub.so`) plus Vulkan 1.1 SPIR-V shaders and GPL notices via `bash box/android/scripts/stage_native.sh --apk`, verify host JNI tests (`bash box/android/jni/tests/run.sh`), and sideload `lumebox-android-arm64.apk` with `adb install -r`.
- [ ] **Media Decode (`rtc/`)**: Verify `liblume_rtc.so` links public Android NDK `mediandk` + `nativewindow` only (API 28+), exports match `rtc/android/liblume_rtc.map`, and loopback/ADB bringup works with `lume-au-send` (`LAU1` over TCP `adb forward`).
- [ ] **Spatial Runtime & Renderer (`box/`)**: Verify `liblume_box.so` (`--features native-vulkan`) wires `LumeBoxFrameSource` through `tools/interop/lume_android_glue.h` (`1/0` → `LumePoolStatus` `0/1`) and enables both `VK_ANDROID_external_memory_android_hardware_buffer` and `VK_EXT_queue_family_foreign` on `VkDevice`.
- [ ] **Hardware Confidentiality Boundary**: Load glasses USB HID drivers & optical calibration strictly via external runtime `GlassesProfile` JSON (<= 4 KiB) and generic `LumeBox.pushImu()` / `lume_box_push_imu()` samples — zero proprietary VID/PIDs or NDA distortion tables compiled into open-source crates.
- [ ] **Hub Control Plane (`hub/`)**: Verify pairing starts OFF by default, owner-only IPC commands (`lumehub pair`, `lumehub status --json`, `lumehub devices --json`, `lumehub revoke <id>`) emit valid `lume://pair` URIs (with pinned Ed25519 fingerprint), Ed25519 TLS 1.3 mTLS trust persists across restarts, and offline clocks are tolerated.

### 2.2 Hardware Acceptance Gates
1. **3DoF Comfort**: Motion-to-Photon (M2P) latency **<= 15 ms** (target <= 10 ms); 15-minute static wear shows zero visible text jitter and controlled yaw drift; recenter settles in **<= 1 frame (< 16 ms)**.
2. **Multi-Source Concurrency**: 1 Focus 1080p60 desktop + 2–3 Peripheral 720p15 tiles (desktop/Android/iPhone) run stably for **>= 30 minutes** with 100% hardware decode (`MediaCodec`), zero software fallback, and zero memory/buffer leaks.
3. **Off-FOV Pause & Resume**: Turning away (`hidden`) drops stream video bandwidth to **0 bps**; looking back (`focus`) resumes clean IDR output in **<= 150 ms** with zero corrupt/green frames.
4. **Network Resilience**: Unplugging Ethernet or switching Wi-Fi recovers active sessions in **<= 3 seconds** without losing unrelated tiles.
5. **Physical HID Control (`hw/esp-hid`)**: Moving gaze/pointer onto a bound iOS tile drives cursor & keyboard cleanly; shifting focus away or unplugging immediately emits `RELEASE_ALL` (`0x11`). Before connecting physical ESP32-S3 hardware, run `lume-ehid-sim --pty` (`hw/esp-hid/tools/lume_ehid_sim.c`) to verify live `lumehub` serial framing end-to-end.
6. **GPL-3.0 §6 Hardware Freedom**: Confirm users of any shipped AR box retain full documented instructions and technical means to rebuild and replace GPL-3.0 userland binaries without cryptographic lockdown.
7. **Shipping Network-ADB Lockdown Gate**: Shipping firmware images MUST keep network ADB (`:5555`) disabled by default (`persist.internet_adb_enable=0`, `persist.adb.tcp.port` unset/`-1`, `ro.adb.secure=1`, and no lab `/vendor/etc/init/lume_adb_persist.rc` or `/data/local/tmp/lume_adb_persist.rc`). Note that `tools/hil/rk3566_persist_adb.sh` is strictly for lab/dev unattended HIL units. Before converting a dev box to shipping state, clear the properties, delete any lab `lume_adb_persist.rc`, reboot, and verify over **USB ADB** with:
   ```bash
   bash tools/hil/board_smoke.sh --serial <usb-serial> --shipping-check --report shipping-report.json
   ```

---

## 3. Form Factor 2 (Parallel) — Desktop Clients (Windows, macOS, Linux)

### 3.1 Windows Bringup (`.exe`)
1. Run `python3 ./desktop/scripts/bringup_check.py` and install `lumeworkspace-win-x64-0.6.0-hubbridge.exe` on a clean Windows machine (also verified in CI by `desktop/scripts/smoke_windows_service.ps1`); confirm `LumeWorkspaceService` starts automatically while unattended sharing remains opt-in (`Unattended\Enabled != 1`).
2. Verify normal launch runs without UAC elevation (`asInvoker`), `--capture-window` isolates single application windows cleanly (and normal launch clears inherited `LUMEWORKSPACE_CAPTURE_WINDOW`), and third-party mouse/keyboard tools coexist without hook drops.
3. Verify opt-in `lume-hubbridge.exe` (bundled beside `lumeworkspace.exe` when built with `--bundle-hubbridge`) exits idle by default and, when started with an explicit `"enabled": true` config, registers with `hub/` as `kind: "desktop"` and obeys `focus` / `peripheral` / `hidden` QoS directives.
4. Verify standalone Windows direct capture (`desktop/direct_win/build_msvc.cmd` with Windows SDK `10.0.26100.0+`): run `lume-direct-win.exe --self-test` (zero NT handle leaks), `--list-displays`, and `--capture-display 0 --fps 60 --seconds 3`.
5. **Commercial Mass-Production Gate (MIT VDD)**: Closed-source virtual display drivers have been completely removed (`tools/audit-public.sh` and `vdd_mit_config.py --verify-pin --audit-tree` enforce commercial clearance). Confirm shipped desktop packages do NOT bundle `MttVDD` or `deviceinstaller*.exe` (enforced by `smoke_desktop.py`). Windows virtual displays use MIT `VirtualDrivers/Virtual-Display-Driver` (`MttVDD`, pinned in `desktop/extensions/VDD_MIT_PIN.txt`) by default via an administrator-provisioned `%ProgramFiles%\LumeWorkspace\vdd-mit-device.txt` binding with `require-pipe-dacl` enabled; complete the hardened pipe DACL verification checklist in `desktop/ENHANCEMENTS.md` prior to commercial hardware shipment.

### 3.2 macOS Bringup (`.dmg`)
1. Run `python3 ./desktop/scripts/bringup_check.py`. For daily use or upgrade testing, build/sign with a stable local Keychain identity (`desktop/scripts/mac-local-sign.sh`) or `APPLE_DEVELOPER_ID` so Screen Recording & Accessibility permissions persist across rebuilds (CI `-adhoc-test.dmg` images are for load/launch validation only).
2. Verify `direct/macos/` Swift `ScreenCaptureKit` → `IOSurfaceRef` zero-copy capture (`bash ./direct/macos/build_and_test.sh`, then `lume-direct-macos --list-windows`, `--window-id` / `--window-title`, or `--capture-display 0 --fps 60 --seconds 3`) produces local `LUME_HANDLE_IOSURFACE = 3` frames with 1:1 retain/release accounting and **<= 16 ms** glass-to-glass latency.
3. Confirm zero `CrossDesk` UI/directory residue and zero default outbound calls to `crossdesk.cn`.

### 3.3 Linux Bringup (`.deb`)
1. Install `lumeworkspace-linux-amd64-0.6.0-hubbridge.deb` (built with `--wayland --bundle-hubbridge` on Ubuntu 24.04) and, if needed, `lumeworkspace-virtual-desktop-xfce-linux-amd64-0.6.0-hubbridge.deb`.
2. Verify `smoke_desktop.py` passes (valid Debian package metadata, `/usr/share/doc/lumeworkspace/copyright` present, `lumeworkspace --version` matches, `lume-hubbridge` exits idle by default, zero banned files).
3. Verify Linux `xdg-desktop-portal` ScreenCast + `PipeWire` single-window `DMA-BUF` (`direct/include/lume_direct_portal_linux.h`) and opt-in local HubBridge attachment over the owner-only Unix socket.

---

## 4. Lightweight Mobile Companion Apps (Android & iOS)

> **Convergence Policy (D4)**: `mobile/android` and `ios/LumeCast` are scoped as the lightweight **Lume Companion App** (QR/6-digit pairing, wireless touchpad/keyboard remote, stream URL / Wi-Fi credential push, and lightweight fallback casting when `box/scrcpy` or `box/airplay` is unavailable). Heavy Android off-screen virtual-display app casting belongs to `box/scrcpy`, and zero-install iOS mirroring/video URL belongs to `box/airplay`.

### 4.1 Android Mobile Cast (`lumecast-android.apk`)
1. Install `lumecast-android-0.6.0.apk` via `adb install -r lumecast-android-0.6.0.apk` on an Android 13+ (API 33+) phone (`arm64-v8a` or `armeabi-v7a`). For production distribution, sign `lumecast-android-0.6.0-release-unsigned.apk` with your own keystore using `apksigner` and keep the verified 16 KB page alignment (`zipalign -c -P 16 4`).
2. Enroll with a running Hub using the `lume://pair` URI (or manual host/port + 6-digit code + Hub Ed25519 pin) and verify strict TLS 1.3 mTLS pairing succeeds and rejects mismatched pins with zero plaintext fallback.
3. Start foreground `MediaProjection` screen casting (`kind: "android"`) and verify:
   - Hardware `MediaCodec` H.264 (or opt-in H.265) streams Annex-B `LAU1` frames cleanly.
   - Rotating the phone updates tile geometry in place without dropping the session.
   - Moving the tile off-FOV (`hidden`) drops outbound video bitrate to **0 bps**, and returning focus emits a clean IDR frame.
4. Keep `LumeAccessibilityService` **OFF** by default to confirm clean view-only mode; then opt in via Android Accessibility settings to verify touch gestures (`DOWN/MOVE/UP/CANCEL`, `BACK`, `HOME`, `RECENTS`, scroll/fling) without root or external hardware.

### 4.2 iOS Mobile Cast (`lumecast-ios-unsigned.ipa` & Xcode USB Sideload)
CI builds `lumecast-ios-unsigned-0.6.0.ipa` (`Payload/LumeCast.app` + embedded `PlugIns/LumeCastBroadcast.appex`, `arm64`, iOS 16+) without signing credentials to guarantee clean compilation and bundle integrity. Because iOS requires code signing to install onto a physical device, sideload onto an iPhone or iPad locally over USB with Xcode 26+ and XcodeGen:

```bash
# 1. Run standalone Swift Core unit tests (requires swiftc only)
bash ios/LumeCast/scripts/build_ios.sh --test

# 2. Generate and configure local Xcode signing for USB sideload (never commit your Team ID)
bash ios/LumeCast/scripts/build_ios.sh --sideload --team-id <YOUR_APPLE_TEAM_ID>
```

On the connected iPhone/iPad:
1. Open **LumeCast**, paste the `lume://pair` URI (or enter Hub host/port, 6-digit code, and Ed25519 SPKI pin), and verify pinned TLS 1.3 pairing rejects wrong certificates with zero plaintext fallback.
2. Tap the system broadcast picker (`RPSystemBroadcastPickerView` bound to `LumeCastBroadcast.appex`) to start ReplayKit screen casting (`kind: "ios"`).
3. Verify orientation rotation updates in place, `hidden` QoS pauses VideoToolbox encoding to **0 bps**, and returning focus triggers an immediate IDR frame.
4. **Input Policy Gate**: Confirm iOS remains strictly **View-Only** (software input commands return `source_unavailable`) unless a physical ESP-HID dongle (`hw/esp-hid`) is explicitly bound to that iOS tile on Hub (`lumehub -hid '<TILE>@<DEVICE_ID>=serial:<TTY>'`).

---

## 5. Release Pipeline Dry-Run & Tag Publication

1. **Dry-Run Before Tagging**: Trigger **Release Packages** (`.github/workflows/release-packages.yml`) via `workflow_dispatch` on `main` with `version: 0.6.0` and `publish_release: false`. All 8 parallel build jobs and `assemble-release` run under `permissions: contents: read`, verifying per-job checksums, enforcing the commercial ban gate, and uploading the unified `lumeworkspace-release-0.6.0` bundle artifact (including merged sorted LF `SHA256SUMS.txt`).
2. **Tag & Publish**: Once dry-run artifacts pass device bringup, create and push the release tag (e.g. `git tag -a v0.6.0 -m "Release v0.6.0" && git push origin v0.6.0`). Only a repository admin can create a `v*` tag (tag ruleset), and the two Android packages are signed with the release key kept in the `android-release` environment, so its `ANDROID_RELEASE_*` secrets and the `ANDROID_RELEASE_CERT_SHA256` variable have to exist first. Only on `refs/tags/v*` does `publish-release` (`permissions: contents: write`) execute, creating a draft GitHub Release if missing and uploading every platform package plus the unified `SHA256SUMS.txt` with `gh release upload --clobber`.
