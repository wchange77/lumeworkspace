<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-05 · 机器: mac · agent: agy (baseline)
- 基线分支 `integration/wave3-4-pre-hil`（`0d3f9fb`，领先 `main` 7 个提交，含 PR #100–#106）；已开草稿 PR #107（合入 `main`，HIL 完成前禁止合并）。
- `main` CI run `47415875112` 重跑后 18/18 全绿；PR #107 全部 28/28 全绿（`LumeWorkspace CI` `47473966975` 24/24 + `Desktop Packages` `47473967006` 四平台 4/4）。
- `tools/check_release_readiness.sh` 在 mac（27/27 PASS，`kit-vt-guard` 通过且测试窗口零 `AppleVideoEncoder`/`AVE ERR` 日志）与 ubuntu（25/25 PASS）全量通过。
- 加固 swarm 进展：PR #109（`rtc/`）、PR #110（Android 模拟器 HIL）、PR #111（`hub/` TLA+ 形式化验证与 2 处状态机修复，待跨家审）已过 `verifier`；PR #112（`linuxvirt`）、PR #113（8 路 libFuzzer，2.05 亿次零崩溃）复核中；`emu` 30 分钟 soak 与 `docs/HIL_CHECKLIST.md` 推进中。
- 用户 12-05 11:56 选在 ubuntu 授权一次 sudo：已装 `hostapd`(masked)/`iw`/`avahi-utils`/`vulkan-tools`，加载 `v4l2loopback`(`/dev/video42`) 与 `mac80211_hwsim`(2 radio，NM 不托管)，窄 AppArmor 允许工作区专用 `unshare` 建 userns；`vkms`、`uinput` 不在中枢做，只放 CI；均重启失效（AppArmor profile `/etc/apparmor.d/lume-virt-unshare` 除外）。

## 下一步
1. 完成 `docs/HIL_CHECKLIST.md`（真机单次 HIL 清单）草稿 PR 并交 `verifier` 复核。
2. 收口 PR #112（`linuxvirt`）、PR #113（fuzzing）与 `emu` soak 草稿 PR，经 `verifier` 独立验证后按规矩合入 `integration/wave3-4-pre-hil`。
3. 将 PR #111（状态机改动）与 `.github/workflows/` 提案送协作室跨家审；待 RK3566 真机恢复 ADB 后按 `docs/HIL_CHECKLIST.md` 完成 HIL 再合入 `main`。

## 待你决定
- 无（PR #107 保持草稿且 HIL 前禁止合入 `main`）。

## 卡点
- 真机 RK3566 盒子当前无法开启 ADB，真机 HIL（`docs/BRINGUP_GUIDE.md` 第 2.2 节硬件验收项）暂无法执行；本轮先用主机测试 + ubuntu Android 模拟器覆盖可验证链路。
