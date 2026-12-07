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
- Decodes RAOP audio (PCM, ALAC, AAC through the platform decoder) to 48 kHz stereo and, only once the client is admitted, sends it as `LAF1` packets to the socket given by `--audio-socket` (or `AUDIO_SOCK` on stdin). The Android app listens there with `box/audio` and plays it through AAudio ([`box/android`](../android/README.md)).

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
Six cases wait for the receiver's PIN and pairing-hold timers (one to four minutes each) and run only when
named: `slow_pin_backoff_keeps_doubling`, `slow_pin_expires`, `slow_pairing_hold_ends`,
`slow_pairing_hold_not_renewable`, `slow_pairing_hold_cooldown_doubles`, `slow_pairing_resets_hold_cooldown`.

## Upstream Patches (`patches/`)
Applied in order to the pinned UxPlay checkout by both build scripts.
- `0001`: `SETUP` in PIN mode requires a finished pair-verify of the key registered by pair-setup-pin.
- `0002`: requests that arrive before pairing can no longer abort the process (session-ID assert, unfinished
  431 response, request line without a protocol, SRP steps out of order, small-order X25519 key, IPv6 zone
  assert, `/info` during start-up); with the video-URL channel off every HTTP/1.1 request is refused and
  nothing reaches the HLS handler; the application hears about a connection only once it is an identified
  client. The RAOP server keeps running after a transient `accept()` error, and after a fatal one the process
  exits (status 7) instead of staying up without a server.
  - PIN: a PIN works once, only after `/pair-pin-start` (refused when PIN pairing is off), only from the
    address that asked for it, and for 120 s. Each wrong PIN doubles the wait before the next attempt (2 s,
    4 s, ... up to one hour); requests that never had a PIN to be checked against are not counted. The
    count lives in memory: restarting the receiver resets it.
  - One client slot (without `nohold`, i.e. with consent on): a connection that has reached `SETUP` can be
    replaced only from its own address; everybody else is answered 409. `REJECT` on stdin closes the
    refused client's connections, which frees the slot. A second first `SETUP` on one connection is refused
    while the first one's streams exist (after a `TEARDOWN` of the whole session it starts a new session).
  - Pairing hold (PIN mode only): the address a PIN was shown to also keeps the slot, for 60 s from that
    moment, so that a client whose user is typing the PIN is not thrown out by another host. There is one
    hold for the whole receiver. Nothing restarts, extends or moves a running hold: not a new connection,
    not another `/pair-pin-start`, from any address. After a hold that ended without a pairing nobody gets
    a hold for a cool-down: 60 s, twice as long after each further such hold, up to one hour; a correct
    PIN ends the counting. During a cool-down pairing still works, the client is just not protected from
    being replaced. So hosts that cannot pair, however many addresses they use, keep the slot for 60 s at a
    time, with growing gaps (in the long run 60 s per hour). That bounds the hold only: see the first known
    limit for what a host can do without one.
  - A client that does not read its replies is disconnected when a reply has waited 1 s. The server has
    one thread and sends with a blocking `send()`: it used to wait there, answering nobody else, for as
    long as that client stayed connected.
  - Known limits:
    - A client that has not reached `SETUP` and has no hold is replaced by the first request of any other
      host. That is a remembered phone (it needs no PIN, so it never has a hold), every client when PIN
      pairing is off, and a pairing client during a cool-down. A host that keeps sending requests therefore
      keeps everybody else from starting a session for as long as it goes on: in a test on a host build a
      remembered phone reached `SETUP` in 20 of 20 attempts alone, and in 0 of 20 while another host
      repeated `OPTIONS`. A session that has started is not affected. The same was true before the hold
      existed; protecting a client from the moment its pair-verify shows a registered key is the planned
      replacement.
    - The PIN back-off is one count for the whole receiver: wrong PINs from one host delay PIN pairing for
      every new device, and about one wrong PIN per hour keeps it at the one-hour ceiling (remembered
      phones need no PIN and are not affected). Accepted for v0.6.0; a count per address with a small
      global ceiling is the planned replacement.
    - The PIN belongs to the exact source address of `/pair-pin-start`. Whether a real iPhone always sends
      `/pair-setup-pin` from that same address (IPv4 or IPv6, or another of its IPv6 addresses) has not
      been verified: if PIN pairing fails with 470 right after the PIN is shown, look here first.
    - The hold (60 s) is shorter than the PIN's life (120 s): a client that enters the PIN in the second
      minute can still pair, but another host's request can replace it meanwhile.
    - Twelve connections fill the connection table (a connection that was answered 409 stays open and
      counts), and then nobody else can connect until one of them closes or has been idle for 60 s.
    - `REJECT` is not tied to a particular client: one that arrives late closes whoever holds the slot at
      that moment (the Android app restarts the receiver after `REJECT` anyway).
    - The 1 s send time-out bounds each wait, not their sum: a host that connects again and again and
      never reads can still make the server wait about 1 s per connection.

## Android ARM64 PIE Build
```bash
bash box/airplay/build_android_arm64.sh --ndk "$ANDROID_NDK_HOME" --out box/airplay/build-android-arm64/liblumeairplay.so
```
