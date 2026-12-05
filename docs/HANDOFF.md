<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-05 · 机器: mac · agent: agy (baseline)
- 集成主线 `integration/wave3-4-pre-hil` 已按序 squash 合入 8 个验证 PR：`#109`（`rtc/`）、`#116`（`box/audio` 抖动根因）、`#110`（模拟器 HIL + `scrcpy`）、`#112`（Linux 虚拟硬件 + V4L2）、`#113`（2.05 亿次 fuzz）、`#117`（30 分钟零泄漏 soak）、`#114`（`docs/HIL_CHECKLIST.md`）及本 PR `#108`（交接日志 + `BRINGUP_GUIDE.md` 升级至 `v0.6.0`）。
- 6 项前序待决已于 14:22 由用户授权 coordinator 按推荐拍板：① `#111` 与 `#115` 同进一间协作室跨家审（`tla` 跟进，`#115` 已通知 `linuxvirt` rebase）；② 其余已验证 PR 已合入 `integration`，`#111`/`#115` 审后再合，`#107`（→ `main`）待真机 HIL 后再合；③ `test/rk3566-bringup` 已打归档标签 `archive/rk3566-bringup-v0.2.0` 并删本地分支；④ 下一发行版本定为 `v0.6.0`；⑤ 外部 PR `#35` 仅评论不合入不关闭（`rk3566`）；⑥ ubuntu 5 个临时目录已由 `kit-trash` 批次 `lumeworkspace-prehil-scratch-20261205` 移入 `_dup_待删除/`（`#117` 证据已附评，可复用目录保留）。
- 本轮合并收口后，确认 `integration` CI 全绿并触发 `release-packages.yml` `v0.6.0` dry-run（`publish_release=false`）。

## 下一步
1. 跟进 `integration/wave3-4-pre-hil` 合并后全量 CI 与 `release-packages.yml`（`v0.6.0`, `publish_release=false`）dry-run。
2. 完成 `#111`（`hub/` 状态机与信任名单）与 `#115`（CI 虚拟门禁）协作室跨家审与整改后，再合入 `integration/wave3-4-pre-hil`。
3. RK3566 真机恢复 ADB 后，按 `docs/HIL_CHECKLIST.md` 一次性跑完真机 HIL 并签核，再解除 `#107` 合并冻结发布 `v0.6.0`。

## 待你决定
- 无（6 项决定已由用户 14:22 授权 coordinator 按推荐拍板执行；`#111`/`#115` 跨家审及 `#107` 真机 HIL 门禁照既有红线执行）。

## 卡点
- 真机 RK3566 盒子当前无法开启 ADB，真机 HIL（`docs/HIL_CHECKLIST.md`）暂无法执行。
