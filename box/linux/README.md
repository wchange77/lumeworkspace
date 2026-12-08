<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Linux box renderer

Run `cargo test --locked -p lume-box-linux` from `box/`. The Linux build uses a C11 compiler, pkg-config and OpenSSL development headers. `lume-box-linux --self-test --target auto` runs the offline probes. The `headless_hub_lau1_pose_and_controls_release_on_sigterm` test runs the actual binary against a local simulated Hub.

`--run` needs the Hub Unix socket and a private, mode-0600 file containing the raw 32-byte Ed25519 seed. Enroll its public key as the local Hub device `scene` through the Hub's owner interface. Each Hub socket authenticates independently.

```sh
lume-box-linux --run --headless --hub-socket "$HUB_SOCKET" \
  --scene-seed "$SCENE_SEED" --lau1 7:h264:18007
```

Set one `--lau1 TILE_ID:h264:PORT` or `--lau1 TILE_ID:h265:PORT` per input. Point the sender or local Hub media forwarding at the corresponding loopback UDP port. Use port `0` for an ephemeral port reported in the startup JSON. Only online, visible Hub tiles consume frames. LAU1 is a loopback bring-up transport. The headless backend uses the RTC CPU_SHM fixture decoder and synthetic motion.

For hardware output, build with `cargo build --locked -p lume-box-linux --features kms` and supply `--profile PROFILE.json` in place of `--headless`. The build also needs libavcodec, libavutil, libdrm, GBM, EGL and GLES2 development packages. On Ubuntu these are `libavcodec-dev libavutil-dev libdrm-dev libgbm-dev libegl-dev libgles-dev` and their package dependencies. Set `--target nuc` for VA-API or `--target rk3588` for an FFmpeg build with `h264_rkmpp` and `hevc_rkmpp` (as needed by the configured streams). Use `--render-node` to select a VA-API device. Pass `--drm-device` when the output is on a card other than `/dev/dri/card0`. The process needs DRM master, a connected mode matching the profile and access to the glasses' hidraw interfaces.

The profile contains a `display` object with `panel_width`, `panel_height`, `refresh_hz`, `horizontal_fov_deg`, `vertical_fov_deg` and `stereo_layout` (`mono`, `sbs_half` or `sbs_full`). Supply two XYZ offsets in metres as `eye_offsets_m`. Take field-of-view and eye offsets from the glasses' calibration.

Pass `--evdev /dev/input/eventN` to use a remote or a `gpio-keys` device. `--web-remote ADDR:PORT --remote-token-file FILE` enables the HTTP control page. The token file contains 64 hex digits and uses mode 0600. On a local console open `http://ADDR:PORT/?token=TOKEN` from the intended client. Bind only to a trusted interface. Both controls drive the same HUD engine. The renderer handles D-pad, pointer, input release, zoom and recenter. The Hub remains authoritative for tile eviction and focus QoS. Consent and administrative settings still use the Hub's existing owner tools.

SIGINT, SIGTERM and loss of the Hub connection stop the session, close the control connection, drain submitted frames and release media and input resources. For a clean signal exit, the final JSON reports checked-out frames returned, pose sequence and remaining frame holds.

The hardware path uses EGL DMA-BUF import and a GPU-side texture copy before DRM/KMS page flips. It handles one-object, two-plane NV12/P010 exports and requires identity lens distortion. Validate actual modifiers, colour, display timings, end-to-end latency and device hot-unplug on NUC and RK3588. Native Vulkan DMA-BUF import, the optical warp pass and added display modes remain follow-up work.
