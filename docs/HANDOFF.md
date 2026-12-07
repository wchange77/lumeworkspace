<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-07 18:28 · 机器: win-laptop · agent: codex
- v0.7.0 ④ 软件改动基于 `14e7f7b`，在 `feat/v070-esp-hid-hardening`。固件和模拟器共用流式解码，坏帧和越界报告不会触发 HID 输入。
- Contract 3 桥接检查瓦片归属。释放帧成功生成后清空宿主状态。断线或 HID 提交失败时清半帧、重试中性报告，恢复输入前需一帧新的 `RELEASE_ALL`。
- win-laptop WSL2 用 GCC 15.2.0 跑 ASan/UBSan，CTest 2/2 通过，PTY 重连重复 20 次通过。原生 MSVC/ASan CTest 通过。公开卫生、合同与供应链检查通过，工具单测 93/93。
- 单板验收步骤在 [ESP32-S3 清单](../hw/esp-hid/HIL_CHECKLIST.md)。参考固件使用 TinyUSB，BLE 配对和报告传输留待单独验证。

## 下一步
1. 硬件到位时用 ESP-IDF 5.5+ 构建固件，按单板清单记录刷机、键鼠、失焦/驱逐和断线恢复结果。

## 待你决定
- 无。

## 卡点
- 本轮验证到 C11 和 POSIX 虚拟串口。ESP-IDF 目标构建、实体 USB 和 iOS/iPadOS 验收待做。
