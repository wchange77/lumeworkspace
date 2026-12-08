<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Round-3 Cross-House Review Response & Disposition (PR #149–#163)

- **Date**: 2026-12-08
- **Author of Round-3 Fixes**: Google / Gemini（`mac·agy`）
- **Round-3 Inputs**:
  - `codex-r3.md`（OpenAI / Codex 席：`#153`/`#154`/`#160`/`#162` **通过**；`#149`/`#157`/`#158`/`#159` 共 5 项 `[中]`）
  - `claude-r3.md`（Anthropic / Claude 席：`#159`/`#160` **通过**，可选 `#158`/`#154` 无回归；`#162` 1 项 `[中]`）
  - `gemini-pr159-r2.md`（独立 Google / Gemini 第 2 席：`#159` **通过**）

---

## 1. 全线 15 条 PR 状态总览（10/15 已满额通过，仅余 5 条单提交终审）

| 批次 | PR | 状态 | 当前 HEAD SHA | R4 所需复审席位 |
| :--- | :--- | :--- | :--- | :--- |
| v0.6.0 | `#163` | **2/2 已通过（Codex+Claude）** | `2caeabd0519ca0fa3647aeaa92a58e7f6818ced8` | 无需复审，可合 |
| v0.6.0 | `#150` | **1/1 已通过（Claude）** | `d7e1f51fc7f1c903b02cd97b9301419a9a16743e` | 无需复审，可合 |
| v0.6.0 | `#149` | 已修 R3 `[中]` 推新 SHA | `f81ff1e18c5b1c253a6c7dc6f39c5d64b36a6793` | Codex 终审（1 家） |
| v0.6.1 | `#151` | **1/1 已通过（Claude）** | `9e2da1d7049a493f71fea1cbce65325d72fb44c5` | 无需复审（合 `#150` 后解 `MainActivity.kt` 冲突） |
| v0.6.1 | `#152` | **2/2 已通过（Codex+Claude）** | `df6b3e8775f2603f58182166b3649083c49ee51c` | 无需复审，可合 |
| v0.6.1 | `#153` | **1/1 已通过（Codex）** | `4076e233514433c6eb4dc236cb920e7155162c65` | 无需复审，可合 |
| v0.6.1 | `#154` | **2/2 已通过（Codex+Claude 可选复核）** | `b31958544ab2d7472ea4e98571474961b75b818d` | 无需复审，可合 |
| v0.6.1 | `#155` | **1/1 已通过（Claude）** | `d1be54c7b6dc92887f3721eda189c5fbe6646a7d` | 无需复审（合 `#163` 后变基去重） |
| v0.6.1 | `#156` | **1/1 已通过（Claude）** | `0ce71c21dbd288d5ab213137f1af49f16aaa6d0f` | 无需复审，可合 |
| v0.7.0 | `#157` | 已修 R3 2 `[中]` 推新 SHA | `f83b564790d956c09e94d92e8af40203604d0183` | Codex 终审（1 家） |
| v0.7.0 | `#158` | 已修 R3 `[中]` 推新 SHA | `6e40e0cda68af14f34620d11984d1d9d4a8476f0` | Codex 终审（可选 Claude 核单提交 `6e40e0cd`） |
| v0.7.0 | `#159` | 已修 Codex `[中]` + Claude `[小]` 推新 SHA | `e7bd693dc4649d9b27950a5e6e95d0a40b36dfba` | Codex + Claude 复核单提交 `e7bd693d`（Gemini 席已过） |
| v0.7.0 | `#160` | **2/2 已通过（Codex+Claude）** | `f5d4aa278512791cb72f3b7270f8f46c48035dd5` | 无需复审，可合 |
| v0.8.0 | `#161` | **1/1 已通过（Claude）** | `356f3feca8063b7775bb7418b753577b85d8052e` | 无需复审，可合 |
| v0.8.0 | `#162` | 已修 Claude `[中]` + Codex `[小]` 推新 SHA | `33eb00aa0b3bfc78ef9b01e90f6f344f49ea917e` | Claude + Codex 复核单提交 `33eb00aa`（2 家） |

---

## 2. 逐条处置明细

### 已通过 PR 的非阻塞 `[小]` 项（归 `记下`，保留原过审 SHA）
- `#153`（同一采样间连发两次回正起点取 `latest.quat_xyzw`）、`#160`（失败重试 250 ms 节流）：对应席位已判「通过」，归 `记下` 不改动已过审 SHA。

### PR `#149`（`b13072af` → `f81ff1e1`）
1. `[中]` Codex — 把「未见共享流记录」误当「独占流」：**照做**。按 `MMAP: framesTransferred = ... port handle = <ep>` 块逐段解析 `dumpsys media.aaudio` 下的 `Registered Streams:`，独占分支必须在该匹配端点块下显式找到目标客户端 `Port Id` 的运行中（`Run=yes`）9 列独占流记录；缺记录或 `Run=no` 一律拒绝。补「共享流在两次 `dumpsys` 之间消失但同端点有其他客户端在播」及「独占流 `Run=no`」双反例。
- **验证**：`bash -n`、`test_hil_scripts.py` 14/14 PASS、`audit-public.sh` + `verify_contracts.py` PASS。

### PR `#157`（`8e195111` → `f83b5647`）
1. `[中]` Codex — `cb_video_size` 在旧镜像线程 join 前可能把开放模式 `media_admitted` 重置为 `true`：**照做**。移除 `cb_video_size` 中改写 `client_admitted`/`media_admitted` 的逻辑，仅允许确认的新会话建立路径放行开放模式。
2. `[中]` Codex — 上游对旁路未获准连接也调用 `video_flush`，会误清在播会话音频：**照做**。在 `audio_mu` 内维护 `audio_teardown_flush_pending`（仅当已通知应用的真实会话触发 `cb_conn_destroy` / `cb_video_reset` 断连时置 `true`，新会话开启或终清后清零）；`cb_video_flush` 仅在 `audio_teardown_flush_pending && !media_admitted` 时执行音频终清（不改动 `0002` 补丁，避免与 `#152` 冲突）。
- **验证**：`box/audio` ASan/UBSan 6/6、`test_airplay_audio` PASS、`audit-public.sh` + `verify_contracts.py` PASS。

### PR `#158`（`141baa46` → `6e40e0cd`）
1. `[中]` Codex — `LiStartConnection` 默认 `STREAM_CFG_AUTO` 在 IPv6 下仍同步查询 `ipv4only.arpa.`：**照做**。在 `backend_limelight.c` 新增纯内存零 DNS 的 `resolve_auto_streaming_mode()`，在 `lume_ml_stream_config_prepare()` 阶段将 `AUTO` 本地判定为 `LOCAL`（回环/私网/link-local/ULA）或 `REMOTE`（公网/NAT64/CGNAT 及保守回退并限 MTU），`li_start()` 不再传 `STREAM_CFG_AUTO`；在 `test_pairing_crypto.c` 与 `test_runtime_loopback.c` 补全 IPv4/IPv6/作用域/NAT64 分类及真实 `LiStartConnection` `[::1]` 取消回归测试。
- **验证**：macOS Plain 9/9 + Live 9/9、ubuntu Linux GCC Plain + Live ASan/UBSan 9/9 PASS、`verify_contracts.py` 与干净归档 `audit-public.sh` PASS。

### PR `#159`（`94bef845` → `e7bd693d`）
1. `[中]` Codex — `lume_scrcpy_stream_read_packet` 500 ms 超时按单次 `recv` 计，慢速分片到达可突破 2 秒 Hub 静默上限：**照做**。新增 `lume_scrcpy_read_exact_deadline()` 与 `lume_scrcpy_read_packet_deadline()`，用单一单调绝对截止时间 `min(now + 500ms, last_hub_rx_ms + 2000ms)` 约束整包（12 B 包头 + 完整负载）的每次 `poll`；主循环先处理 Hub stdin 再读媒体包；补 `test_hub_pipe_trickle_media_releases_uhid_and_exits`（128 B/150 ms 慢分片仍在 ≤2.5 s 释键退出）与 `test_read_packet_deadline` 单测。
2. `[小]` Claude — 补反向 `source.ping` 保活测试：**照做**。新增 `test_hub_pipe_source_ping_keeps_alive_until_stopped`（每 250 ms 发 ping 持续 > 2.5 s 不误断，停 ping 后 ≤2.5 s 释键退出）。
3. `[小]` Google 席（异常断链 `SIGTERM` 与 EOF 竞态返回码 0）：**记下**。不影响任何安全或防卡键不变量，留待后续需要外层区分退出码时再改。
- **验证**：`hub/` `go test -race -count=1 ./...` PASS、macOS + ubuntu Linux `box/scrcpy` C11 ASan/UBSan 7/7 + `TestScrcpyNativeLoopback` PASS、`audit-public.sh` + `verify_contracts.py` PASS。

### PR `#162`（`86a9294f` → `33eb00aa`）
1. `[中]` Claude — 超时单 IP 冷却封顶 30 s 且显示 PIN 后断开无单 IP 退避，单台主机可长期霸占接收位与刷 PIN：**照做**。保留全局指数退避仅由真实 PIN 校验失败触发（绝不因超时/取消锁死其他设备），同时将预 PIN 超时（第 1 次起）与显示 PIN 后断开（`s->pin_displayed`，第 2 次起）均纳入单 IP 指数退避（上限 1 小时，单次合法取消不受影响）；补「同 IP 显示 PIN 后断开 2 次，第 3 次在显 PIN 前被拒，同时另一 IP 立即配对成功」回环回归测试并更新 `box/miracast/README.md`。
2. `[小]` Codex — 本地哈希 `-EIO` 不应置 `pin_mismatch`：**照做**。改为仅 `rc == 0 && !valid` 时置 `s->pin_mismatch = true`。
- **验证**：ubuntu OpenSSL 3.0.13 Gate OFF + Gate ON ASan/UBSan CTest 7/7 + `--self-test` PASS、`audit-public.sh` + `verify_contracts.py` PASS。
