<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Round-2 Cross-House Review Response & Disposition (PR #149–#163)

- **Date**: 2026-12-08
- **Author of Round-2 Fixes**: Google / Gemini（`mac·agy`）
- **Round-2 Inputs**:
  - `claude-r2.md`（Anthropic / Claude 席：6 条必审 **6/6 全部通过**；可选 `#154` / `#158` 无回归）
  - `codex-r2.md`（OpenAI / Codex 席：`#152` **通过**，`#154` 严重项关闭；余 7 条共 9 `[中]` + 1 `[小]`）
  - `gemini-pr159-r1.md`（独立 Google / Gemini 第 2 席审查 `#159` `07ca6321`：2 `[中]` + 5 `[小]`）

---

## 1. 全线 15 条 PR 状态总览（7/15 已满额通过，8/15 终审就绪）

| 批次 | PR | 状态 | 当前 HEAD SHA | R3 所需复审席位 |
| :--- | :--- | :--- | :--- | :--- |
| v0.6.0 | `#163` | **2/2 已通过（Codex+Claude）** | `2caeabd0519ca0fa3647aeaa92a58e7f6818ced8` | **无需复审，可立即先合** |
| v0.6.0 | `#150` | **1/1 已通过（Claude）** | `d7e1f51fc7f1c903b02cd97b9301419a9a16743e` | **无需复审，可合** |
| v0.6.0 | `#149` | 已修 R2 `[中]` 推新 SHA | `b13072af32fd2c04556fefa11a48788e0e104e7e` | Codex 终审（1 家） |
| v0.6.1 | `#151` | **1/1 已通过（Claude）** | `9e2da1d7049a493f71fea1cbce65325d72fb44c5` | **无需复审（合 `#150` 后解 `MainActivity.kt` 冲突再复核）** |
| v0.6.1 | `#152` | **2/2 已通过（Codex+Claude）** | `df6b3e8775f2603f58182166b3649083c49ee51c` | **无需复审，可合** |
| v0.6.1 | `#155` | **1/1 已通过（Claude）** | `d1be54c7b6dc92887f3721eda189c5fbe6646a7d` | **无需复审（合 `#163` 后变基去重）** |
| v0.6.1 | `#156` | **1/1 已通过（Claude）** | `0ce71c21dbd288d5ab213137f1af49f16aaa6d0f` | **无需复审，可合** |
| v0.6.1 | `#153` | 已修 R2 `[中]` 推新 SHA | `4076e233514433c6eb4dc236cb920e7155162c65` | Codex 终审（1 家） |
| v0.6.1 | `#154` | 已修 R2 `[中]`+2 `[小]` 推新 SHA | `b31958544ab2d7472ea4e98571474961b75b818d` | Codex 终审（base `#156`） |
| v0.7.0 | `#157` | 已修 R2 2 `[中]` 推新 SHA | `8e195111347caa71dcf1db26cdfd1811a6f8d432` | Codex 终审（1 家） |
| v0.7.0 | `#158` | 已修 R2 2 `[中]` 推新 SHA | `141baa467d5192b779a9f6f85970693f64132e04` | Codex 终审全量（可选 Claude 核新补丁 `141baa46`） |
| v0.7.0 | `#159` | 已修 Gemini 第 2 席 2 `[中]`+4 `[小]` 并纯追加同步基线 | `94bef845b323ec2a8338475fcc8f05c70fc52e2e` | Claude + Codex 复审 Gemini 修复提交 `75732d5`（并确认独立 Gemini 席 2 `[中]` 已闭环） |
| v0.7.0 | `#160` | 已修 R2 `[中]` 推新 SHA | `f5d4aa278512791cb72f3b7270f8f46c48035dd5` | Codex + Claude 复审补丁 `f5d4aa27`（2 家） |
| v0.8.0 | `#161` | **1/1 已通过（Claude）** | `356f3feca8063b7775bb7418b753577b85d8052e` | **无需复审，可合** |
| v0.8.0 | `#162` | 已修 R2 `[中]`+README 推新 SHA | `86a9294f4d362e0c245bdbb148475307adfed556` | Codex + Claude 复审补丁 `86a9294f`（2 家） |

---

## 2. 逐条处置明细

### 已通过 PR 的非阻塞 `[小]` 项（保留原已过审 SHA，全部归 `记下`）
- `#150`（预热极短间隔下限）、`#152`（单调时钟毫秒级 / IPv6 `/64` 说明 / 全局计数衰减）、`#156`（注释 `480 s`）、`#160`（100 ms NAK 防抖）：对应席位均已判「通过」，归 `记下` 留待合并后按需优化，不破坏已过审 SHA。

### PR `#149`（`64cf8884` → `b13072af`）
1. `[中]` Codex — 独占 MMAP 端点 `port handle` 与客户端轨道 `Port Id` 不同：**照做**。解析 `MmapThread::dumpInternals_l` 输出的 `Session: <sid> port Id: <ep_port>`（AOSP Android 11 `Threads.cpp#9428`），在同 `MmapPlaybackThread` 内按端点端口关联独占 MMAP 的 `framesTransferred > 0`；同时按共享/独占分流，防止停滞共享流借用底层端点计数；在 `test_hil_scripts.py` 补端点端口 `41` vs 应用轨道端口 `52` 的不同端口正例及停滞共享流反例。
- **验证**：`bash -n`、`test_hil_scripts.py` 14/14 PASS、`audit-public.sh` + `verify_contracts.py` PASS；GitHub CI **33/33 绿**。

### PR `#153`（`9874b5ab` → `4076e233`）
1. `[中]` Codex — 急转刚停就回正时 1-Euro 滤波继续追赶导致漂移：**照做**。`lume_direct_imu_request_recenter` 瞬间将 1-Euro 滤波状态对齐到 `raw_orientation`（清零导数状态），同时令 `recenter_start = prev_out * conj(raw)`、`recenter_target = conj(raw)`，保证 t=0 无跳变、12 ms 精准归中且后续稳态帧零追赶漂移。补「60° 急转刚停立刻回正 + 后续 50 帧稳态」回归测试。
- **验证**：macOS CTest ASan/UBSan 3/3 PASS、`audit-public.sh` + `verify_contracts.py` PASS；GitHub CI **33/33 绿**。

### PR `#154`（`55c72310` → `b3195854`）
1. `[中]` Codex — 快照内未变化物理屏也被标记为可回退且放宽刷新率校验：**照做**。恢复前逐屏核对实时状态是否已严格匹配快照（激活、主屏、几何、精确刷新率、克隆组），已匹配屏保留原路径 `source_id`、`preserve=true` 免受刷新率回退改写，并保持 `RefreshMatchMode::kExact` 验收；补双屏快照正反例单测。
2. `[小]` Codex — 250 ms 窗口救援复核过严（整窗单屏包含 vs 标题栏可达）：**照做**。复用规划阶段的可达判据 `IsReachableOnSafeMonitor` + `HasReachableIntersection`，补跨双物理屏拖动不被撤回与跨 VDD / 标题栏出界仍被拉回的单测。
3. `[小]` Claude — 删除已废弃的 `SameLayout(..., bool strict_refresh)` 重载：**照做**。统一使用显式 `RefreshMatchMode` 枚举。
- **验证**：C++17 & C++20 `-Wall -Wextra -Werror -Wpedantic` ASan/UBSan PASS、`desktop/scripts` 93 项 + `tools` 94 项 PASS、`audit-public.sh` + `verify_contracts.py` PASS；GitHub CI MSVC x64 已绿。

### PR `#157`（`54f8c978` → `8e195111`）
1. `[中]` Codex — `laf1_ingress.c` `connect()` 探测会踢掉活发送端且存在 `bind`→`listen` 竞态：**照做**。移除 `connect()` 探测，改用同路径 `<socket_path>.lock` 非阻塞独占 `flock(LOCK_EX|LOCK_NB)`（含 `O_NOFOLLOW` 与 `fstat`/`lstat` inode 一致性核验）全程串行化建/删；补「活发送端推流中遭遇二次启动被拒仍不断流」单测。
2. `[中]` Codex — 开放模式断连时 `reset_client_consent` 立即重放行 `media_admitted=true` 而旧 RTP 线程未停：**照做**。`reset_client_consent` 增加 `allow_open_admit` 参数：`cb_conn_destroy` / `cb_video_reset(SHUTDOWN/NOHOLD)` 传 `false`，在 `audio_mu` 内立即撤销 `media_admitted=false` 并 flush；在 UxPlay 停稳旧 RTP 线程后调用的 `cb_video_flush`（`raop.c:575`）执行终清；仅新会话回调（`cb_conn_init`/`cb_report_client`/`cb_register_client`/`cb_audio_format`/`cb_video_size`）在开放模式重新放行。
- **验证**：`box/audio` ASan/UBSan 6/6、`test_airplay_audio`、`test_box_audio` + `device_audio_probe` PASS、`audit-public.sh` + `verify_contracts.py` PASS。

### PR `#158`（`684e4716` → `141baa46`）
1. `[中]` Codex — `launch`/`resume` 重新阻塞调用 `getaddrinfo()` 无法取消：**照做**。在初次证书钉扎 HTTPS `/serverinfo` 后经 `getnameinfo(..., NI_NUMERICHOST)` 捕获已解析数值 IP 存入 `host.connect_ip`，后续 `find_app`/`launch`/`resume` 及 `LiStartConnection` 均以 `AI_NUMERICHOST` 直连（保留原主机名作 `Host:` 头与 TLS SNI/证书钉扎），且在查地址前即检查 `cancel_flag` 与期限；补合成不可解析域名 + `connect_ip=127.0.0.1` 与预取消立即返回回归测试。
2. `[中]` Codex — `pairing.c` 锁内重读忽略 `ferror()` 可能写回残缺信任库：**照做**。抽取 `lume_ml_trust_store_load_stream` 严检每次 `fgets` 后 `ferror()` 及 `fclose()` 错误，出错时清空并返回错误拒绝写回；补 `funopen`/`fopencookie` 半途 `EIO` 故障注入与权限异常测试。
- **验证**：macOS Plain 9/9 + Live 9/9、ubuntu Linux GCC Plain + Live ASan/UBSan 9/9 PASS、`verify_contracts.py` 与干净归档 `audit-public.sh` PASS。

### PR `#159`（`07ca6321` → `94bef845`，修复提交 `75732d5` + 纯追加基线同步 `94bef845`）
1. `[中]`-1 Google 席 — 静默半开 TCP 断链导致 UHID 按键卡死数分钟：**照做**。`box/scrcpy/src/main.c` `hub_pipe` 模式新增 2000 ms（`LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS`）单调读活性超时，超时即跳 `cleanup` 释键毁 UHID；`hub/cmd/lumehub/scrcpy.go` `scrcpyOutput.Write` 写失败立即关连接并 `cancel()`；补 `test_idle_reclaim.c` 与 `scrcpy_test.go` 回归测试。
2. `[中]`-2 Google 席 — `ScrcpyConsent.Serve` 泄漏 5 分钟读协程及 `Gateway.serveSource` defer 顺序逃逸：`Gateway.Close()`：**照做**。`ScrcpyConsent.Serve` 所有出口先设即时超时、关连接并 `<-done` 回收读协程；`Gateway.serveSource` 调换 defer 顺序确保先 `conn.Close()` 再 `g.untrack(conn)`；补 `scrcpy_test.go` 与 `scrcpy_gateway_test.go` 拒绝/关停无逃逸单测。
3. `[小]`-1/2/3/4/5b Google 席：**照做**。`cmd.Cancel` 补 `SIGTERM`（Windows `os.Interrupt`）；`LUME_SCRCPY_BUS_LINE_MAX` 扩至 `8192`；`lume_lau1_gop_queue_pause` 补空指针保护；`OpenScrcpy` 握手超时放宽至 2500 ms；`--identity` 拼错先 `Lstat` 拦截不静默建私钥。
4. `[小]`-5a Google 席（`lumehub watch` 接 `OnSourceRequest`）：**记下**。属非阻塞事件订阅增强，留待后续单列。
- **验证**：`hub/` `go test -race ./...` PASS、3 平台 Go 交叉编译 PASS、macOS + ubuntu Linux `box/scrcpy` C11 ASan/UBSan 7/7 PASS、`audit-public.sh` + `verify_contracts.py` PASS；`docs/log.tsv` 严格保留基线原序并纯追加。

### PR `#160`（`0d842663` → `f5d4aa27`）
1. `[中]` Codex — `NAK 5` 后首次 `RELEASE_ALL` 写失败丢失待解锁状态且读错误未区分：**照做**。新增持久化字段 `pending_nak_unlock`，收到 `NAK 5` 置 `true` 且仅在 `RELEASE_ALL` 真正写成功时清零，后续 `poll_replies`/`send_heartbeat`/`send_input` 在转发任何输入前先完成解锁重试；`binder_read_nonblock` 与 `poll_replies` 区分真 I/O 错误（`< 0`/`POLLERR`/`POLLHUP`/EOF）与无数据（`0`）；补模拟连续写失败重试与 `-EIO` 读错误测试。
- **验证**：macOS `box/capture` CTest ASan/UBSan 7/7 + Go `-race ./internal/esphid/...` PASS、`audit-public.sh` + `verify_contracts.py` PASS。

### PR `#162`（`63f98569` → `86a9294f`）
1. `[中]` Codex — 早期连接超时或 DTLS 后普通断线误计入全局 PIN 指数退避：**照做**。在 `check_pin()` 校验失败时（发送响应前即置位，防断 TCP 绕过）置 `s->pin_mismatch = true`，仅 `pin_mismatch` 计入单 IP + 全局指数退避（至 1 h）；未提交 PIN 的超时改走短时有界单 IP 冷却（上限 30 s）不锁其他设备；正常断线/取消不计退避。补「3 次 DTLS 后普通断线不阻断另一 IP 配对」回环回归测试，并同步更新 `box/miracast/README.md`（说明 Claude `[小]` 项退避取舍；因回环测试要求正常退出 `stderr` 为空且防日志刷屏，未在每次冷却拒连时刷 `stderr`）。
- **验证**：ubuntu OpenSSL 3.0.13 Gate OFF + Gate ON ASan/UBSan CTest 7/7 + `--self-test` PASS、`audit-public.sh` + `verify_contracts.py` PASS。
