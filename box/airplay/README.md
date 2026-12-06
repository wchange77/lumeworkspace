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

## Pre-auth Regression Tests (Linux host, ASan/UBSan)
`build_host.sh` builds the receiver for the host from the same pinned UxPlay, `patches/` and libplist as the
Android build (needs `git`, a C compiler and the OpenSSL headers), plus `test_airplay_preauth`. The test starts
that receiver, talks to it over `127.0.0.1` only, and checks that hostile requests sent before pairing are
refused without killing the process or ending an approved session, and that a normal client (open mode and
PIN mode) still pairs and reaches `SETUP`.
```bash
bash box/airplay/build_host.sh
box/airplay/build-host/test_airplay_preauth box/airplay/build-host/lume_airplay
```

## Upstream Patches (`patches/`)
Applied in order to the pinned UxPlay checkout by both build scripts.
- `0001`: `SETUP` in PIN mode requires a finished pair-verify of the key registered by pair-setup-pin.
- `0002`: requests that arrive before pairing can no longer abort the process (session-ID assert, unfinished
  431 response, SRP steps out of order, small-order X25519 key, IPv6 zone assert); a PIN works only once and
  only after `/pair-pin-start`, with a delay after wrong attempts; with the video-URL channel off every
  HTTP/1.1 request is refused; the application hears about a connection only once it is an identified client,
  and without `nohold` a connection that has reached `SETUP` can be replaced only from its own address.

## Android ARM64 PIE Build
```bash
bash box/airplay/build_android_arm64.sh --ndk "$ANDROID_NDK_HOME" --out box/airplay/build-android-arm64/liblumeairplay.so
```
