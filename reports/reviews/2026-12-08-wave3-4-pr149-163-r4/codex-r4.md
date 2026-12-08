<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Round-4 Cross-House Final Review — OpenAI / Codex Seat (5 PRs)

- **Reviewer Vendor / Seat**: OpenAI / Codex（严格只读静态终审；未重审其他 PR，未写盘、未 fetch/pull、未构建、未跑测、未接触设备）
- **Date**: 2026-12-08
- **Overall Result**: 5 条远端 HEAD 均与目标 SHA 一致；**5/5 全部通过，无阻塞项**（仅 `#162` 附 1 条非阻塞 `[小]` 建议）。

---

## PR `#149`（OpenAI / Codex 席）
- **核对 SHA**：`f81ff1e18c5b1c253a6c7dc6f39c5d64b36a6793`（一致）
- **上轮问题关闭情况**：独占 MMAP 现在要求匹配端点有进度，且该端点下有目标客户端的 `Run=yes` 记录。缺共享流记录不再放行；已补共享流消失和 `Run=no` 两个反例。
- **新问题**：无。
- **结论**：**通过**

## PR `#157`（OpenAI / Codex 席）
- **核对 SHA**：`f83b564790d956c09e94d92e8af40203604d0183`（一致）
- **上轮问题关闭情况**：旧尺寸回调不再重新放行。最终音频清理在 `audio_mu` 内检查退场标记和许可，旁路连接关闭不再冲掉活动音频。
- **新问题**：无。
- **结论**：**通过**

## PR `#158`（OpenAI / Codex 席）
- **核对 SHA**：`6e40e0cda68af14f34620d11984d1d9d4a8476f0`（一致）
- **上轮问题关闭情况**：本地分类后只向 `LiStartConnection` 传 `LOCAL` 或 `REMOTE`，绕开阻塞的 `ipv4only.arpa.` 探测。补了地址分类，以及可用时走真实 IPv6 后端的退出与断链用例。
- **新问题**：无。
- **结论**：**通过**

## PR `#159`（OpenAI / Codex 席）
- **核对 SHA**：`7a898fb9b73f74720fcf9ca50b8aededc47adf6f`（一致）
- **上轮问题关闭情况**：头和载荷共用一个绝对截止时间，分片不再续期；同轮先处理 Hub stdin，再读媒体。已补慢滴释放 UHID 和 `source.ping` 保活用例。业务改动仅在 `e7bd693d`；末尾合并只同步文档和审查归档，日志追加 2 行。
- **新问题**：无。
- **结论**：**通过**

## PR `#162`（OpenAI / Codex 席）
- **核对 SHA**：`33eb00aa0b3bfc78ef9b01e90f6f344f49ea917e`（一致）
- **上轮问题关闭情况**：本地哈希失败不再计为 PIN 不匹配，也不触发全局退避。超时和重复弃权走按来源 IP 的独立退避；新增用例覆盖同 IP 被拒、另一 IP 仍可配对。
- **新问题**：`[小]` `box/miracast/src/serve.c:297–307、433–455、876–881`：显示 PIN 后，本地哈希错误返回 `-EIO`，仍会被误记为该 IP 弃权。应区分对端断开与本地错误，后者不计退避。
- **结论**：**通过**
