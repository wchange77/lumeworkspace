# `hw/esp-hid` — Physical USB/BLE HID Protocol & Contract 3 Bridge

Sanitized, hardware-independent C11 protocol core and host translator for ESP32-S3 physical HID dongles in LumeWorkspace.

## Wire Frame Format

```text
0x57 0xAB | addr(0x00) | cmd | len(0..255) | payload[len] | sum8(bytes[0..5+len-1])
```

- **Interface 0 (Boot Keyboard)**: 8-byte standard HID keyboard report (`[modifiers, 0, key0..key5]`, report ID `0`).
- **Interface 1 (Composite Pointer/Consumer)**:
  - Report ID `2`: Relative mouse (`[buttons, dx, dy, wheel]`, signed deltas clamped to `[-127, 127]`).
  - Report ID `3`: 15-bit absolute pointer (`[buttons, x_lo, x_hi, y_lo, y_hi]`, range `0..32767`).
  - Report ID `4`: Consumer control (`[usage_lo, usage_hi]`, range `0..0x3FF`).

## Contract 3 (`input.event`) Integration

`lume_ehid_bridge` translates Contract 3 `input.event` messages (`pointer_abs`, `pointer_rel`, `mouse_btn`, `wheel`, `key`) into wire frames while tracking active keyboard modifiers, 6-key rollover state, and mouse buttons. On tile focus loss or link drop, `lume_ehid_bridge_focus_lost()` emits `LUME_EHID_CMD_RELEASE_ALL` (`0x11`) so no stuck keys or buttons remain on the target device.

The Hub sends `RELEASE_ALL` first on reconnect and sends an empty `HEARTBEAT` (`0x25`) every 250 ms, including while idle or holding a key. The dongle echoes heartbeats. Once the dongle has received valid input or a heartbeat, 1 s without either triggers one neutral release. It retries any neutral reports not accepted by USB and does not queue input for replay while the release is pending.

## Build & Verify (Host C11 + Sanitizers)

```bash
cmake -S hw/esp-hid -B hw/esp-hid/build -DCMAKE_C_STANDARD=11
cmake --build hw/esp-hid/build
ctest --test-dir hw/esp-hid/build --output-on-failure
```

## Notes

- Zero external dependencies; strict C11 (`-Wall -Wextra -Werror -Wpedantic`).
- Includes `lume-ehid-sim` (`tools/lume_ehid_sim.c`), a POSIX PTY dongle simulator (`--self-test` runs in CTest; `--pty` exposes a virtual serial device for end-to-end `lumehub` testing without physical hardware).
- Includes a sanitized ESP-IDF + TinyUSB reference entrypoint in `firmware/esp32s3_hid_main.c` using Kconfig USB VID/PID macros.
