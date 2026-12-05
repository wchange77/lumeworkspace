<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-06 · 机器: mac · agent: agy (baseline)
- `integration/wave3-4-pre-hil` 已合入全部 10 个加固 PR：`#109`、`#116`、`#110`、`#112`、`#113`、`#117`、`#114`、`#108`、`#111`（协作室 `20261205-1430-bbab` 跨家审后合入 `5c70b1d`）及 `#115`（用户 12-06 03:35 指定 swarm 双模型 Gemini 4 Neon × Carbon 互审：7 照做 + 4 考虑 + 2 记下 + 3 驳回，修复二轮检出的 P1 回归 `54d420a` 后双批准合入 `bcbebd9`，CI 27/27 全绿）。
- `Release Packages` `v0.6.0` dry-run（`47489591202`，`publish_release=false`）10/10 全绿，产出 `lumeworkspace-release-0.6.0`（197.8 MB）统一包与 `SHA256SUMS.txt`；`#107`（→ `main`）保持草稿至真机 HIL。
- 其余收尾已完成：PR `#35` 已英文 Comment 保持开放；`test/rk3566-bringup` 已推归档标签 `archive/rk3566-bringup-v0.2.0` 并删本地分支；ubuntu 5 个临时目录经 `kit-trash`（`lumeworkspace-prehil-scratch-20261205`）移入 `_dup_待删除/`（`#117` 证据已附评）。

## 下一步
1. RK3566 真机恢复 ADB 后，按 `docs/HIL_CHECKLIST.md` 一次性跑完真机 HIL 并填报签核。
2. 真机 HIL 签核后解除 `#107` 合并冻结合入 `main`，并按 `docs/BRINGUP_GUIDE.md` 发布 `v0.6.0`。

## 待你决定
- 无（主机、虚拟硬件与跨模型审阅均已完成，仅待真机 HIL 后决定 `#107` 合并与 `v0.6.0` 发版）。

## 卡点
- 真机 RK3566 盒子当前无法开启 ADB，真机 HIL（`docs/HIL_CHECKLIST.md`）暂无法执行。
