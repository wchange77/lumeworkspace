<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-05 · 机器: mac · agent: agy (baseline)
- `integration/wave3-4-pre-hil` 已按序 squash 合入 9 个已验证 PR：`#109`、`#116`、`#110`、`#112`、`#113`、`#117`、`#114`、`#108` 及经协作室 `20261205-1430-bbab` 跨家审（4 照做 / 2 驳回 / 1 记下）后的 `#111`（`5c70b1d`）；`LumeWorkspace CI`（`47491356756`）24/24 全绿。
- `Release Packages` `v0.6.0` dry-run（`47489591202`，`publish_release=false`）10/10 全绿，产出 `lumeworkspace-release-0.6.0`（197.8 MB）统一包与 `SHA256SUMS.txt`；`#107`（→ `main`）保持草稿至真机 HIL。
- 收尾完成：外部 PR `#35` 已英文 Comment 保持开放；`test/rk3566-bringup` 已推归档标签 `archive/rk3566-bringup-v0.2.0` 并删本地分支；ubuntu 5 个临时目录经 `kit-trash`（`lumeworkspace-prehil-scratch-20261205`）安全移入 `_dup_待删除/`（`#117` 证据已附评）。

## 下一步
1. 等用户拍板 PR `#115`（`5adb0b9`，CI 27/27 绿）的跨家审方式并完成审阅后合入 `integration/wave3-4-pre-hil`。
2. RK3566 真机恢复 ADB 后，按 `docs/HIL_CHECKLIST.md` 一次性完成真机 HIL 并签核，再解除 `#107` 合并冻结发布 `v0.6.0`。

## 待你决定
- PR `#115`（`.github/workflows/ci.yml` 虚拟门禁，仅 3 文件，`5adb0b9`）跨家审方式：建协作室被舰桥以「涉及受限范围：协作室不处理这件事」拒绝（未改写文案绕过）——①先处理舰桥范围过滤器误拦后再进协作室跨家审（推荐：保持统一协作室留痕）②指定其他合规跨家审途径 ③暂缓 `#115`、先完成 `#107` 真机 HIL 发 `v0.6.0`。

## 卡点
- 真机 RK3566 盒子当前无法开启 ADB，真机 HIL（`docs/HIL_CHECKLIST.md`）暂无法执行。
- PR `#115` 协作室跨家审被舰桥拒绝（「涉及受限范围：协作室不处理这件事」），未绕过，待用户决定审阅方式。
