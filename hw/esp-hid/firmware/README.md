# ESP32-S3 Composite TinyUSB HID + CDC-ACM Firmware (`hw/esp-hid/firmware`)

Complete ESP-IDF v5.5 project for LumeWorkspace physical ESP32-S3 HID dongles. It links directly against the host-verified C11 protocol core (`../src/lume_ehid_frame.c` and `../src/lume_ehid_hid.c`) so wire framing, checksum validation, report layouts, and `RELEASE_ALL` watchdog safety are identical between unit tests, the POSIX PTY simulator, and flashed hardware.

## USB Composite Layout (Single USB-C Cable)

| Interface | Class | Description |
| :--- | :--- | :--- |
| `0` | USB HID (Boot Keyboard) | 8-byte standard keyboard input report (`[mod, 0, k0..k5]`, no Report ID) + LED output report |
| `1` | USB HID (Pointer + Consumer) | Report ID `2`: Relative Mouse (`[btn, dx, dy, wheel]`, 4 bytes)<br>Report ID `3`: 15-bit Absolute Pointer (`[btn, x_lo, x_hi, y_lo, y_hi]`, `0..32767`, 5 bytes)<br>Report ID `4`: Consumer Control (`[usage_lo, usage_hi]`, `0..0x03FF`, 2 bytes) |
| `2` + `3` | USB CDC-ACM (`0`) | Binary `0x57 0xAB` `lume-esp-hid-v1` control channel (`/dev/ttyACM0` on Linux, `/dev/cu.usbmodem*` on macOS, `COMx` on Windows) |

### Driverless OS Support
- **Windows 10/11, Linux, macOS**: USB HID Keyboard + Pointer + Consumer interfaces and USB CDC-ACM use inbox OS class drivers (`hidusb`/`usbser`, `usbhid`/`cdc_acm`, `IOUSBHostHIDDevice`/`AppleUSBCDC`) with zero custom kernel drivers or `.inf` installation required.
- **USB VID/PID**: Configured via Kconfig (`CONFIG_LUME_USB_VID`, `CONFIG_LUME_USB_PID`), defaulting to Espressif open-source development IDs (`0x303A` / `0x4004`). No proprietary IDs are shipped.

## Safety & Re-flashing Features
- **Disconnect and watchdog** poll every 20 ms, or every 4 ms while USB is mounted and neutral reports are pending. CDC requires DTR. DTR close, USB detach, and input endpoint failure drop the old serial session. A 1 s timeout covers serial links without DTR. Resume with an empty `RELEASE_ALL` before sending new input.
- **Driverless 1200-bps Bootloader Touch**: Enabled by default (`CONFIG_LUME_BOOTLOADER_1200BPS_TOUCH=y`). A DTR falling edge while CDC-ACM line coding is set to `1200` baud releases all HID inputs, deinitializes CDC-ACM and TinyUSB, returns the internal USB PHY to USB Serial/JTAG (`303a:1001`), sets `RTC_CNTL_FORCE_DOWNLOAD_BOOT`, and resets into the ESP32-S3 ROM download bootloader for buttonless updates.

## Build & Flash (ESP-IDF v5.5+)

```bash
# 1. Activate ESP-IDF v5.5+
. "$IDF_PATH/export.sh"

# 2. Configure target and build (out-of-tree under build/ covered by .gitignore)
idf.py -C hw/esp-hid/firmware -B build/esp32s3 set-target esp32s3
idf.py -C hw/esp-hid/firmware -B build/esp32s3 build

# 3. Put the board into ROM download mode (first flash: hold BOOT, tap RST, release BOOT;
#    subsequent flashes: trigger 1200-bps DTR falling-edge touch on CDC-ACM) and flash:
idf.py -C hw/esp-hid/firmware -B build/esp32s3 -p /dev/ttyACM0 flash
```

### Connecting the control and target sides

With CDC enabled, the USB peer both sends serial frames and receives HID reports. For a separate iPhone or iPad, set `CONFIG_LUME_USE_USB_CDC=n` and select UART pins for the board. Connect a host-side 3.3 V USB–UART adapter using TX → RX, RX → TX, and common ground. Connect the board’s native USB OTG port to the target in USB host mode. `/dev/ttyACM0` in the flash example is the ROM port and may change after reboot. Open the control port at 115200 in raw mode with echo disabled.

For a board with pairing data, use `idf.py app-flash` with the same project, build directory, and ROM port only after matching the installed partition layout to the build’s `flasher_args.json`. The prototype’s `0x20000` app offset applies when that layout is present.

### Configuration Options (`idf.py menuconfig` → `LumeWorkspace ESP-HID Firmware`)
- `CONFIG_LUME_USB_VID` (default `0x303A`) / `CONFIG_LUME_USB_PID` (default `0x4004`)
- `CONFIG_LUME_USE_USB_CDC` (default `y`): disable to carry binary `0x57 0xAB` frames over a hardware UART instead of USB CDC-ACM0.
- `CONFIG_LUME_BOOTLOADER_1200BPS_TOUCH` (default `y`): enable/disable 1200-bps DTR falling-edge ROM bootloader reboot.
- `CONFIG_LUME_UART_NUM` (default `1`): hardware UART peripheral index used when `CONFIG_LUME_USE_USB_CDC=n` (compile-time error if it collides with the active ESP-IDF UART console).
- `CONFIG_LUME_UART_TX_GPIO` / `CONFIG_LUME_UART_RX_GPIO` (default `-1` = `UART_PIN_NO_CHANGE`): optional custom UART pin routing when `CONFIG_LUME_USE_USB_CDC=n`.

## Host Bringup Without Hardware

For host-side verification without physical ESP32-S3 hardware, build and run the POSIX PTY simulator from `hw/esp-hid/`:

```bash
cmake -S hw/esp-hid -B build/host -DCMAKE_C_STANDARD=11
cmake --build build/host
ctest --test-dir build/host --output-on-failure
./build/host/lume-ehid-sim --pty
# Prints a slave PTY path compatible with: lumehub -hid-serial <pty-path>
```
