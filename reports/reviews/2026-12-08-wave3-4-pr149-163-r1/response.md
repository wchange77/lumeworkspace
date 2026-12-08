<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Round-1 Cross-House Review Response & Disposition (PR #149–#163)

- **Date**: 2026-12-08
- **Author of Round-1 Fixes**: Google / Gemini（`mac·agy`）
- **Round-1 Reviewers**:
  - OpenAI / Codex 席（9 条 PR：`#149`、`#163`、`#152`、`#153`、`#154`、`#157`、`#158`、`#160`、`#162`）→ 详见 `codex-r1.md`
  - Anthropic / Claude 席（10 条 PR：`#150`、`#163`、`#151`、`#152`、`#155`、`#156`、`#159`、`#160`、`#161`、`#162`）→ 详见 `claude-r1.md`
- **Disposition Policy**: 全部 `[严重]`（1 项）与全部 `[中]`（25 项）一律 `照做` 并补回归测试；高价值 `[小]` 项同步 `照做`，保留原已过审 SHA 或已写明设计边界的 `[小]` 项归入 `记下` 并附理由。

---

## 1. 全线 15 条 PR 状态总览（Round-1 → Round-2）

| 批次 | PR | 分支 | R1 审查结论 | R1 SHA | R2 当前 HEAD SHA | 所需 R2 复审席位 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| v0.6.0 | `#149` | `fix/board-smoke-strict-f0` | Codex 需修改 | `28141f11` | `64cf8884a366014d574d5adc90a860f14f5d14f1` | Codex 复审（1 家） |
| v0.6.0 | `#150` | `fix/v060-hil-pin-and-3dof-jitter` | Claude 需修改 | `19567a36` | `d7e1f51fc7f1c903b02cd97b9301419a9a16743e` | Claude 复审（1 家） |
| v0.6.0 | `#163` | `fix/v060-android-hub-exclusive-renameat2` | **Codex 通过 + Claude 通过** | `2caeabd0` | `2caeabd0519ca0fa3647aeaa92a58e7f6818ced8` | **无需复审（2/2 已过，可先合）** |
| v0.6.1 | `#151` | `feat/v061-hub-manual-pairing-code` | **Claude 通过** | `9e2da1d7` | `9e2da1d7049a493f71fea1cbce65325d72fb44c5` | **无需复审（1/1 已过；合 `#150` 后解 `MainActivity.kt` 冲突再复核）** |
| v0.6.1 | `#152` | `feat/v061-airplay-pin-and-shipping-adb` | Codex 需修改 + Claude 需修改 | `4fb68815` | `df6b3e8775f2603f58182166b3649083c49ee51c` | Codex + Claude 复审（2 家） |
| v0.6.1 | `#153` | `feat/v061-pr35-imu-tuning` | Codex 需修改 | `b29c2774` | `9874b5ab451bdedfe84655fa4e9a8f11a2ee4a43` | Codex 复审（1 家） |
| v0.6.1 | `#154` | `feat/v061-win-desktop-pr35-port`（base `#156`） | Codex 需修改（1 严重） | `96b7343b` | `55c72310e7e30296af18dc43558f21521f043f5c` | Codex 复审（建议加 Claude 2 家核验安装器升级路径） |
| v0.6.1 | `#155` | `feat/v061-supplychain-ci-gates` | **Claude 通过** | `d1be54c7` | `d1be54c7b6dc92887f3721eda189c5fbe6646a7d` | **无需复审（1/1 已过；合 `#163` 后变基去重）** |
| v0.6.1 | `#156` | `feat/v061-win-desktop-hardening` | Claude 需修改 | `7338900f` | `0ce71c21dbd288d5ab213137f1af49f16aaa6d0f` | Claude 复审（Codex 原作者，仅审 Gemini 修复段可选） |
| v0.7.0 | `#157` | `feat/v070-android-audio` | Codex 需修改 | `278d5ba4` | `54f8c978b0c0cd434803c6d5b14b0e72f6719522` | Codex 复审（1 家；Claude 为原作者） |
| v0.7.0 | `#158` | `feat/v070-pc-to-box` | Codex 需修改 | `16761703` | `684e471639298018b906b98891bb534a8deb341a` | Codex 复审（2 家大改动；Claude 原作者，Gemini 修复段可由 Codex 审全量、另补非 Claude/非 Gemini 席位或按机主核定） |
| v0.7.0 | `#159` | `feat/v070-scrcpy-tls` | **Claude 通过（1/2）** | `07ca6321` | `07ca632118a5a2b78443845f6c4b016a370d61e6` | **需补第 2 家**（非 OpenAI、非 Anthropic：独立只读 Google/Gemini 席审 `07ca6321`） |
| v0.7.0 | `#160` | `feat/v070-esp-hid-hardening` | Codex 需修改 + Claude 需修改 | `6ae190c3` | `0d842663c5d7431cc69561dbc267f63ed1bbe340` | Claude 审全量 + Codex 审 Gemini 修复段（2 家） |
| v0.8.0 | `#161` | `feat/v080-linux-box-renderer` | Claude 需修改 | `2c31704f` | `356f3feca8063b7775bb7418b753577b85d8052e` | Claude 复审（1 家；Codex 为原作者） |
| v0.8.0 | `#162` | `feat/v080-miracast-mice-serve` | Codex 需修改 + Claude 需修改 | `d921baf5` | `63f985698ddecff1d659d2a62692ac15d957a8b9` | Claude 审全量 + Codex 审 Gemini 修复段（2 家） |

> 注：`#156`、`#157`、`#158`、`#160`、`#161` 在 R1 修复提交之上额外合入了基准分支 `integration/wave3-4-pre-hil`（`acf3034`）以解 `docs/log.tsv` 冲突并触发 GitHub CI（零业务代码差异）；`#159` 保持原过审 SHA `07ca6321` 未动。

---

## 2. 逐条处置明细

### PR `#149`（`28141f11` → `64cf8884`）
1. `[中]` Codex — `board_smoke.sh` 欠载字段漏 `<`：**照做**。接受 `<` 与 `*` 两种欠载标记；在 `tools/hil/test_hil_scripts.py` 补 `Server` 非零的部分欠载正例。
2. `[中]` Codex — MMAP 正例依赖人工构造帧位置字段：**照做**。采集 `dumpsys media.aaudio` 并按真实 Android 11 `MmapPlaybackThread` `Port Id` 关联 `media.aaudio` Shared/Exclusive 客户端进度（不恢复全局 HAL 延迟兜底），在 `tools/hil/test_hil_scripts.py` 补真实格式正反例。
- **验证**：`bash -n tools/hil/board_smoke.sh`、`test_hil_scripts.py` 14/14 PASS、`audit-public.sh` + `verify_contracts.py` PASS；GitHub CI 33/33 绿。

### PR `#150`（`19567a36` → `d7e1f51f`）
1. `[中]` Claude — `MainActivity.kt` AirPlay PIN 弹窗吞按键抬起致卡键：**照做**。弹窗显示时先调用 `releaseTransientInputFocus()`；仅拦截 `repeatCount == 0` 且 `!isCanceled` 的有效关闭按键，并对非关闭键放行 `ACTION_UP`。
2. `[中]` Claude — `UsbHidImuCodec.kt` 冷启动校准放大误差且被 25% 上限锁死：**照做**。新增 4 包稳定间隔预热（`CLOCK_CAL_STABLE_WARMUP_PACKETS = 4`）才锚定冷启动起点；超过 25% 步长上限被拒时，若连续两个观测窗口彼此误差 ≤ 10% 则自愈重校准。补 `UsbHidImuTest.kt` 回归测试。
3. `[小]` Claude（3 项）：**记下**。非阻塞体验细节，待 `#150` 盒旁实测及与 `#151` 合并解决 `MainActivity.kt` 层级时一并复核。
- **验证**：ubuntu Gradle `:app:testDebugUnitTest :app:testReleaseUnitTest` PASS、`audit-public.sh` + `verify_contracts.py` PASS；GitHub CI 33/33 绿。

### PR `#163`（`2caeabd0`，未改动）
1. `[小]` Codex — `atomic_test.go` 直接测试 `renameat2NoReplace` 成功与目标已存在路径：**记下**。本 PR 已获 Codex + Claude 双家「通过」，保持已过审 SHA `2caeabd0` 原样合并，避免反复重审；该补测项登记入后续 `hub/internal/persist` 单元测试补强。
2. `[小]` Claude（2 项）：**记下**。同上，不阻塞合并。
- **验证**：GitHub CI 33/33 绿。

### PR `#151`（`9e2da1d7`，未改动）
1. `[小]` Claude（4 项）：**记下**。Claude 席已判「通过」，保持原过审 SHA；合 `#150` 后解 `MainActivity.kt` 冲突时复核弹窗优先级与按键路径。
- **验证**：GitHub CI 37/37 绿。

### PR `#152`（`4fb68815` → `df6b3e87`）
1. `[中]` Codex + `[小]` Claude — `board_smoke.sh` 序列号无冒号误判 USB / 漏无线调试 TLS：**照做**。通过 `adb devices -l` 严格核验 `usb:` 传输字段（无法确认即 fail-closed）、显式拒绝 mDNS 无线序列号，并核查 `persist.adb.tls_server.enable` / `service.adb.tls.port` / `settings get global adb_wifi_enabled`。
2. `[中]` Codex — `board_smoke.sh` `ss`/`netstat` 漏具体 IPv6 `:5555`：**照做**。拆出 `Local Address` 列后以 `rsplit(":", 1)` 精确取端口，并在 `test_hil_scripts.py` 补非通配 IPv6（含 link-local `%wlan0`）反例。
3. `[中]` Codex — `0002-uxplay-preauth-hardening.patch` 仅 `register_check` 才开 5 秒保护：**照做**。改为 `if (raop->use_pin)` 即在 `/pair-verify` M1 成功后启动有上限的保护窗口，补 `newly_paired_verify_hold_survives_bystander` 回归测试。
4. `[中]` Claude — 换源地址轮换压爆 16 槽退避表、全局 8 s 上限不够及 README 失实：**照做**。移除全局 8 s 封顶（全局指数退避翻倍至 3600 s，单对端 2..3600 s）；原生 IPv6 按 `/64` 归桶（保留 IPv4 与 IPv4-mapped IPv6 精确匹配）；同步修正 `box/airplay/README.md` 并补 `pin_backoff_global_doubles_past_8s`。
- **验证**：`test_hil_scripts.py` 16/16 PASS；ubuntu ASan/UBSan `test_airplay_preauth` 31/31 + `test_lau1_frame` PASS；GitHub CI 33/33 绿。

### PR `#153`（`b29c2774` → `9874b5ab`）
1. `[中]` Codex — `lume_direct_imu_encode_report` 接受非 `ACCEL_GYRO` 配置越界写入：**照做**。入口前校验 profile 必须为 `ACCEL_GYRO`，拒绝 Q30 配置并补负例测试。
2. `[中]` Codex — 断流看门狗起算晚且无限阻塞读取：**照做**。改为从 `lume_direct_imu_connect()` 起算，每次 `read_report` 超时按剩余期限封顶，补「从未收到首包触发重开」测试。
3. `[中]` Codex — 重开后沿用旧四元数导致角速度脉冲与预测突跳：**照做**。重开重置 `has_prev_quat` / `one_euro_init` / `drift_has_anchor` 并标记 `stream_restarted`，首包保 `seq`/`sensor_ts_ns` 单调且重建差分与滤波基线。
4. `[中]` Codex — 先回正后滤波打破 15 ms 回正约定：**照做**。改为先做 1-Euro 滤波再应用回正偏移，`request_recenter` 取 `conj(filtered_orientation)`，补实际发布姿态断言。
- **验证**：macOS CMake CTest ASan/UBSan 3/3 PASS；GitHub CI 33/33 绿。

### PR `#155`（`d1be54c7`，未改动）
1. `[小]` Claude（2 项）：**记下**。Claude 席已判「通过」，保持原过审 SHA；待 `#163` 合入后变基移除重复提交。
- **验证**：GitHub CI 33/33 绿。

### PR `#156`（`7338900f` → `0ce71c21`）
1. `[中]` Claude — 恢复失败时每 ~35 s 无限重试且虚拟屏撤不掉：**照做**。在 `vdd_mit_recovery.h` / `desktop_extensions.py` 增加有界指数退避 `RecoveryRetryState`（最多 5 次，30 s → 480 s）；Stage 1 在确认真实物理主屏已亮时允许继续禁用 MttVDD（无物理主屏活跃时严禁禁用）；`display_topology_win.h` 恢复校验对被恢复目标的刷新率微小四舍五入（≤ 1.0 Hz）与非重叠副屏坐标微调给容差。
2. `[小]` Claude（3 项）：**记下**。不阻塞合并，后续按需优化。
- **验证**：C++17 ASan/UBSan `vdd_mit_test` + `display_topology_test` PASS、`desktop/scripts` 84 项 + `tools` 94 项 PASS；GitHub CI `CI Gate` 与 MSVC x64 已绿（33/37 通过、0 失败，仅余 4 项跨平台打包收尾）。

### PR `#154`（`96b7343b` → `55c72310`，base `#156`）
1. `[严重]` Codex — 升级安装前 `ExecWait` 调旧 EXE `--restore-displays` 卡死在旧版 GUI：**照做**。所有对已有 `$INSTDIR\lumeworkspace.exe` 的调用必须经时间戳绑定的能力标记 `$INSTDIR\lume-display-recovery.cap` 门控，绝不执行无标记旧版 EXE；升级恢复改为文件复制完成后调用**新安装的 EXE**，补旧版→新版升级回归测试。
2. `[中]` Codex — `SetDisplayConfig` 刷新率回退设 `0/0` 未清 `scanLineOrdering`：**照做**。`ClearRefreshForFallback` 同步将 `scanLineOrdering` 置为 `DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED`，并新增直接验证调用参数的单元测试（同时修复测试辅助结构体作用域以通过 MSVC C++17/C++20 `/W4 /WX`）。
3. `[中]` Codex — 回退清掉不在快照中的独立物理屏刷新率且事后未严校：**照做**。非快照独立物理屏（`!is_restored`）置 `preserve = true` 免受回退改写，且校验采用 `RefreshMatchMode::kExact`。
4. `[小]` Codex — 250 ms 后再次移动可能撤销用户拖动或误操作已复用 HWND：**照做**。`window_rescue_win.h` 核对 `WindowIdentity`（`IsWindow` + PID/TID + 窗口类名），且窗口已落在任一活跃物理屏安全工作区时不再二次移动。
- **验证**：C++17/C++20 `-Wall -Wextra -Werror -Wpedantic` ASan/UBSan `display_topology_test` PASS、`desktop/scripts` 93 项 + `tools` 94 项 PASS；GitHub CI MSVC x64 等 31/36 已绿（0 失败，仅余 TLA+ 与 4 项跨平台打包收尾）。

### PR `#157`（`278d5ba4` → `54f8c978`）
1. `[中]` Codex — `laf1_ingress.c` 启动误删活监听且旧实例退出误删新实例入口：**照做**。启动前非阻塞 `connect()` 探测同名套接字（仅 `ECONNREFUSED` 死套接字允许清理，活监听返回 `LUME_AUDIO_ERR_EXISTS`），记录绑定 `(dev, ino)` 仅允许清理自身 inode，补同路径双启动测试。
2. `[中]` Codex — 撤销许可后仍可能按旧许可发帧且断开不清已排队 PCM：**照做**。`lume_airplay.c` 在 `audio_mu` 内复核 `stop`、`active_epoch` 与 `media_admitted` 并在会话重置时清空队列；新增 `lume_audio_bus_flush_tile()` 在 `laf1_ingress.c` `close_client()` 时立即丢弃该 tile 未播 PCM。
3. `[中]` Codex — `backend_aaudio.c` / `box_audio_jni.c` 忽略等待结果与状态即宣告成功：**照做**。严校 `AAudioStream_waitForStateChange` 返回码、`next == STARTED` 与 CAS 结果，`box_audio_jni.c` 确认 `!needs_restart` 后才开放入口并计数重开成功。
- **验证**：`box/audio` ASan/UBSan 6/6、ubuntu `test_box_audio` LSan/ASan/UBSan PASS、`test_airplay_audio` / `test_airplay_preauth` PASS；GitHub CI 31/32 已绿（0 失败，仅余 Android 模拟器 HIL 收尾）。

### PR `#158`（`16761703` → `684e4716`）
1. `[中]` Codex — 信任库主机 ID 来自未认证 HTTP 且运行时未核对 HTTPS ID：**照做**。`gamestream.c` 改为仅从证书钉扎后的 HTTPS `/serverinfo` 保存 `unique_id`/`hostname`，`runtime.c` 核对 `info.unique_id == trusted.host_id` 不一致即拒（`host_id_mismatch`）。
2. `[中]` Codex — 配对等待输 PIN 期间并发 `--forget` 被旧快照覆盖：**照做**。`pairing.c`/`cli_pair.c` 经 `O_NOFOLLOW` 状态目录 fd 持 `flock`（读 `LOCK_SH` / 改 `LOCK_EX` 重读+仅改目标项+原子 `renameat`+`fsync`）。
3. `[中]` Codex — 首次启动并发创建身份导致私钥与证书不匹配：**照做**。`gs_identity.c` 在 `flock(LOCK_EX)` 下串行化加载/生成，`client.crt` 改名失败时回滚清理 `client.key`，补双进程首次启动测试。
4. `[中]` Codex — 退出未取消阻塞中的 HTTPS `launch`/`resume`：**照做**。将 `cancel_flag` 透传至 `gamestream.c` / `gs_http.c` / `runtime.c`，取消后立即中止且不再连接串流后端。
- **验证**：macOS Live 9/9 + Pair 9/9 + ubuntu Linux 9/9 ASan/UBSan PASS；GitHub CI Moonlight 与 MSVC 等 29/32 已绿（0 失败，仅余 Android 模拟器/Host 与 TLA+ 收尾）。

### PR `#159`（`07ca6321`，未改动）
1. `[小]` Claude（3 项）：**记下**。Claude 席已判「通过」（1/2），保持原过审 SHA 供第 2 家独立复核；3 项体验边界记录为后续优化。
- **验证**：GitHub CI 33/33 绿（与基线仅 `docs/log.tsv` 追加冲突，留待合并时纯追加解决）。

### PR `#160`（`6ae190c3` → `0d842663`）
1. `[中]` Codex — Go `esphid/bridge.go` 在加固固件上仍补发旧模式松键导致双键误松再按：**照做**。移除过时的 `relButtons` 补发逻辑，补 `TestBridgeRelToAbsButtonReleaseDoesNotEmitExtraRelReport`。
2. `[中]` Claude — `box/capture` 对 ESP-HID UART 只写不读，收到 `NAK 5` 不发 `RELEASE_ALL` 解锁：**照做**。在 `esp_hid_binder.c` / `main_capture.c` 新增非阻塞 `lume_capture_esp_hid_poll_replies()` 解析回复帧，遇 `LUME_EHID_NAK_NOT_READY`（NAK 5）立即下发 `RELEASE_ALL`，补真实 POSIX PTY 回归测试。
3. `[小]` Claude — 3 线 UART 帧损坏不回 NAK：**记下**。属于硬件无回传线的物理约束，已记录。
- **验证**：Go `hub` `-race ./...` PASS；macOS `box/capture` 7/7 + ubuntu `box/capture` 7/7 + `hw/esp-hid` 2/2 ASan/UBSan PASS；GitHub CI Go/ESP-HID/Capture 等 30/32 已绿（0 失败，仅余 Android 模拟器与 Fuzz 收尾）。

### PR `#161`（`2c31704f` → `356f3fec`）
1. `[中]` Claude — 单瓦片下线调用 `quiesce()` → `Kms::clear()` 清空全部纹理并闪黑屏：**照做**。`Output::wait_idle()` 改为无清屏动作，新增定向 `drop_tile_texture(tile_id)` 仅释放下线瓦片纹理，完整 `clear()` 移至会话退出，补静止瓦片存活单测。
2. `[小]` Claude — `decoder.c`/`session.c` 将 `AVERROR(EAGAIN)` 误判为解码错误：**照做**。遇 `EAGAIN` 先循环取空已解码帧再重试送包一次，补单测。
- **验证**：ubuntu `cargo test --workspace --all-features`（43+1+2，含 KMS `-Werror`）、默认特性（40+1+2）、`--self-test` nuc/rk3588 PASS；GitHub CI Rust KMS/Linux 虚拟硬件等 31/32 已绿（0 失败，仅余 Android 模拟器 HIL 收尾）。

### PR `#162`（`d921baf5` → `63f98569`）
1. `[中]` Claude — Miracast PIN 猜错与等待超时无退避，可暴力猜且可长期霸占接收位：**照做**。`serve.c` 新增单 IP（16 槽 LRU）与全局指数退避（2 s..3600 s），在 `accept_source()` 阶段于 DTLS/生成新 PIN 之前拦截，补回环测试。
2. `[中]` Codex — `tools/e2e_real` M6 宣告 19000 与实际发送端口不符且未核源端口：**照做**。预绑定 RTP 发送 UDP 套接字并以实际绑定端口回复 M6，在 `real_miracast_adapter.c` / `run_real_adapters_e2e.py` `recvfrom()` 核验源端口。
3. `[中]` Codex — `protocol_peers.py` LPCM PES 缺 WFD Table 106 两个 `0xFF` 填充字节：**照做**。PTS 后补 `0xFF 0xFF`，同步更新 `header_data_length=0x07`、`pes_len=0x078E` 并加完整包头断言。
4. `[小]` Codex — `mice_dtls_peer.py` 半初始化泄漏与 `recv(4096)` 忽略截断：**照做**。异常分支释放已分配 `SSL`/`SSL_CTX` 并改用 `recvmsg` 检测 `MSG_TRUNC` / 超长数据报，补单测。
5. `[小]` Claude — 丢包不发 M13 请求关键帧：**记下**。`box/miracast/README.md:39` 已显式说明此设计边界，留待 v0.8.x 优化。
- **验证**：ubuntu OpenSSL 3.0.13 ASan/UBSan Gate OFF + Gate ON CTest 7/7 + `e2e_real` 6/6 PASS；GitHub CI **33/33 绿**。
