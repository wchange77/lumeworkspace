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
    address that asked for it, and for 120 s. Wrong PINs are tracked per source address (2 s, 4 s, ... up to
    one hour, 16-peer table) plus a small global ceiling (8 s max) so one bad host cannot lock out legitimate
    new devices for an hour while rotating addresses still cannot brute-force the 4-digit PIN. A valid PIN
    clears only the caller's own address and the global short back-off (never another peer's lockout);
    requests that never had a PIN to be checked against are not counted. The counts live in memory: restarting
    the receiver resets them.
  - One client slot (without `nohold`, i.e. with consent on): a connection that has reached `SETUP` can be
    replaced only from its own address; everybody else is answered 409. `REJECT` on stdin closes the
    refused client's connections, which frees the slot. A second first `SETUP` on one connection is refused
    while the first one's streams exist (after a `TEARDOWN` of the whole session it starts a new session).
  - Pairing hold & remembered-phone verify handoff (PIN mode only): the address a PIN was shown to keeps the
    slot for 60 s from that moment so another host cannot evict a user typing the PIN. There is one hold for
    the whole receiver; nothing restarts, extends or moves a running hold, and only the address owning the
    active hold can mark it paired and reset its failure counter. After an unpaired hold, a 60 s doubling
    cool-down applies (up to one hour). For remembered phones (and newly paired clients entering `/pair-verify`),
    step 1 with a registered Ed25519 key starts a non-renewable 5 s verify hold (backed by a 15 s..600 s
    cool-down if step 2 fails or drops), and a cryptographically verified step 2 grants a bounded 30 s grace
    window until `SETUP` so bystander `OPTIONS` traffic cannot displace the client mid-handshake.
  - A client that does not read its replies is disconnected when a reply has waited 1 s. The server has
    one thread and sends with a blocking `send()`: it used to wait there, answering nobody else, for as
    long as that client stayed connected.
  - Known limits:
    - When PIN pairing is off (open mode), a client that has not reached `SETUP` has no verify/pairing hold
      and can still be displaced by another host's first request before `SETUP`; in PIN mode, a remembered
      phone is protected from registered `/pair-verify` step 1 onward (subject to the 5 s step-1 hold and
      15 s..600 s abuse cool-down if a spoofed step 1 fails step 2).
    - PIN back-off keeps up to 16 distinct peer addresses in memory (oldest/expired entries evicted on
      overflow) and resets when the receiver restarts.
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
