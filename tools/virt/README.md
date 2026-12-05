<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Linux Virtual-Hardware Verification Suite (`tools/virt/`)

Replaces physical NUC (x86_64) and RK3588 (ARM64) Linux boxes for Phase 1 and
Phase 4 exit-gate verification using software Vulkan (Mesa lavapipe), isolated
network namespaces (`veth`), synthetic and loopback V4L2 video, and virtual
nl80211 Wi-Fi radios (`mac80211_hwsim`).

## Tracks

| Script | Target Subsystem | Always-On (Rootless) Proof | Auto-Detected Virtual Kernel Hardware |
| :--- | :--- | :--- | :--- |
| `virt_vulkan_hud.sh` | `box/linux`, `box/crates/render` | Mesa lavapipe (`VK_ICD_FILENAMES=...lvp_icd*`) real two-pass Vulkan rendering (`tile.*` + `warp.*`), `VK_EXT_headless_surface`, OLED black void + 3 curved tiles + zoom + head overlay + SBS 3D pixel checks, 64-bit `struct input_event` HUD closure, live `WebRemoteServer` HTTP | `vkms` DRM card (`DRIVER=vkms` only), `/dev/uinput` live remote injection (CI-only; intentionally skipped on desktop hosts) |
| `virt_netmode_offline.sh` | `hub/netmode`, `box/capture/offline` | Single-radio exclusion, dual-NIC concurrency, hot-unplug degradation, rollback, `hostapd.conf` `0600` + Avahi XML + real `dnsmasq --test`, `lume-offline-net` sysfs + `AF_UNIX` usbmuxd + RFC 3927 IPv4LL | `unshare -rn` (`LUME_UNSHARE_BIN`) isolated `veth0<->veth1` IPv4LL multicast `224.0.0.251:5353` mDNS + live `dnsmasq`; `mac80211_hwsim` read-only `LinuxProbe` (strictly `driver==mac80211_hwsim`); live `hostapd` (root/CI only) |
| `virt_capture_pipeline.sh` | `box/capture`, `rtc` local transport | `ffmpeg` (`libx264` CPU-only) -> `LUME_CAPTURE_BACKEND_VIRTUAL` -> `AF_UNIX SOCK_SEQPACKET` + `memfd` receiver + D2 dual-fence; standalone Contract 6 `lume-capture` + PTY ESP32-S3 HID + `source.evict` | Live `v4l2loopback` `/dev/video*` (`LUME_V4L2_LOOPBACK_DEV`) fed by `ffmpeg` YUYV -> real kernel V4L2 `VIDIOC_STREAMON`/`DQBUF` + YUYV-to-NV12 + dual-fence |

## Quick Start

```bash
# Run all tracks (uses ephemeral mktemp dir under $TMPDIR)
bash tools/virt/run_linux_virt_suite.sh

# Run offline self-tests (portable: Linux & macOS, zero Vulkan/kernel deps)
bash tools/virt/run_linux_virt_suite.sh --self-test
python3 -m unittest discover -s tools/virt -p 'test_*.py' -v
```

## Safety Guardrails

- **Host GPU isolation**: `virt_vulkan_hud.sh` and `lume-virt-lavapipe-box`
  refuse to run unless `VK_ICD_FILENAMES` / `VK_DRIVER_FILES` points strictly to
  a Mesa lavapipe ICD manifest (`lvp_icd*.json`) and reject any non-`CPU`
  `VkPhysicalDevice`. `ffmpeg` uses CPU `libx264` / `rawvideo` exclusively.
- **Host network isolation**: Every `ip` / `veth` / `dnsmasq` command runs
  inside an isolated `unshare -rn` network namespace. `netmode-harness --probe-hwsim`
  explicitly skips all non-`mac80211_hwsim` interfaces so real Wi-Fi NICs are
  never touched.
