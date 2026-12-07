<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace v0.7.0 ③ 交接

## 当前状态  2026-12-07 · ubuntu · codex

- 此分支 `feat/v070-scrcpy-tls` 从 `14e7f7b` 切出。`v0.6.0` 的发版与 HIL 交接仍以集成分支为准。
- Hub 用既有的 TLS 1.3 公钥 pin 和独立 `scrcpy` 设备身份，认证通过后才起 C 适配器。每次会话要独立同意，ADB serial 无法记忆放行。启动命令和协议见 [scrcpy README](../box/scrcpy/README.md) 和 [Hub 源协议](../hub/SOURCE_PROTOCOL.md)。
- Android 原生 staging 已包含 `liblumescrcpy.so`。Gradle 将 `SCRCPY_SERVER_PIN.txt` 放进 APK assets。发版任务校验两个条目与 pin 内容，并拦截 JAR。
- ASan/UBSan CTest、Hub 全量 Go 测试、相关 Go race 测试、原生 TLS 回环、Android ARM64 PIE 与 16 KB 对齐、TLA+ 指纹和公开卫生审计均通过。回环确认清零报告先于 UHID 销毁。命令见 `docs/log.tsv`。

## 下一步

- 等 `v0.6.0` 发版后，在舰桥协作室用作业环境中的 `KIT_HUB` 开卡。该改动涉及 TLS，安排两家独立只读审查，核对审过的提交后再按用户要求 squash 合入。
- 发版流水线核对完整 APK 的条目和 pin。部署前用真机核验启动、配对与投屏。旧 Hub 无法读取含 scrcpy 设备的信任库，审查时一并确认回退方案。

## 待你决定

- 暂无。

## 卡点

- Ubuntu 本机未找到 Gradle 8.7+，验证止于 native staging。本轮没有操作 RK3566 或 NUC。
