<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Round-4 Cross-House Final Review — Anthropic / Claude Seat (3 PRs)

- **Reviewer Vendor / Seat**: Anthropic / Claude（严格只读静态终审；全程仅用 `gh pr view` / `gh api` 读取，未写盘、未编译、未跑测、未看 CI、未上实机）
- **Date**: 2026-12-08
- **Overall Result**: **3/3 全部通过**，上轮 `#162` `[中]` 已关闭；无 `[高]`/`[中]`，仅 3 条不阻塞合入的 `[小]` 提示。

---

## PR `#162`（v0.8.0）：**通过**
- **核对 SHA**：`33eb00aa0b3bfc78ef9b01e90f6f344f49ea917e`（一致；父提交 `86a9294f`，改 `serve.c`、`README.md`、回环测试 3 文件）
- **关闭情况**：已关闭。
  - `finish_session` 按「输错 → 超时 → 主动断开」顺序判断，仅真实输错 PIN 累加全局计数（`serve.c:297-308`）。
  - `rc == 0 && !valid` 未留后门；PIN 哈希仅用本地 PIN 与对端 IPv4，攻击者无法诱导错误，内部出错亦会进入单 IP 退避。
  - 挂满 120 s 超时从第 1 次起按 IP 指数退避（2 s → 1 h），显示 PIN 后马上断开从第 2 次起按 IP 指数退避（2 s → 1 h），冷却中的 IP 在显示 PIN 前即被拒（`serve.c:778-781`），`README.md` 与代码一致。
- **新问题**：`[小]` 测试中接收端正忙（`s->mice_fd >= 0`）与冷却拒绝外在表现一致，极慢机器若 80 ms 内未处理完第 2 次断开，第 3 次被拒可能因忙误过（不影响合入，记下）。
- **遗留（记下）**：16 槽 LRU 淘汰，前几轮已接受。

## PR `#159`（v0.7.0）：**通过**
- **核对 SHA**：`7a898fb9b73f74720fcf9ca50b8aededc47adf6f`（一致；业务提交 `e7bd693d` 父提交 `94bef845`，仅改 `box/scrcpy` 5 文件；同步提交 `7a898fb9` 父提交 `e7bd693d` 与 `bfbc38e5`）
- **关闭情况**：
  - `(a)` 整包共用单一绝对截止时间（`min(500 ms, Hub 剩余空闲)`），分片不续期；每轮先处理 Hub stdin 再读音视频；慢滴（128 B/150 ms）与 `source.ping` 250 ms 保活测试均到位。
  - `(b)` `7a898fb9` 相比 `e7bd693d` 仅含 `docs/` 与审查报告无代码改动；相比 `bfbc38e5` 仅在 `docs/log.tsv` 末尾追加 5 行，无历史重排或删除。
- **新问题**：`[小]` 整包 500 ms 绝对时限对 USB ADB 无问题，但拥挤 WiFi 下无线 ADB 1080p 关键帧可能超过 500 ms 引发断开；实机无线 ADB 若触发，可将视频包时限放宽至 Hub 剩余空闲时间（仍保 2 s 释键安全目标），不影响合入。

## PR `#158`（v0.7.0，无回退复核）：**通过**
- **核对 SHA**：`6e40e0cda68af14f34620d11984d1d9d4a8476f0`（一致；父提交 `141baa46`）
- **核验结论**：对照上游 `moonlight-common-c` 锁定版本 `f007641b` `Connection.c:405-428`，`ipv4only.arpa.` DNS 探测仅在 `AUTO` 触发；`resolve_auto_streaming_mode()` 纯内存本地判定 `LOCAL`/`REMOTE` 且 MTU 策略更保守，加密开关无回退。
- **新问题**：`[小]` 非标准公网 NAT64 前缀会被判成纯 IPv6（1184 B），建议顺手在 `shortcut:` 注释补注这一种情况，不影响合入。
