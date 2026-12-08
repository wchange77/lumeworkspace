<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Physical HID wire protocol and Contract 3 bridge

The C11 library translates Contract 3 events to serial frames and maps validated frames to HID reports. The ESP32-S3 firmware and the PTY simulator share the decoder, command validation, and release state machine.

## Wire and HID boundaries

```text
57 AB | addr (00) | cmd | payload length (0..255) | payload | sum8 of all preceding bytes
```

Complete frames with a bad address or checksum are discarded through their declared end. Their payload cannot be interpreted as another frame. A partial frame expires after 1 s without a byte or when the serial session resets. Valid frames may be split across reads or sent back to back. Invalid command values receive a NAK. STATUS_REQ, HEARTBEAT, and RELEASE_ALL have empty payloads. ECHO_REQ accepts up to 64 bytes.

| Report | USB interface and ID | Payload |
| --- | --- | --- |
| Boot keyboard | Interface 0, no ID | `[modifiers, 0, key0..key5]`. Usages `E0`–`E7` are bits 0–7 of the modifier byte. The six key slots contain distinct ordinary usages or zero. |
| Relative mouse | Interface 1, ID 2 | `[buttons, dx, dy, wheel]`. Three button bits and signed deltas from −127 to 127. |
| Absolute pointer | Interface 1, ID 3 | `[buttons, x_lo, x_hi, y_lo, y_hi]`. Coordinates from 0 to 32767. Legacy ABS4K accepts 0 to 4095 and scales to the same range. |
| Consumer control | Interface 1, ID 4 | `[usage_lo, usage_hi]`. Usages from 0 to `0x03FF`. |

The keyboard payload also fits a BLE HID report characteristic declared for that layout. The wire keyboard selector `1` and USB boot interface ID `0` serve different purposes. The reference firmware provides TinyUSB HID with CDC or UART input. BLE pairing and report delivery need a BLE transport and device testing.

## Contract 3 input and release

- Pass validated `input.event` fields to `lume_ehid_bridge_translate()`. It supports `pointer_abs` (normalized 0 to 1), `pointer_rel`, `mouse_btn`, `wheel`, and `key`. Relative deltas and wheel use −127 to 127 before rounding. Invalid values and a seventh ordinary key are rejected without changing host state.
- For iOS/iPadOS pointer control, start with `pointer_rel`. Clicks follow the last motion report type. Switching report types releases buttons on the previous report before sending the new one. A wheel-only report during an absolute drag leaves the absolute buttons held.
- For `input.release_all`, call `lume_ehid_bridge_release_all()` with the target tile ID or `0` for the bound tile. Send the returned `0x11` before focus leaves, before eviction, and before forwarding input from another tile. `lume_ehid_bridge_focus_lost()` sends the same release for the bound tile. A failed encoding returns a zero output length.
- On serial reopen, send `RELEASE_ALL` first, then heartbeat every 250 ms even while idle or holding a key. A 1 s timeout, CDC close, USB detach, or HID delivery failure invalidates the old session and its partial frame. A three-wire UART link detects a missing host via that timeout. The dongle retries neutral reports and rejects live input with NAK `5` until a fresh release arrives and the pending reports have drained. A heartbeat alone cannot rearm input.

## Build and test without hardware

```bash
cmake -S hw/esp-hid -B "$BUILD" -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
cmake --build "$BUILD"
ctest --test-dir "$BUILD" --output-on-failure
```

Set `BUILD` to a data-disk directory. CTest runs the portable C11 loopback and, on POSIX, a real PTY close/reopen regression. On Windows with MSVC, configure with `/fsanitize=address` in a `RelWithDebInfo` build instead of GCC/Clang flags. To exercise an existing host with a virtual serial port, run `$BUILD/lume-ehid-sim --pty` on POSIX.

For flashing and target checks, see the [single-board HIL checklist](./HIL_CHECKLIST.md) and [ESP-IDF firmware guide](./firmware/README.md).
