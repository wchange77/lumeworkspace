# `hw/` — Physical Hardware HID Bridges

Open-source protocol library, Contract 3 (`TileControlBus` `input.event`) host bridge, and firmware integration specs for ESP32-S3 USB/BLE physical HID keyboard and mouse emulation.

Physical HID allows LumeWorkspace to drive iOS/iPadOS and locked mobile devices cleanly from the spatial workspace without jailbreaking or OS software input injection.

## Submodules

- [`hw/esp-hid/`](./esp-hid/README.md): Hardware-independent C11 wire framing, USB/BLE HID report mapper, Contract 3 `input.event` host translator, and ASan/UBSan test suite.
