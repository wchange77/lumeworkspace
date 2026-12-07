<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace v0.6.0 release notes

Hardware acceptance for this release is tracked in [`HIL_CHECKLIST.md`](./HIL_CHECKLIST.md). Until that checklist is signed off, treat v0.6.0 as a pre-release.

## Not enabled in this release

The protocol code and host tests for these are in the tree, but the product path is not wired. They are not offered to users and are not part of hardware acceptance. The first five refuse or say "not enabled" when called; the last three have no such message, and the row says what happens instead.

| Feature | What is missing |
| :--- | :--- |
| AirPlay video-URL handoff ("cast video" from an iOS app) | The receiver is always started with the URL channel off. Screen mirroring (video) is enabled. |
| DLNA casting | No discovery (SSDP) and no playback path behind the control endpoint. |
| Direct network streams (RTSP / SRT favorites) on the Android box | The box app saves stream addresses, but its package contains no stream receiver, so nothing plays them. |
| Miracast (`Win+K`) | No RTSP negotiation, consent or media path. `lume-miracast --serve` exits with code 3 and opens no listener. |
| Moonlight / Sunshine | No real pairing or stream in the default build. The adapter's manifest and self-test report it as not enabled, with no authentication. |
| Audio playback on the Android box | The v0.6.0 box APK does not open an audio output client yet (AirPlay mirroring is video-only on the box; audio playback is deferred to v0.7.0). |
| Display output on the Linux box | Hardware probing works; there is no real renderer backend yet, so nothing is shown. Captured HDMI / UVC frames have no consumer either. |
| Automatic display-layout restore on Windows | Nothing saves a snapshot before a session, so `lume-direct-win.exe --restore-displays` has nothing to restore. Recover a black screen with `Win+P` or the system display settings. |

## Fixes since v0.5.0

- **AirPlay**: a host on the LAN could start playback through another client's approved session, crash the receiver, drop someone else's mirroring, or complete PIN pairing without the PIN. All of these now fail before pairing.
- **Trust store**: a new checksummed backup copy, `trust.json.bak`, is used when `trust.json` is missing or unreadable (see "Upgrading" and "Rolling back" below). A hub that can never write its trust store now refuses to start instead of running without the ability to revoke.
- **Capture adapter**: keys held on the target machine are released as soon as the hub connection is lost, instead of repeating until an idle timeout.
- **Android screen source (scrcpy)**: an active tile showing a static screen is no longer shut down after 30 seconds.

## Upgrading from v0.5.0

- **Android (Box and Mobile Cast)**: the v0.5.0 packages were signed with a throwaway debug key, so v0.6.0 cannot be installed over them. Uninstall first, then install; on the Box this clears its pairing data and every device has to be paired again. From v0.6.0 on, packages are signed with one fixed release key and `adb install -r` works between releases.
- **Hub on Linux, macOS, Windows**: upgrade in place. `trust.json` keeps the v0.5.0 format. v0.6.0 adds `trust.json.bak`, a checksummed copy used only when `trust.json` is missing or unreadable.

## Rolling back to v0.5.0

1. Stop the hub.
2. Delete `trust.json.bak` next to `trust.json`.
3. Start the v0.5.0 hub. It reads the same `trust.json`.

Step 2 matters: v0.5.0 does not know about the backup file and will not update it. If you revoke a device under v0.5.0, later lose `trust.json`, and then start v0.6.0 again, a stale backup would bring that device back.

## Known limitations

- `trust.json` itself carries no checksum (v0.5.0 would refuse a file that had one). The hub trusts the file as written: a change that still parses as a valid store is accepted, whether it comes from corruption or from someone who can write to the hub's data directory, and that includes a device's revocation state and, for an entry without a `kind`, its key.
- AirPlay receiver: a host on the same LAN still cannot pair, mirror or get past the consent card, but it can get in the way. It can fill the receiver's 12-connection table with idle connections. By sending requests again and again it can keep every other device from starting a session, because a device that has not started one yet is replaced by another host's request (a session that is already running is not affected). With PIN pairing on, it can keep the single client slot for 60 seconds by asking for a PIN (the PIN shows on the glasses); it cannot renew that, and the gap before the next such hold doubles from one minute up to an hour. Each wrong PIN doubles the wait before any new device can pair (2 s up to one hour; restarting the receiver resets the count; devices that are already paired are not affected).
- On RK3566 stock firmware whose vendor launcher runs a key-forwarding accessibility service for virtual `Display #1`, an active app left open on `Display #1` (such as Android TV Settings) can intercept physical keypad events until closed.
- The Android emulator used in CI cannot run the Hub (the arm64 binary crashes under x86 instruction translation), so "the Hub starts on an Android box" is proven only on real hardware (checklist item R1).
- The adapter sandbox (`box/sandbox`) is used by two adapters and is off by default; the network-facing adapters do not use it. See its README.
- The TLA+ model check covers a bounded model with at most 3 slots; see `tools/tla/hub_slots/README.md`.
