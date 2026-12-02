# `rtc/` — Real-Time Media Transport & ARM64 Hardware Decode

Tracks upstream [MiniRTC](https://github.com/kunkundi/minirtc) (`LGPL-3.0-only`) and provides the `FrameIngress` (Contract 1, v0.1) boundary and ARM64 zero-copy hardware decode architecture for LumeWorkspace (`GPL-3.0-only`).

## Architecture & Contracts

- **Architecture Decision Record**: [ADR-001-rkmpp-zerocopy-pipeline.md](ADR-001-rkmpp-zerocopy-pipeline.md) — Isolated decode worker (`LumeNaluExportDecoder` -> `RKMPP`), zero-copy `DMA-BUF` Vulkan `VK_KHR_sampler_ycbcr_conversion`, bounded `<= 3` in-flight frame pool, and `<= 150 ms` flicker-free QoS/IDR recovery.
- **Frozen Interface Contracts**: [../docs/CONTRACTS.md](../docs/CONTRACTS.md)
- **Public C11/C++17 Header**: [include/lume_frame_ingress.h](include/lume_frame_ingress.h)

## Build & Run Tests

### Direct `clang` (with ASan + UBSan)

```sh
clang -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined -pthread \
    -Iinclude src/frame_pool.c tests/test_frame_pool.c -o build/test_frame_pool
./build/test_frame_pool
```

### CMake + CTest

```sh
cmake -S . -B build -DLUME_RTC_ENABLE_SANITIZERS=ON
cmake --build build
ctest --test-dir build --output-on-failure
```
