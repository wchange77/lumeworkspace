# LumeWorkspace Real-Device Bringup & `v0.1.0` Verification Playbook

This playbook defines the end-to-end verification sequence before tagging `v0.1.0` and deploying onto physical hardware across both supported form factors.

---

## 0. Automated Full-Stack Host Gate (Run First)

Run the unified verification script from repository root:

```bash
bash ./tools/check_release_readiness.sh
```

Every host-installed suite MUST report `PASS` with `FAIL=0` (and GitHub Actions MUST show all CI jobs green on `main`, covering Linux C11 ASan/UBSan, Go `-race`, Python, and Rust `--all-features`).

---

## 1. Form Factor 1 (Primary) — Dedicated RK3566 Android ARM64 AR Box

### 1.1 Pre-Bringup Checklist
- [ ] **Media Decode (`rtc/`)**: Build `liblume_rtc.so` (`rtc/CMakeLists.txt` + `rtc/android/README.md`) against Android NDK (API 28+, linking public `mediandk` + `nativewindow` only), verify `lume_rtc_tile_*` + `LumeRtc.java` JNI exports (`rtc/android/liblume_rtc.map`), and test loopback/ADB delivery with `lume-au-send` (`LAU1` over TCP `adb forward`).
- [ ] **Spatial Runtime & Renderer (`box/`)**: Build `liblume_box.so` (`box/crates/runtime`, `box/include/lume_box_android.h`) for `aarch64-linux-android` with `--features native-vulkan`, wire `LumeBoxFrameSource` via `tools/interop/lume_android_glue.h` (`lume_rtc_box_source_make()`, which translates `lume_rtc_tile_consume_latest_ahb`'s `1/0` return into `LumePoolStatus` `0/1`), and verify the Android shell enables both `VK_ANDROID_external_memory_android_hardware_buffer` and `VK_EXT_queue_family_foreign` on `VkDevice`.
- [ ] **Hardware Confidentiality Boundary**: Provide glasses USB HID driver & optical calibration strictly via external runtime JSON profile (`GlassesProfile`) and `lume_box_push_imu()` samples — zero proprietary VID/PIDs or NDA distortion tables compiled into open-source crates.
- [ ] **Hub Control Plane (`hub/`)**: Build the zero-CGO ARM64 binary via `bash ./hub/scripts/build-targets.sh`, start `lumehub` with pairing OFF by default, and verify owner-only IPC commands (`lumehub pair`, `lumehub status --json`, `lumehub devices --json`, `lumehub revoke <id>`), Ed25519 TLS 1.3 mTLS trust persistence, mobile touch/rotation (`hub/internal/mobile`), and offline-clock tolerance.

### 1.2 Hardware Acceptance Gates
1. **3DoF Comfort**: Motion-to-Photon (M2P) latency **<= 15 ms** (target <= 10 ms); 15-minute static wear shows zero visible text jitter and controlled yaw drift; recenter settles in **<= 1 frame (< 16 ms)**.
2. **Multi-Source Concurrency**: 1 Focus 1080p60 desktop + 2–3 Peripheral 720p15 tiles (desktop/Android/iPhone) run stably for **>= 30 minutes** with 100% hardware decode (`MediaCodec`), zero software fallback, and zero memory/buffer leaks.
3. **Off-FOV Pause & Resume**: Turning away (`hidden`) drops stream video bandwidth to **0 bps**; looking back (`focus`) resumes clean IDR output in **<= 150 ms** with zero corrupt/green frames.
4. **Network Resilience**: Unplugging Ethernet or switching Wi-Fi recovers active sessions in **<= 3 seconds** without losing unrelated tiles.
5. **Physical HID Control (`hw/esp-hid`)**: Moving gaze/pointer onto a bound iOS tile drives cursor & keyboard cleanly; shifting focus away or unplugging immediately emits `RELEASE_ALL` (`0x11`). Before connecting physical ESP32-S3 hardware, run `lume-ehid-sim --pty` (`hw/esp-hid/tools/lume_ehid_sim.c`) to verify live `lumehub` serial framing end-to-end.
6. **GPL-3.0 §6 Hardware Freedom**: Confirm users of any shipped AR box retain full documented instructions and technical means to rebuild and replace GPL-3.0 userland binaries without cryptographic lockdown.

---

## 2. Form Factor 2 (Parallel) — Direct-Plug Windows & macOS

### 2.1 macOS Bringup
1. Run offline readiness diagnostics (`python3 ./desktop/scripts/bringup_check.py`) and build/sign with a stable local identity (`desktop/scripts/mac-local-sign.sh`) so Screen Recording & Accessibility permissions persist across rebuilds.
2. Verify `direct/macos/` Swift `ScreenCaptureKit` → `IOSurfaceRef` zero-copy capture (`bash ./direct/macos/build_and_test.sh`, then `lume-direct-macos --list-displays` / `--capture-display 0 --fps 60 --seconds 3`) produces local `LUME_HANDLE_IOSURFACE = 3` frames with 1:1 retain/release accounting and **<= 16 ms** glass-to-glass latency.
3. Confirm zero `CrossDesk` UI/directory residue and zero default outbound calls to `crossdesk.cn`.

### 2.2 Windows Bringup
1. Run `python3 ./desktop/scripts/bringup_check.py` and install the signed/CI-built NSIS package from `Desktop Packages` (`windows-2022` artifact) on a clean Windows machine; confirm `LumeWorkspaceService` starts automatically while unattended sharing remains opt-in (`Unattended\Enabled != 1`).
2. Verify normal launch runs without UAC elevation (`asInvoker`), `--capture-window` isolates single application windows cleanly (and normal launch clears inherited `LUMEWORKSPACE_CAPTURE_WINDOW`), and third-party mouse/keyboard tools coexist without hook drops.
3. Verify opt-in `desktop/hubbridge` registers with `hub/` as `kind: "desktop"` and obeys `focus` / `peripheral` / `hidden` QoS directives (also verified offline by `desktop/hubbridge/bridge_e2e_test.go`).
4. **Commercial Mass-Production Gate**: Confirm shipped desktop packages do NOT bundle Amyuni `usbmmidd_v2` or its standalone installers (enforced by `smoke_desktop.py`). For MIT virtual displays, use `--mit-vdd` builds with the ACL-checked `MttVDD` device binding and complete the hardened pipe DACL verification checklist in `desktop/ENHANCEMENTS.md` prior to commercial hardware shipment.
