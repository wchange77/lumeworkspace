<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Round-1 Independent 2nd-Seat Review — Google / Gemini Seat (PR #159)

- **Reviewer Vendor / Seat**: Google / Gemini（独立第 2 家，严格只读静态审查；未写盘、未编译/跑测、未上真机、未读其他席位意见）
- **Target**: `wchange77/lumeworkspace` PR `#159`（`feat/v070-scrcpy-tls` → `integration/wave3-4-pre-hil`）
- **Reviewed SHA**: `07ca632118a5a2b78443845f6c4b016a370d61e6`（远端 PR HEAD 与分支引用一致，CI 32/32 通过 + 1 跳过）
- **Date**: 2026-12-08
- **Result**: 需修改（0 `[严重]`、2 `[中]`、5 `[小]`）

---

## 已通过重点

- **TLS 证书固定与握手边界**：强制 TLS 1.3 双向认证、Ed25519/P-256 公钥固定恒定时间比对；`scrcpy` 身份严格隔离在 `/v1/ready` 与 `/v1/scrcpy`，非 `scrcpy` 身份或未注入 `ScrcpyConsent` 返回 404；鉴权通过后才拉起 C 子进程。
- **同意门禁主体**：强制首帧 `source.request`、`protocol == "scrcpy"`、`auth_strength == "none"`、128-bit 随机 `req_id`、禁 `allow_remember`；未同意前仅缓存 SPS/PPS，不下发 `START_APP` / `UHID_CREATE` / 息屏 / 视频帧。

## 问题清单

### `[中]`
1. **静默半开 TCP 断链时 Box 侧缺少读活性超时且写失败不触发取消，可能导致 UHID 按键卡死数分钟**
   - 位置：`hub/cmd/lumehub/scrcpy.go:80-111`、`hub/internal/control/client.go:313`、`box/scrcpy/src/main.c:604-618,853-855`
   - 建议：`main.c` `hub_pipe` 模式自 `source.attach` 起记录最后收到 Hub 帧的单调时间戳，超过 `sourceIdle`（如 1500–2500 ms）立即走 `cleanup` 释键并销毁 UHID；`scrcpy.go` `scrcpyOutput.Write` 写失败时立即 `cancel()` 并关连接，补回归测试。
2. **`ScrcpyConsent.Serve` 在拒绝/撤销/写失败分支直接返回未关连接也未回收 5 分钟读超时后台协程，叠加 `Gateway.serveSource` defer 顺序导致协程逃逸出 `Gateway.Close()`**
   - 位置：`hub/internal/bus/scrcpy.go:111-131`、`hub/internal/control/gateway.go:196-218`
   - 建议：`ScrcpyConsent.Serve` 任何退出路径均先设超时/关连接并等待后台读协程退出；调整 `Gateway.serveSource` defer 顺序确保先 `conn.Close()` 再 `g.untrack(conn)`；补 `ConsentActionDeny` 与 `Gateway.Close()` 测试。

### `[小]`
1. ADB 启动期取消挂满 8 s 等 SIGKILL 跳过 `adb killforward`：建议 `cmd.Cancel` 关 stdin 后发 `SIGTERM`。
2. `stdin_line[4096]` 小于合法 1024 B 文本经 JSON 转义后的最坏 ~6.2 KiB：建议扩至 ≥ 8192 B。
3. `box/scrcpy/src/lau1_gop_queue.c:133-136` `lume_lau1_gop_queue_pause` 缺空指针保护：补 `if (!q || !q->slots) return;`。
4. `OpenScrcpy` 复用 450 ms `pathTimeout` 且无重试，弱网首连偏紧：建议单配 ~2–3 s 握手超时（仍受 `ctx` 约束）。
5. `lumehub watch` 未挂 `OnSourceRequest`；`--identity` 路径拼错时会静默生成新私钥再报 401。
