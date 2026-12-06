<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-06 · 机器: mac · agent: agy (baseline)
- `integration/wave3-4-pre-hil`（`c605d0a`）已合入全部 19 个加固与稳定性 PR：
  - 第 1–2 轮（10 PR）：`#109`、`#116`、`#110`、`#112`、`#113`、`#117`、`#114`、`#108`、`#111`（舰桥跨家审 `5c70b1d`）、`#115`（双模型 Neon × Carbon 互审 `bcbebd9`），并完成 `Release Packages` `v0.6.0` dry-run（`47489591202`，10/10 全绿，197.8 MB）与第 1–2 轮清理（`#35` 英文 Comment、`archive/rk3566-bringup-v0.2.0`、`kit-trash` 5 目录）。
  - 第 3 轮（6 主轨 + 3 稳定性热修，全部无工作流改动，合入前逐个通过双模型互审或独立复核）：
    - `#120`（`64013ad`，Neon×Carbon 批准）：离线供应链校验器 `tools/verify_supply_chain.py` + `THIRD_PARTY_NOTICES.md` 对齐 + 全仓 GPL-3.0-only 许可与 CVE 审计。
    - `#124`（`9cf362c`，verifier 通过）：Android 15/16 全量 16 KB ELF/APK 页对齐校验器与 `box/android` SDK 35 升级。
    - `#122`（`f41c7d3`，Neon×Carbon 批准）：免 root C11 适配器沙箱 `box/sandbox`（Landlock ABI v1–v4 + Seccomp-BPF 22 系统调用 + W^X）并接入 `capture`/`remote`。
    - `#125`（`db293e8`，verifier 通过）：12 进程 rootless netns 真实协议适配 E2E 套件 `tools/e2e_real`（真实 MediaMTX v1.22.1/FFmpeg）及 5 处联调根因修复。
    - `#121`（`8b22a48`，verifier 通过）：Windows 显示拓扑原子日志恢复、滞留窗口救援与只读 `--doctor` 诊断。
    - `#123`（`40d3363`）+ `#127`（`868b3d3`，双模型批准）+ `#129`（`c605d0a`，verifier 通过）：`hub/internal/persist` 断电安全原子落盘与 `tempLifecycleMu` 竞态修复、`trust.json` 自愈/防降级、v0.4/v0.5 兼容（26/26 TLA+ 零漂移）及 v0.1 顶出测试 Phase-2 等待修复。
    - `#128`（`7d69202`，verifier 通过）：根治 Android 12（API 32）`emu_scrcpy_gate.sh` 息屏 `ColorFade BLAST` 黑屏竞态、冷启动 `FallbackHome` 竞态与尾帧截断。
- 第 3 轮 ubuntu 3 个临时目录（`android-16kb`、`e2e-real`、`sandbox-test`）已由用户确认经 `kit-trash`（`lumeworkspace-round3-scratch-20261206`）移入待删区，可复用环境完好；`Desktop Packages` 4/4 OS 全绿（`47583323542`）；`#107`（→ `main`）保持草稿，`main`（`8daffde`）未动。

## 下一步
1. RK3566 真机恢复 ADB 后，按 `docs/HIL_CHECKLIST.md` 一次性跑完真机 HIL 并填报签核。
2. 真机 HIL 签核后重跑 `v0.6.0` 打包验证、解除 `#107` 合并冻结合入 `main`，按 `docs/BRINGUP_GUIDE.md` 发布 `v0.6.0`。

## 待你决定
- 可选：是否在真机 HIL 前再跑一次包含第 3 轮改动的 `Release Packages` `v0.6.0` dry-run；其余主机、虚拟硬件、跨模型审阅与临时目录清理均已收口。

## 卡点
- 真机 RK3566 盒子当前无法开启 ADB，真机 HIL（`docs/HIL_CHECKLIST.md`）暂无法执行。
