<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-05 · 机器: mac · agent: agy (baseline)
- 基线分支 `integration/wave3-4-pre-hil`（`0d3f9fb`，领先 `main` 7 个提交，含 PR #100–#106）；已开草稿 PR #107（合入 `main`，HIL 完成前禁止合并）。
- `main` CI run `47415875112` 重跑后 18/18 全绿；PR #107 `LumeWorkspace CI`（`47473966975`）24/24 全绿，`Desktop Packages`（`47473967006`）四平台构建中。
- `tools/check_release_readiness.sh` 在 mac（27/27 PASS，`kit-vt-guard` 通过且测试窗口零 `AppleVideoEncoder`/`AVE ERR` 日志）与 ubuntu（25/25 PASS）全量通过。
- 加固 swarm 进展：PR #109（`rtc/` 并发竞态修复与基线溯源）已过 `verifier`；`emu` 已在 ubuntu KVM 模拟器拉起 arm64 Box APK；`linuxvirt`（免 root 虚拟硬件）、`tla`（hub 状态机模型检查）与 `rk3566`（C 解析器 fuzzing）并行推进中。

## 下一步
1. 跟完 PR #107 `Desktop Packages`（`47473967006`）；若有失败，基于 `integration/wave3-4-pre-hil` 拉 `fix/integration-ci-<topic>` 修复并提 PR。
2. 完成 `emu`、`linuxvirt`（免 root）、`tla` 与 `rk3566` fuzzing 各自草稿 PR，经 `verifier` 独立验证后合入 `integration/wave3-4-pre-hil`。
3. 等用户拍板需 root 虚拟硬件测试去向，并将 `.github/workflows/` 提案送协作室跨家审；待 RK3566 真机恢复 ADB 后完成 HIL 验收再合入 `main`。

## 待你决定
- 需要 root 的虚拟硬件测试在哪跑：①放进 GitHub CI（推荐：不动 ubuntu 中枢，需协作室跨家审）②在 ubuntu 手动 sudo 一次（加载 vkms/v4l2loopback/mac80211_hwsim、装 hostapd/iw、放开 uinput 与 AppArmor userns）③先不做（本机舰桥服务不可达，未能同步 `kit-ask` 卡片）。

## 卡点
- 真机 RK3566 盒子当前无法开启 ADB，真机 HIL（`docs/BRINGUP_GUIDE.md` 第 2.2 节硬件验收项）暂无法执行；本轮先用主机测试 + ubuntu Android 模拟器覆盖可验证链路。
