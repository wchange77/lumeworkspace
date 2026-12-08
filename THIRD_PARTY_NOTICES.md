# Third-Party Open-Source & Runtime Notices

LumeWorkspace is released under the **GNU General Public License v3.0 (`GPL-3.0-only`)**.
It builds upon and integrates the following upstream open-source projects and platform components, whose copyrights and license terms are preserved below.

## Upstream & Library Components

| Component | Source / Vendor | Copyright | License | Usage in LumeWorkspace |
| :--- | :--- | :--- | :--- | :--- |
| **CrossDesk** | https://github.com/kunkundi/crossdesk | Copyright (c) 2026 JUNKUN DI | `GPL-3.0-only` | Base for rebranded desktop host/client (`desktop/`), virtual display integration, and multi-device control protocols |
| **MiniRTC** | https://github.com/kunkundi/minirtc | Copyright (c) 2026 JUNKUN DI | `LGPL-3.0-only` | Low-latency real-time audio/video/data transport engine (`rtc/`), paired with Linux ARM64 hardware decode |
| **CrossDesk Server** | https://github.com/kunkundi/crossdesk-server | Copyright (c) 2026 JUNKUN DI | `LGPL-3.0-only` | Self-hosted signaling and TURN relay backend wrapped by `hub/` |
| **Slint** | https://github.com/slint-ui/slint | SixtyFPS GmbH | `GPL-3.0-only` | Declarative desktop GUI toolkit used by the upstream desktop client |
| **go-winio** | https://github.com/Microsoft/go-winio | Copyright (c) 2015 Microsoft | `MIT` | Pinned module `v0.6.2`; Windows Named Pipe IPC transport in `hub/` (`TileControlBus`) |
| **golang.org/x/sys** | https://cs.opensource.google/go/x/sys | The Go Authors | `BSD-3-Clause` | Platform syscall helpers (pinned module `v0.10.0`) used by `hub/` IPC |
| **Rockchip MPP (`librockchip_mpp`)** | https://github.com/rockchip-linux/mpp | Rockchip Electronics Co., Ltd. | `Apache-2.0` | System-installed runtime shared library dynamically loaded by the isolated ARM64 decode worker (`rtc/`); never statically linked |
| **UxPlay** | https://github.com/FDH2/UxPlay | F. Duncanh, RPiPlay & AirPlay Server Contributors | `GPL-3.0-or-later` | Built-in AirPlay Mirroring receiver core (`box/airplay/`, commit `dcbeb072d537521037d9a3f99e9ce00cf0a93b71` in `box/airplay/build_android_arm64.sh`) statically compiled into the Android ARM64 `liblumeairplay.so` helper |
| **QR Code generator library** | https://www.nayuki.io/page/qr-code-generator-library | Copyright (c) Project Nayuki | `MIT` | Portions of the Android AR Box pairing QR encoder are derived from it (`box/android/app/src/main/java/org/lumeworkspace/box/QrCode.kt`); notice text below |
| **libplist** | https://github.com/libimobiledevice/libplist | Nikias Bassen, Jonathan Beck & libimobiledevice Contributors | `LGPL-2.1-or-later` | Apple binary/XML property list parser used by `box/airplay/` (commit `2117b8fdb6b4096455bd2041a63e59a028120136` in `box/airplay/build_android_arm64.sh`) |
| **OpenSSL (`libcrypto`, `libssl`)** | https://github.com/openssl/openssl | The OpenSSL Project Authors | `Apache-2.0` | Cryptographic primitives (AES, SRP, Curve25519, Ed25519; `3.5.10 LTS`, commit `938b2b47eb2a7c2d12fd0f23aa14b560249883ca` in `box/airplay/build_android_arm64.sh`) statically linked into `box/airplay/`; `libssl` + `libcrypto` of the same commit statically linked into the Android build of `box/moonlight/` (`box/moonlight/build_android_arm64.sh`) for GameStream pairing and HTTPS with a client certificate (host builds use the system OpenSSL 3) |
| **scrcpy (`scrcpy-server`)** | https://github.com/Genymobile/scrcpy | Copyright (C) 2018 Genymobile; Copyright (C) 2018-2026 Romain Vimont | `Apache-2.0` | Optional runtime server deployed to `/data/local/tmp/scrcpy-server` on Android phones (pinned version `3.3.4` and SHA-256 in `box/scrcpy/SCRCPY_SERVER_PIN.txt`, not bundled in git), driven by LumeWorkspace's thin C11 client (`box/scrcpy/`) for virtual display single-app casting and UHID input |
| **Virtual-Display-Driver (`MttVDD`)** | https://github.com/VirtualDrivers/Virtual-Display-Driver | VirtualDrivers Contributors (MikeTheTech / Virtual-Display-Driver) | `MIT` | Sole default Windows virtual display provider (`desktop/extensions/vdd_mit_win.h`, pinned commit `d2ad2d565a740b47db2f890fdd31b3e65e6952e7` in `desktop/extensions/VDD_MIT_PIN.txt`); provisioned separately by an administrator with protected ACLs and named-pipe DACL verification — never bundled in standard desktop installers |
| **libva (`libva.so.2`, `libva-drm.so.2`)** | https://github.com/intel/libva | Intel Corporation & libva Contributors | `MIT` | System-installed runtime shared library probed by `box/linux` on x86_64 NUC boxes for zero-copy VA-API DRM PRIME 2 decode; never statically linked |
| **hidapi (`hidapi.dll` / `libhidapi.dylib` / `libhidapi-hidraw` / `libhidapi-libusb`)** | https://github.com/libusb/hidapi | Alan Ott & libusb/hidapi Contributors | `GPL-3.0-only` / `BSD-3-Clause` | Optional system-installed runtime library dynamically loaded (`LoadLibraryA` / `dlopen`) by `box/linux` and `direct/` (Windows/macOS/Linux Direct-Plug 3DoF IMU) alongside Linux `/dev/hidraw*` for generic USB HID 3DoF IMU streaming; never statically linked |
| **xdg-desktop-portal** | https://github.com/flatpak/xdg-desktop-portal | Flatpak & xdg-desktop-portal Contributors | `LGPL-2.1-or-later` | System D-Bus ScreenCast portal (`org.freedesktop.portal.ScreenCast`) coordinated over session D-Bus by `direct/` for Linux single-window capture negotiation; never statically linked |
| **hostapd** | https://w1.fi/hostapd/ | Jouni Malinen | `BSD-3-Clause` | System-installed Linux 5 GHz SoftAP daemon configured and managed via `systemctl` by `hub/netmode` (`offline_ap` mode) |
| **dnsmasq** | https://thekelleys.org.uk/dnsmasq/doc.html | Simon Kelley | `GPL-2.0-only` / `GPL-3.0-only` | System-installed offline DHCP/DNS daemon configured and managed via `systemctl` by `hub/netmode` (`offline_ap` mode) |
| **Avahi (`avahi-daemon`)** | https://avahi.org/ | Lennart Poettering, Trent Lloyd & Avahi Contributors | `LGPL-2.1-or-later` | System-installed Linux mDNS/DNS-SD service advertiser (`_lumeworkspace._tcp`, `_airplay._tcp`) configured by `hub/netmode` (replaces GPL-incompatible `mDNSResponder`) |
| **iw** | https://wireless.wiki.kernel.org/en/users/documentation/iw | Johannes Berg & Linux Wireless Contributors | `ISC` | System-installed nl80211 CLI utility invoked by `hub/netmode` for Wi-Fi radio and 5 GHz / AP / P2P-GO capability probing |
| **Android AAudio (`libaaudio`)** | https://developer.android.com/ndk/guides/audio/aaudio/aaudio | The Android Open Source Project | `Apache-2.0` | Android NDK API 28+ system audio library dynamically linked by `box/audio/` on RK3566 Android boxes |
| **PipeWire (`libpipewire-0.3`)** | https://gitlab.freedesktop.org/pipewire/pipewire | Wim Taymans & PipeWire Contributors | `MIT` | Optional system runtime shared library dynamically loaded via `dlopen` by `box/audio/` (Linux audio) and `direct/` (Linux single-window ScreenCast `DMA-BUF` zero-copy capture); never statically linked |
| **ALSA (`libasound`)** | https://www.alsa-project.org/ | ALSA Project Contributors | `LGPL-2.1-or-later` | Optional system runtime shared library dynamically loaded via `dlopen` by `box/audio/` as Linux audio fallback; never statically linked |
| **MediaMTX** | https://github.com/bluenviron/mediamtx | Copyright (c) 2023-2026 Alessandro Ros & MediaMTX Contributors | `MIT` | Optional single-file RTSP/RTMP/SRT/WebRTC (WHIP/WHEP)/HLS/MPEG-TS gateway binary (pinned version `1.22.1` and SHA-256 in `box/stream/MEDIAMTX_PIN.txt`, fetched via `box/stream/fetch_mediamtx.sh`, never bundled in git or linked into core) spawned strictly as an isolated separate process by `box/stream/` |
| **FFmpeg** | https://ffmpeg.org/ | FFmpeg Developers | `LGPL-2.1-or-later` / `GPL-3.0-or-later` | Optional system-installed CLI utility invoked strictly via argv-only `posix_spawn` as an isolated separate subprocess by `box/stream/` for RTSP/RTMP/SRT/HLS/MPEG-TS/DLNA demux and HW-accelerated pull (`rkmpp`/`vaapi`/`mediacodec`); never statically linked into core binaries |
| **UPnP / DLNA DMR (`lume-dlna-dmr`)** | https://openconnectivity.org/ (spec); references https://github.com/xfangfang/Macast and https://github.com/hzeller/gmrender-resurrect | LumeWorkspace Contributors (clean-room C11) | `GPL-3.0-only` | Clean-room separate-process UPnP `MediaRenderer:1` / `AVTransport:1` / `RenderingControl:1` SSDP and SOAP receiver in `box/stream/` with strict XXE rejection and Contract 3 `auth_strength: "none"` fail-closed consent gate |
| **usbmuxd** | https://github.com/libimobiledevice/usbmuxd | Nikias Bassen, Hector Martin & libimobiledevice Contributors | `GPL-2.0-or-later` / `GPL-3.0-or-later` | Optional system-installed Linux USB multiplexing daemon probed non-destructively over `/var/run/usbmuxd` by `box/capture/offline/` for iPhone wired offline auto-discovery; never statically linked |
| **MiracleCast (`miracle-wifid`, `miracle-sinkctl`)** | https://github.com/albfan/miraclecast | David Herrmann, Alberto Fanjul & MiracleCast Contributors | `LGPL-2.1-or-later` | Optional system-installed Linux Wi-Fi Direct Miracast sink daemon coordinated strictly as an external process by the Tier 2 experimental `box/miracast/` adapter on NUC/RK3588 (gated behind `LUME_ENABLE_MIRACAST=OFF` by default); never statically linked |
| **moonlight-common-c** | https://github.com/moonlight-stream/moonlight-common-c | Copyright (c) 2015-2026 Cameron Gutman & Moonlight Contributors | `GPL-3.0-or-later` | Sunshine/Apollo streaming client library (RTSP, control stream, video/audio RTP with FEC), pinned commit `f007641bd148a0d2f3b611178f4f606facb9156b` with archive SHA-256 in `box/moonlight/MOONLIGHT_COMMON_C_PIN.txt`, together with its `enet` submodule (commit `dc2b340ad5014bdda041b331a118410569475e04`), its `nanors` submodule (commit `5438d0e7a3740edd3986b3d844a0988113bfa228`) and `libopus` `1.5.2` (rows below), fetched and verified by `box/moonlight/fetch_moonlight_common_c.sh`, never committed to git; statically linked only into the live build of the separate-process `box/moonlight/` adapter (`-DLUME_MOONLIGHT_COMMON_C_DIR`), never into core runtime crates/libraries |
| **ENet (cgutman fork)** | https://github.com/cgutman/enet | Copyright (c) 2002-2020 Lee Salzman | `MIT` | Reliable UDP control channel inside moonlight-common-c (its `enet` submodule, commit `dc2b340ad5014bdda041b331a118410569475e04`, archive SHA-256 pinned in `box/moonlight/MOONLIGHT_COMMON_C_PIN.txt`); linked only into the live `box/moonlight/` adapter |
| **nanors** | https://github.com/sleepybishop/nanors | Copyright (c) 2021 Joseph Calderon | `MIT` | Reed-Solomon FEC inside moonlight-common-c (its `nanors` submodule, commit `5438d0e7a3740edd3986b3d844a0988113bfa228`, archive SHA-256 pinned in `box/moonlight/MOONLIGHT_COMMON_C_PIN.txt`); linked only into the live `box/moonlight/` adapter |
| **Opus (`libopus`)** | https://opus-codec.org/ | Copyright (c) 2001-2023 Xiph.Org, Skype Limited, Octasic, Jean-Marc Valin, Timothy B. Terriberry, CSIRO, Gregory Maxwell, Mark Borgerding, Erik de Castro Lopo, Mozilla, Amazon | `BSD-3-Clause` | Decodes the Sunshine/Apollo Opus audio to 48 kHz PCM in the live `box/moonlight/` adapter (release `1.5.2`, SHA-256 from xiph.org pinned in `box/moonlight/MOONLIGHT_COMMON_C_PIN.txt`); linked only into that separate process |
| **FreeRDP (`xfreerdp`, `wlfreerdp`)** | https://github.com/FreeRDP/FreeRDP | FreeRDP Authors & Contributors | `Apache-2.0` | Optional Tier 2 experimental RDP client coordinated strictly as an external standalone process (`box/remote/manifests/freerdp-manifest.json`, gated behind `LUME_ENABLE_EXPERIMENTAL_REMOTE=OFF` / `LUME_ENABLE_FREERDP=OFF` by default); never statically linked |
| **libvncserver** | https://github.com/LibVNC/libvncserver | Johannes E. Schindelin, Karl Runge & LibVNC Contributors | `GPL-2.0-or-later` | Optional Tier 2 experimental RFB/VNC protocol worker coordinated strictly as an external separate process (`box/remote/manifests/vnc-manifest.json`, gated behind `LUME_ENABLE_EXPERIMENTAL_REMOTE=OFF` / `LUME_ENABLE_LIBVNCSERVER=OFF` by default); never statically linked into core binaries |
| **Deskflow (`deskflow-core`, `deskflow-client`)** | https://github.com/deskflow/deskflow | Deskflow Contributors, Synergy / Barrier Contributors & Chris Schoeneman | `GPL-2.0-only` | Optional Tier 2 experimental keyboard/mouse sharing peer coordinated strictly across an external standalone OS process boundary (`box/remote/manifests/deskflow-manifest.json`, gated behind `LUME_ENABLE_EXPERIMENTAL_REMOTE=OFF` / `LUME_ENABLE_DESKFLOW=OFF` by default); **never** statically or dynamically linked into any `GPL-3.0-only` binary due to `GPL-2.0-only` vs. `GPL-3.0-only` link incompatibility |
| **TinyUSB / `espressif/esp_tinyusb`** | https://github.com/hathach/tinyusb & https://github.com/espressif/esp-usb | Ha Thach & TinyUSB Contributors; Espressif Systems | `MIT AND Apache-2.0` | Composite USB HID + CDC-ACM device stack pulled via ESP-IDF component manager (`hw/esp-hid/firmware/main/idf_component.yml`) for the optional ESP32-S3 physical keyboard/mouse dongle firmware (`hw/esp-hid/firmware/`) |
| **`serde` & `serde_json`** | https://github.com/serde-rs/serde & https://github.com/serde-rs/json | Serde Contributors | `MIT OR Apache-2.0` | JSON serialization and deserialization across Rust box crates (`box/crates/*`, `box/linux/`, `box/Cargo.lock`) and headless runtime harnesses |
| **`ed25519-dalek` & `curve25519-dalek`** | https://github.com/dalek-cryptography/curve25519-dalek | Isis Agora Lovecruft, Henry de Valence & dalek Contributors | `BSD-3-Clause` | Ed25519 signature verification in `box/crates/runtime/` (`box/Cargo.lock`; transitive crates `sha2`, `digest`, `zeroize`, `subtle`, `ed25519`, `signature`, `fiat-crypto` are all `MIT`/`Apache-2.0`/`BSD-3-Clause`/`BSD-1-Clause`) |
| **`ash`** | https://github.com/ash-rs/ash | Maik Klein & ash Contributors | `MIT OR Apache-2.0` | Optional Vulkan FFI bindings (`native-vulkan` feature in `box/crates/render/` and `tools/virt/lavapipe-box/`; transitive `libloading` is `ISC`) |
| **`ryu`** | https://github.com/dtolnay/ryu | David Tolnay (ported from Ulf Adams's Ryu) | `Apache-2.0 OR BSL-1.0` | Deterministic decimal float formatting in `box/crates/scene/` (`box/Cargo.lock`) |

## Attribution, Modification & Hardware User-Freedom Notice (GPL-3.0)

- LumeWorkspace is an independent open-source project **based on CrossDesk (`GPL-3.0-only`) and MiniRTC (`LGPL-3.0-only`)**, not affiliated with or endorsed by official CrossDesk services (`crossdesk.cn`).
- The built-in Android AR Box AirPlay receiver (`box/airplay/`) statically links pinned **UxPlay** (`GPL-3.0-or-later`), **libplist** (`LGPL-2.1-or-later`), and **OpenSSL 3.5 LTS** (`Apache-2.0`, https://www.apache.org/licenses/LICENSE-2.0), all compatible with `GPL-3.0-only`; exact upstream commit SHAs are pinned in `box/airplay/build_android_arm64.sh` and full upstream license texts are preserved in the fetched upstream source trees.
- That static link includes UxPlay's bundled `lib/playfair` (`GPL-3.0`, files `playfair.c`, `omg_hax.c`, `hand_garble.c`, `sap_hash.c`, `modified_md5.c`): an independent implementation of the FairPlay pairing handshake that an AirPlay mirroring receiver has to answer. It is compiled into `liblumeairplay.so` in the default Android AR Box APK.
- The same static link includes three more directories of the pinned UxPlay tree: `lib/fairplay_v2` (`LGPL-2.1-or-later`, Copyright (C) 2026 Omar Roth; described upstream as clean-room FairPlay selector-2 receiver primitives), `lib/mdnsd` (`LGPL-2.1-or-later`, Copyright (C) 2026 kgbook and (C) 2011-2012 Juho Vähä-Herttua) and `lib/llhttp` (`MIT`, Copyright Fedor Indutny, 2018; notice text below).
- The Tier 2 optional experimental Miracast adapter (`box/miracast/`, `LUME_ENABLE_MIRACAST=OFF` by default, excluded from the default RK3566 APK) implements `[MS-MICE]` LAN discovery/session framing and Wi-Fi Display Table 6-1 `720p`/`1080p` capability profiles clean-room from public specifications, runs in a separate on-demand process, coordinates external system `MiracleCast` (`LGPL-2.1-or-later`) daemons only over process boundaries, and never links `MiracleCast` or Apple `APSL-2.0` `mDNSResponder`/`dns_sd`.
- The Sunshine/Moonlight adapter (`box/moonlight/`) runs strictly as an isolated on-demand process (`isolation: "separate_process"`). Its live build statically links pinned `moonlight-common-c` (`GPL-3.0-or-later`) with its `enet` (`MIT`) and `nanors` (`MIT`) submodules, `libopus` (`BSD-3-Clause`) and OpenSSL 3 (`Apache-2.0`), all compatible with `GPL-3.0-only`, only inside `box/moonlight/` and never inside core runtime crates or libraries; full upstream license texts are preserved in the fetched source trees.
- The Tier 2 optional experimental remote control plugin points (`box/remote/`, `LUME_ENABLE_EXPERIMENTAL_REMOTE=OFF` by default, excluded from the default RK3566 APK) coordinate external `FreeRDP` (`Apache-2.0`), `libvncserver`/RFB (`GPL-2.0-or-later`), and `Deskflow` (`GPL-2.0-only`) exclusively across standalone OS process boundaries; in particular, `GPL-2.0-only` `Deskflow` source or libraries are never statically or dynamically linked into `GPL-3.0-only` LumeWorkspace binaries.
- All direct and transitive Go modules (`hub/go.mod`, `desktop/hubbridge/go.mod`) and Rust crates (`box/Cargo.lock`, `tools/e2e/box-runtime/Cargo.lock`, `tools/virt/lavapipe-box/Cargo.lock`) are locked with cryptographic checksums, and `tools/verify_supply_chain.py` checks their exact checksums, licenses, upstream pins and this notice against the [reviewed offline allowlist](tools/license_allowlist.tsv) on every CI run. When updating a dependency or pin, verify the exact upstream release license and update the allowlist and affected notices together. `--online` adds advisory and Cargo metadata checks for manual release preflight; it is not needed for license reconciliation.
- All modifications made to upstream components in LumeWorkspace are published in full source form under `GPL-3.0-only` in accordance with Section 5 of the GNU GPLv3.
- In accordance with GNU GPLv3 Section 6 (Installation Information / anti-Tivoization), any dedicated Linux ARM64 AR box distributed with LumeWorkspace GPL-3.0 binaries MUST allow end users to rebuild, install, and run modified versions of those GPL-3.0 userland binaries without cryptographic lockdown.
- Complete license text is located in [LICENSE](./LICENSE).

## QR Code generator library (MIT)

Copyright (c) Project Nayuki. (MIT License)
https://www.nayuki.io/page/qr-code-generator-library

Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal in
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
the Software, and to permit persons to whom the Software is furnished to do so,
subject to the following conditions:
- The above copyright notice and this permission notice shall be included in
  all copies or substantial portions of the Software.
- The Software is provided "as is", without warranty of any kind, express or
  implied, including but not limited to the warranties of merchantability,
  fitness for a particular purpose and noninfringement. In no event shall the
  authors or copyright holders be liable for any claim, damages or other
  liability, whether in an action of contract, tort or otherwise, arising from,
  out of or in connection with the Software or the use or other dealings in the
  Software.

## llhttp (MIT)

Bundled in UxPlay as `lib/llhttp` and compiled into `liblumeairplay.so`.

This software is licensed under the MIT License.

Copyright Fedor Indutny, 2018.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to permit
persons to whom the Software is furnished to do so, subject to the
following conditions:

The above copyright notice and this permission notice shall be included
in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.
