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
- [ ] **Media Decode (`rtc/`)**: Build `rtc/` against Android NDK (API 28+, linking public `mediandk` + `nativewindow` only) and verify `backend_mediacodec.c` outputs `LUME_HANDLE_AHARDWAREBUFFER` (`5`) frames into `LumeFramePool` (<= 3 in-flight).
- [ ] **Spatial Renderer (`box/`)**: Enable `native-vulkan` feature and verify the Android shell requests both `VK_ANDROID_external_memory_android_hardware_buffer` and `VK_EXT_queue_family_foreign` when creating `VkDevice`.
- [ ] **Hardware Confidentiality Boundary**: Provide glasses USB HID driver & optical calibration strictly via external runtime profile (`DisplayProfile`) or out-of-tree `PoseProvider` plugin — zero proprietary VID/PIDs or NDA distortion tables compiled into open-source crates.
- [ ] **Hub Control Plane (`hub/`)**: Start `lumehub` with pairing OFF by default; verify 10-minute 6-digit pairing window, Ed25519 TLS 1.3 mTLS trust persistence, and offline-clock tolerance (no NTP dependency).

### 1.2 Hardware Acceptance Gates
1. **3DoF Comfort**: Motion-to-Photon (M2P) latency **<= 15 ms** (target <= 10 ms); 15-minute static wear shows zero visible text jitter and controlled yaw drift; recenter settles in **<= 1 frame (< 16 ms)**.
2. **Multi-Source Concurrency**: 1 Focus 1080p60 desktop + 2–3 Peripheral 720p15 tiles (desktop/Android/iPhone) run stably for **>= 30 minutes** with 100% hardware decode (`MediaCodec`), zero software fallback, and zero memory/buffer leaks.
3. **Off-FOV Pause & Resume**: Turning away (`hidden`) drops stream video bandwidth to **0 bps**; looking back (`focus`) resumes clean IDR output in **<= 150 ms** with zero corrupt/green frames.
4. **Network Resilience**: Unplugging Ethernet or switching Wi-Fi recovers active sessions in **<= 3 seconds** without losing unrelated tiles.
5. **Physical HID Control (`hw/esp-hid`)**: Moving gaze/pointer onto a bound iOS tile drives cursor & keyboard cleanly; shifting focus away or unplugging immediately emits `RELEASE_ALL` (`0x11`).
6. **GPL-3.0 §6 Hardware Freedom**: Confirm users of any shipped AR box retain full documented instructions and technical means to rebuild and replace GPL-3.0 userland binaries without cryptographic lockdown.

---

## 2. Form Factor 2 (Parallel) — Direct-Plug Windows & macOS

### 2.1 macOS Bringup
1. Build and sign with stable local identity (`desktop/scripts/mac-local-sign.sh`) so Screen Recording & Accessibility permissions persist across rebuilds.
2. Verify `direct/` real `IOSurfaceRef` zero-copy capture path (`LUME_HANDLE_IOSURFACE = 3`) produces local displays at **<= 16 ms** glass-to-glass with zero network loopback encode/decode.
3. Confirm zero `CrossDesk` UI/directory residue and zero default outbound calls to `crossdesk.cn`.

### 2.2 Windows Bringup
1. Install the signed/CI-built NSIS package from `Desktop Packages` (`windows-2022` artifact) on a clean Windows machine; confirm `LumeWorkspaceService` starts automatically while unattended sharing remains opt-in (`Unattended\Enabled != 1`).
2. Verify normal launch runs without UAC elevation (`asInvoker`), `--capture-window` isolates single application windows cleanly (and normal launch clears inherited `LUMEWORKSPACE_CAPTURE_WINDOW`), and third-party mouse/keyboard tools coexist without hook drops.
3. Verify opt-in `desktop/hubbridge` registers with `hub/` as `kind: "desktop"` and obeys `focus` / `peripheral` / `hidden` QoS directives.
4. **Commercial Mass-Production Gate**: Confirm shipped desktop packages do NOT bundle Amyuni `usbmmidd_v2` (enforced by `smoke_desktop.py`), and complete migration to the MIT-licensed Windows Virtual Display Driver outlined in `desktop/ENHANCEMENTS.md` prior to commercial hardware shipment.
