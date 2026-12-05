<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-05 · 机器: mac · agent: agy (baseline)
- 基线全绿：`main` CI `47415875112`（18/18）、草稿 PR #107（`integration/wave3-4-pre-hil` → `main`，28/28，HIL 完成前禁止合并）、双机 `check_release_readiness.sh`（mac 27/27 零 VT 报错，ubuntu 25/25）。
- 9 个合入 `integration/wave3-4-pre-hil` 的草稿 PR 全部经 `verifier` 独立验证通过：
  - #109：`rtc/` 1-GOP catch-up 并发竞态修复 + 真机基线溯源（14/14 ASan/TSan + NDK arm64）
  - #110：Android 模拟器 HIL + 2 处 `box/scrcpy` v3.3.4 修复 + `board_smoke.sh --report`
  - #111：`hub/` 槽位/授权/CAS/双栅栏 TLA+ 形式化验证（596 万状态）+ 2 处状态机修复
  - #112：Linux 虚拟硬件（lavapipe/netns/hwsim/v4l2loopback）+ 2 处 `box/capture` V4L2 修复
  - #113：8 路不可信网络 C 解析器 libFuzzer（2.05 亿次执行，0 崩溃/泄漏/UB）
  - #114：`docs/HIL_CHECKLIST.md` 真机一次性 HIL 验收清单
  - #115：合并 CI 虚拟门禁（叠加 #110/#112/#113，GitHub Actions 27/27 全绿）
  - #116：`box/audio` `audio_concurrency` 测试时序抖动根因修复（1-CPU 0/200 失败）
  - #117：30 分钟 ASan/LSan + Go `-race` + `tc netem` 烤机与故障注入（全零泄漏）
- ubuntu 一次性临时特权配置已生效（`hostapd`(masked)/`iw`/`avahi-utils`/`vulkan-tools`、`v4l2loopback` `/dev/video42`、`mac80211_hwsim` 2 radio、窄 AppArmor 专用 `unshare`；除 `/etc/apparmor.d/lume-virt-unshare` 外重启失效；`vkms`/`uinput` 仅放 CI）。

## 下一步
1. 等用户就下方 6 项拍板后，按合并顺序推进 `integration/wave3-4-pre-hil`，并把 #111 / #115 送协作室跨家审。
2. RK3566 真机恢复 ADB 后，按 `docs/HIL_CHECKLIST.md` 一口气跑完真机 HIL 验收并填报签核，再解除 #107 合并冻结。

## 待你决定
- ① 跨家审：#111（`hub/` 状态机改动）与 #115（`.github/workflows/ci.yml` 门禁）合并前须进协作室跨家审（推荐：两份一并送审，符合高风险红线）。
- ② 合并顺序：①先合入其余已验证 PR（#108/#109/#110/#112/#113/#114/#116/#117）→ 跨家审后合入 #111/#115 → 真机 HIL 后合入 #107（推荐：无阻塞项先落袋）②等跨家审完再统一合入。
- ③ 退役旧分支 `test/rk3566-bringup`（内容已被 PR #32/#58 覆盖）：①确认后 `git branch -D` 清理（推荐：避免误移植回退）②保留。
- ④ 下一版本号：①沿用 `v0.3.x` 补丁/收口版（推荐：与当前 `BRINGUP_GUIDE` 一致）②跳升 `v0.4.0`（含 Wave 3–4 适配器）③另定。
- ⑤ 外部 PR #35：①复核现状后决定合入或关闭（推荐：避免长期挂起）②暂搁置。
- ⑥ ubuntu 工作盘临时目录（`fuzz-rk3566` / `linuxvirt-run` / `emu-soak` / `lumeworkspace-baseline-check` / `audio-flake-repro`）：①移入同盘 `_dup_待删除/`（推荐：释放空间且可 30 天内恢复）②暂时保留备复现。

## 卡点
- 真机 RK3566 盒子当前无法开启 ADB，真机 HIL（`docs/HIL_CHECKLIST.md`）暂无法执行。
