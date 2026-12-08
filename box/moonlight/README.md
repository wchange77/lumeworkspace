# LumeWorkspace Moonlight Adapter for Sunshine / Apollo (`box/moonlight/`)

Brings a PC's screen, sound and keyboard/mouse into the box: a separate-process C11 client for
[Sunshine](https://github.com/LizardByte/Sunshine) and [Apollo](https://github.com/ClassicOldSong/Apollo)
hosts (the GameStream protocol the official Moonlight clients speak). Contracts 3, 5 and 6.

## Architecture & Isolation Guarantees

- **Contract 6 process isolation**: runs only as its own OS process (`isolation: "separate_process"`,
  `activation: "on_demand"`, one session per process). Core build files (`box/Cargo.toml`,
  `box/crates/*/Cargo.toml`, `box/audio/CMakeLists.txt`, `rtc/CMakeLists.txt`, `hub/go.mod`) never link or
  reference `moonlight-common-c`.
- **Pinned upstream sources**: `moonlight-common-c` (`GPL-3.0-or-later`) with its `enet` and `nanors`
  submodules (`MIT`), and `libopus` 1.5.2 (`BSD-3-Clause`) are pinned by commit / release and SHA-256 in
  `MOONLIGHT_COMMON_C_PIN.txt` and fetched by `fetch_moonlight_common_c.sh`, which checks every archive member
  before unpacking. Nothing upstream is committed.
- **Pairing (GameStream, real)**: the 4-digit PIN the user types into the host's web UI keys AES-128 challenges;
  both sides then prove they hold their certificate's RSA key by signing a random secret, and the client confirms
  over HTTPS with its own certificate. The client identity (RSA-2048 key + self-signed certificate) lives in the
  state directory (`0700`, files `0600`, symlinks refused); the host's certificate is pinned by SHA-256 in the
  trust store next to it.
- **Fail-closed `auth_strength: "cryptographic"`**: every later request (`/serverinfo`, `/applist`, `/launch`)
  goes over HTTPS with the client certificate, and the TLS handshake is refused unless the host certificate
  hashes to the pinned fingerprint. An unpaired host, a changed host certificate or a changed client identity
  stops the session before anything is sent to the hub; only a verified host is announced as `"cryptographic"`.
- **Consent first**: the session asks the hub (`source.request`) and waits for the HUD's decision; nothing is
  launched on the PC before `allow`.
- **Video**: H.264 / H.265 decode units → parameter-set cache, IDR gating, bounded 1-GOP queue → D2
  `SOCK_SEQPACKET + memfd` (`rtc/include/lume_local_media_transport.h`) or `LAU1` TCP
  (`rtc/include/lume_au_receiver.h`); receiver key requests turn into IDR requests to the host.
- **Audio**: the host's Opus is decoded with libopus to 48 kHz stereo PCM, stamped with `CLOCK_MONOTONIC` PTS
  and sent as `LAF1` packets (32-byte little-endian header) to `box/audio` (Contract 5).
- **Input, focus and eviction (Contract 3)**: keyboard/mouse arrive from the hub only while the tile is focused;
  losing focus, `input.release_all`, `source.reset` and `source.evict` release every held key and button, and
  on eviction that release happens strictly before the stream stops. Session resources are reclaimed only after
  both the `BUS_EVICTED` and `RENDER_FRAMES_RELEASED` fences (`rtc/include/lume_tile_fence.h`).

## Usage

```bash
# Pair once. Prints {"event":"pair.pin","pin":"NNNN"}: type that PIN into Sunshine / Apollo (web UI → PIN),
# then {"event":"pair.done","host_id":...}. Exit 0 paired, 3 wrong PIN / certificate problem, 1 other failure.
lume-moonlight --pair --host 192.0.2.10 --state-dir STATE [--pin NNNN] [--name LumeBox] [--pin-wait-ms 120000]

# One live session (normally started by the box app, which answers the consent card on stdin).
# Video goes to D2 (--media-socket, Linux) or LAU1 TCP (--lau1 HOST:PORT); optional: --width --height --fps
# --bitrate-kbps --codec h264|h265 --app-id N | --app-title TEXT --consent-timeout-ms --heartbeat-interval-ms.
lume-moonlight --run --host 192.0.2.10 --host-id HOST_ID --state-dir STATE --tile-id 4 \
  --hub-socket BUS.sock --hub-keyfile HUB.key --media-socket D2.sock --audio-socket LAF1.sock

lume-moonlight --forget HOST_ID --state-dir STATE
lume-moonlight --self-test
lume-moonlight --manifest adapter-manifest.json
```

`--run` prints one JSON line per step (`consent.pending`, `streaming`, `stopped` with a reason) and exits
0 (evicted, `QUIT` on stdin, SIGINT / SIGTERM), 1 (host, hub or stream failure), 2 (usage, or a build that
cannot stream) or 3 (refused: unpaired, certificate mismatch, host busy with another app, consent denied or
timed out). It reads the consent decision as a Contract 3 `source.decision` line on stdin; the hub does not
forward decisions to adapters yet. It never stops an app the user is already running on the PC.

## Status (v0.7.0 ②)

Pairing, launch, streaming, audio, input and eviction are implemented and tested on the host against a local
GameStream host stand-in (real pairing cryptography, loopback only) and a fake hub, and the live adapter builds
for Android ARM64. **Not yet verified against a real Sunshine or Apollo PC**, and the box app does not start the
adapter or show its PIN yet (follow-up after v0.7.0 ①). Until a real PC is tested, treat streaming as untested.

## Build & Test

```bash
# Build without moonlight-common-c: pairing works, --run refuses, --manifest says "none".
cmake -S box/moonlight -B box/moonlight/build -DLUME_MOONLIGHT_ENABLE_SANITIZERS=ON
cmake --build box/moonlight/build && ctest --test-dir box/moonlight/build --output-on-failure

# Live build (streams; --manifest says "cryptographic"). Needs OpenSSL 3 headers.
bash box/moonlight/fetch_moonlight_common_c.sh --out TP
cmake -S box/moonlight -B box/moonlight/build-live -DLUME_MOONLIGHT_ENABLE_SANITIZERS=ON \
  -DLUME_MOONLIGHT_COMMON_C_DIR=TP/moonlight-common-c -DLUME_MOONLIGHT_OPUS_DIR=TP/opus
cmake --build box/moonlight/build-live && ctest --test-dir box/moonlight/build-live --output-on-failure
```

## Android ARM64 PIE Cross-Build

```bash
bash box/moonlight/build_android_arm64.sh --ndk ANDROID_NDK --work WORK --third-party TP \
  --out WORK/liblumemoonlight.so
```

Builds OpenSSL 3.5.10 (libssl + libcrypto, the commit `box/airplay` pins) and then this CMake project with the
NDK toolchain (API 28, NDK r26d = 26.3.11579264 as in the release pipeline), and checks the result: AArch64 PIE for
`/system/bin/linker64`, 16 KiB-aligned segments, no libraries besides libc, libm and libdl. Without
`--third-party` it builds the pair-only binary.
