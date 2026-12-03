<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeBox Built-in AirPlay Receiver (`box/airplay`)

Zero-install iPhone / iPad / macOS Screen Mirroring receiver for **LumeBox** (`GPL-3.0-only`).

## Why This Exists
- On iOS, custom screen-casting apps must use Apple's ReplayKit Broadcast Extension (requiring app installation/sideloading and a manual "Start Broadcast" tap every session).
- Embedding a lightweight AirPlay Mirroring receiver inside **LumeBox** lets any iPhone or iPad pull down **Control Center → Screen Mirroring → LumeBox** with **zero iOS app installation**, streaming hardware-decoded H.264 directly into the box's 3D curved Vulkan workspace alongside desktop and Android tiles.
- The existing `ios/LumeCast` app remains available for workflows requiring Ed25519 zero-trust pinning or off-FOV 0 bps sender pause.

## Architecture
- Wraps pinned upstream **`FDH2/UxPlay`** (`GPL-3.0-or-later`) RAOP/AirPlay core (`lib/`) without GStreamer or Avahi.
- Exports `_airplay._tcp` and `_raop._tcp` TXT records over `stdout` JSON so Android `LumeBox` registers them cleanly through native `NsdManager` (avoiding port 5353 contention with Android's system `mdnsd`).
- Enrolls as a local owner-trusted source on `lumehub`'s `TileControlBus` Unix socket (`bus.sock`) using OpenSSL `EVP_PKEY_ED25519` (`kind: "ios"`, dynamic portrait/landscape resize via `source.ping`, view-only input boundary unless ESP-HID is bound).
- Wraps decrypted Annex-B H.264/H.265 frames in standard 44-byte big-endian `LAU1` TCP headers and forwards them to `LumeRtc`'s loopback hardware `MediaCodec` → `AHardwareBuffer` → Vulkan pipeline.

## Host Unit Tests (C11 ASan/UBSan)
```bash
cc -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined -Ibox/airplay box/airplay/test_lau1_frame.c -o /tmp/test_lau1_frame && /tmp/test_lau1_frame
```

## Android ARM64 PIE Build
```bash
bash box/airplay/build_android_arm64.sh --ndk "$ANDROID_NDK_HOME" --out box/airplay/build-android-arm64/liblumeairplay.so
```
