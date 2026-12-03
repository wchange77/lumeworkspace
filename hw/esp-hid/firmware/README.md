# ESP32-S3 Bringup Firmware Skeleton (`hw/esp-hid/firmware`)

`esp32s3_hid_main.c` demonstrates how to wire the host-verified C11 protocol core (`../src/lume_ehid_frame.c` and `../src/lume_ehid_hid.c`) to ESP-IDF UART0 and TinyUSB HID interfaces on an ESP32-S3 board.

## Notes
- Configure `CONFIG_LUME_USB_VID` and `CONFIG_LUME_USB_PID` in your ESP-IDF `sdkconfig` (defaults to Espressif open-source dev IDs; zero proprietary VID/PIDs are shipped).
- If integrating into a separate ESP-IDF component, include `esp_timer` in its dependencies for the monotonic host watchdog.
- For host-side bringup without physical hardware, run the POSIX PTY simulator instead:

```bash
./build/lume-ehid-sim --pty
# Prints a slave PTY path (e.g., /dev/pts/3 or /dev/ttys004) compatible with:
# lumehub -hid-serial <pty-path>
```
