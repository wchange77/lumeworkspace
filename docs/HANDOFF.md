<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-05 · 机器: mac · agent: agy (baseline)
- 基线分支 `integration/wave3-4-pre-hil`（`0d3f9fb`，领先 `main` 7 个提交，含 PR #100–#106）；已开草稿 PR #107（合入 `main`，HIL 完成前禁止合并）。
- `main` CI run `47415875112` 重跑原被取消的 `macOS Direct-Plug Bridge Host Tests` 后 18/18 全绿；PR #107 `LumeWorkspace CI`（`47473966975`）24/24 全绿，`Desktop Packages`（`47473967006`）运行中。
- `tools/check_release_readiness.sh` 在 mac（27 PASS / 0 SKIP / 0 FAIL，`kit-vt-guard` 通过且测试窗口零 `AppleVideoEncoder`/`AVE ERR` 日志）与 ubuntu（25 PASS / 0 SKIP / 0 FAIL）全量通过。
- 加固 swarm 并行推进中：`rk3566` 移植 `test/rk3566-bringup` 真机修复到 `rtc/`；`emu` 在 ubuntu KVM 上搭 Android 模拟器跑 `board_smoke.sh` 与 Phase 2 `scrcpy` 门禁。

## 下一步
1. 跟完 PR #107 `Desktop Packages`（`47473967006`）；若有失败，基于 `integration/wave3-4-pre-hil` 拉 `fix/integration-ci-<topic>` 修复并提 PR。
2. 审验并推进 `rk3566`（`fix/rk3566-decode-port`）与 `emu`（`feat/hil-android-emulator`）草稿 PR，经 `verifier` 独立验证后合入 `integration/wave3-4-pre-hil`。
3. 所有主机与模拟器可验证项收口后，安排 `.github/workflows/` 改动进协作室跨家审，并等待 RK3566 真机恢复 ADB 后完成 HIL 验收再合入 `main`。

## 待你决定
- 无（当前 PR #107 保持草稿且禁止合入 `main`；若涉及 CI workflow 变更或真实文件清理，将另行提卡确认）。

## 卡点
- 真机 RK3566 盒子当前无法开启 ADB，真机 HIL（`docs/BRINGUP_GUIDE.md` 第 2.2 节硬件验收项）暂无法执行；本轮先用主机测试 + ubuntu Android 模拟器覆盖可验证链路。
