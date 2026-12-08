<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-08 13:03 · 机器: mac · agent: agy
- **冻结基线未动**：`main`（`8daffde`）、Draft PR `#107`、`v0.6.0` tag 与外部 PR `#35` 保持冻结。
- **全线 15/15 条 PR 满额跨家终审通过并全部合入 `integration/wave3-4-pre-hil`**（证据归档于 `reports/reviews/2026-12-08-wave3-4-pr149-163-r4/`）：
  - **v0.6.0（3/3）**：`#163`（`2caeabd0`）、`#149`（`f81ff1e1`）、`#150`（`d7e1f51f`）
  - **v0.6.1（6/6）**：`#156`（`0ce71c21`）、`#154`（`b3195854`）、`#153`（`4076e233`）、`#151`（`9e2da1d7`，已合解 `MainActivity.kt` 覆盖层与焦点隔离）、`#152`（`df6b3e87`）、`#155`（`d1be54c7`）
  - **v0.7.0（4/4）**：`#157`（`f83b5647`）、`#158`（`6e40e0cd`）、`#159`（`7a898fb9`，已合解 `stage_native.sh`）、`#160`（`f5d4aa27`）
  - **v0.8.0（2/2）**：`#161`（`356f3fec`）、`#162`（`33eb00aa`，已合解 `test_real_adapters_e2e.py`）
- **集成兼容修补已通过全线本地校验**：补齐 `box/audio` 与 `box/scrcpy` Android 构建 `--target` 支持（兼容 `#155` `--emulator-x86_64`），同步 `tools/license_allowlist.tsv` 纳入 `#158` `ENet`/`nanors`/`Opus` 与更新后的 `MOONLIGHT_COMMON_C_PIN.txt` 指纹；`hub/` `go test -race`、94 项工具/桌面脚本单测、19 项 HIL 单测、6 项实适配器单测、`verify_contracts.py` 与 `audit-public.sh` 全部通过。

## 下一步
1. 在 ubuntu 编译合体版 RK3566 ARM64 APK（含 AirPlay + Android 音频 + scrcpy + 3DoF + 手动配对码），`adb install -r` 覆盖装到 RK3566（`PBC0225B14000091`）并跑 `board_smoke.sh` 实机验收。
2. 备齐 Mac / Windows 桌面端产物，开展 RK3566 + Mac + Windows + iPhone/iPad 实机投屏联调。
3. 真机签核完成后，在 ubuntu 经 `orca-review` 闸门合入 `main` 并按序打 tag；随后续小 PR 补 `#158` App UI 接线及第 4 轮记下的非阻塞 `[小]` 项。

## 待你决定
- 暂无。

## 卡点
- 真机签核待执行：RK3566 合体 APK 实机投屏与 `board_smoke.sh`、Mac/Windows 桌面端实机投屏、无线 ADB 1080p scrcpy 实测、ESP32-S3 复刷及 RK3588/NUC KMS 实测。
