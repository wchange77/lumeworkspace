# `rtc/` — Real-Time Media Transport & ARM64 Hardware Decode

Tracks upstream [MiniRTC](https://github.com/kunkundi/minirtc) (`LGPL-3.0-only`) and adds:
- Linux ARM64 hardware decode (`RKMPP`) exporting `DMA-BUF` handles via `FrameIngress` ([../docs/CONTRACTS.md](../docs/CONTRACTS.md)).
- C/Rust FFI bridge for zero-copy integration into `box/crates/render`.
