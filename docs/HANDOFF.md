<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接

## 当前状态  2026-12-07 19:59 · 机器: win-laptop · agent: codex

- `feat/v080-miracast-mice-serve` 从 `14e7f7b` 独立开工，改动限于 `box/miracast/` 和本分支交接。
- `lume-miracast --serve` 串通 MS-MICE（含 DTLS/PIN）→ Contract 3 同意 → WFD M1–M7 → RTP/MPEG-TS → LAU1 / LAF1。驱逐、断连和协商失败会撤销输出并回收会话。
- WSL2 GCC 15.2.0 下 ASan/UBSan CTest 7/7 通过，独立进程回环再跑 4 次通过。自检返回 `ok:true`，公开审计通过，默认关闭的 CMake 门禁构建零目标。
- LAN 启动、OpenSSL 依赖和当前能力见 [Miracast README](../box/miracast/README.md)。

## 下一步

1. 在已授权的真机联调窗口核验 Win+K 的 P2P/WSC 与 mDNS 发现，再验证 DTLS/PIN、同意后投影、音视频和驱逐。
2. 需要合并时按 `orca-review` 发起跨家审，核对实际审过的提交。

## 待你决定

无。

## 卡点

- 真实 Windows Win+K 与盒子硬件未联调。发现广播由系统集成提供，回环从 MS-MICE TCP 会话开始。
