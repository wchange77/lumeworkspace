<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 桌面加固交接

## 当前状态  2026-12-07 19:15 · 机器: win-desktop · agent: codex
- 工作分支 `feat/v061-win-desktop-hardening` 从 `14e7f7b` 开始。仅改桌面、桌面打包步骤和发布版本预检。Android 签名、tag 保护与集成分支合并冻结原样保留；母线交接见 `git show 14e7f7b:docs/HANDOFF.md`。
- Windows 用真实设备身份辨认 MIT VDD，不靠显示名称或接口类型猜测。会话助手只认管理员绑定；先保存物理布局，再启用设备。掉线或重启后先恢复物理屏，再清理本会话留下的虚拟屏。他方显示保持原样；无法安全恢复时保留记录，不强制关闭。
- 桌面构建锁定 Xmake 版本和依赖索引提交；macOS DMG 忙和 Windows NSIS 源 503 最多各尝试三次。版本次位或补丁位达到 100 时在发布预检直接拒绝。
- Windows MSVC C++17/20 `test_msvc.cmd`、连续两次 `--prepare-only`、Python 83 项（1 项 POSIX 专用例跳过）、`tools/audit-public.sh` 和改动范围核对均通过；真实设备只做读取和布局预检，前后布局一致。
- Windows x64 标准安装包 `lumeworkspace-win-x64-0.6.1.exe` 已在 D 盘构建。解包、包内版本检查、SHA-256 独立核对均通过；未在本机安装。

## 下一步
1. 在独立 Windows 验收台、管理员配置独占的 MIT VDD 后，走 `0 → 3 → 0`、驱动掉线、会话助手重启、系统重启与物理屏拔插：对照物理布局、第三方屏和恢复记录。
2. 在 macOS 原生跑一次安装包构建；目前只验证了 DMG 忙时的模拟分支。集成前按原有规则做验证和审查，本分支不合并。

## 待你决定
- 无。

## 卡点
- 当前开发机没有 Lume 的受保护驱动绑定且已有在用虚拟屏；未切换真实驱动、重启或安装桌面服务。真实硬件异常恢复仍需隔离验收。
