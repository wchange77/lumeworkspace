<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Round-1 Cross-House Review — OpenAI / Codex Seat (Batches 1–4, 9 PRs)

- **Reviewer Vendor / Seat**: OpenAI / Codex（只读静态审查；未修改文件、未重跑测试、未接触设备）
- **Reviewed Scope**: `wchange77/lumeworkspace` Batches 1–4 共 9 条 PR（`#149`、`#163`、`#152`、`#153`、`#154`、`#157`、`#158`、`#160`、`#162`；其中 `#160`、`#162` 仅审指定 Google/Gemini 补丁范围）
- **Date**: 2026-12-08
- **Overall Result**: `#163` 通过，其余 8 条需修改；1 条 `[严重]`（`#154`）、19 条 `[中]`、3 条 `[小]`。

---

## 第 1 批：v0.6.0

### PR #149（OpenAI / Codex 席）
- **核对 SHA**：`28141f1136ecdb00629ee354c6eba8c2784dadcc`（一致）
- **问题清单**：
  1. `[中]` `tools/hil/board_smoke.sh:708–731`：欠载字段只接受 `*`，漏掉 Android 11 AudioFlinger（`services/audioflinger/Tracks.cpp#708`）用 `<` 表示部分欠载的情况。有效的 F1 S 轨道即使已有播放进度也会被拒绝。接受 `<`，并补一个 Server 非零的部分欠载正例。
  2. `[中]` `tools/hil/board_smoke.sh:674–679、761–772`：去掉全局延迟兜底是对的，但现有 MMAP 正例依赖人工构造的帧位置字段，标准 Android 11 的 MMAP 客户端表（`services/audioflinger/Tracks.cpp#2790`）不提供该字段。只走 MMAP 的正常播放也可能过不了。接入能关联到目标流的进度证据，并补真实输出正例，不恢复全局延迟兜底。
- **结论**：需修改

### PR #163（OpenAI / Codex 席）
- **核对 SHA**：`2caeabd0519ca0fa3647aeaa92a58e7f6818ced8`（一致）
- **问题清单**：
  1. `[小]` `hub/internal/persist/atomic_test.go:152–185`：现有测试只验证发布结果；即使错误退回硬链接，Linux CI 也可能通过，测不出 Android 所需的系统调用路径是否失效。在已知支持 `RENAME_NOREPLACE` 的 Linux 文件系统上直接测试 `renameat2NoReplace` 的成功发布和目标已存在两条路径。
- **结论**：通过

---

## 第 2 批：v0.6.1

### PR #152（OpenAI / Codex 席）
- **核对 SHA**：`4fb6881521e0c878c9f884a83f12dad72632bcb8`（一致）
- **问题清单**：
  1. `[中]` `tools/hil/board_smoke.sh:446–449、609–630`：序列号不含冒号不代表 USB。Android 无线调试可以使用无冒号的 mDNS 序列号和随机端口，出货门禁会漏检。核实实际连接类型，并确认无线调试 TLS 服务已关闭；无法确认时不判通过。
  2. `[中]` `tools/hil/board_smoke.sh:643–662`：`ss` 正则接受 `[::]:5555`，却漏掉绑定到具体 IPv6 地址的 `:5555` 监听。应从本地地址列单独解析端口，并补非通配 IPv6 反例。
  3. `[中]` `box/airplay/patches/0002-uxplay-preauth-hardening.patch:1007–1015`：五秒保护只在 `register_check` 为真时开启，漏掉已完成 PIN 配对、但初始保护已经到期的连接。旁路 `OPTIONS` 仍能在验证两步之间挤掉它。PIN 模式下第一步握手成功后就应尝试启动有上限的保护，并补此时序的回归测试。
- **结论**：需修改

### PR #153（OpenAI / Codex 席）
- **核对 SHA**：`b29c2774ff062602627fccbc079386d2a8b478b3`（一致）
- **问题清单**：
  1. `[中]` `direct/src/lume_direct_imu.c:374–402、962–1003`：Q30 配置不校验加速度和陀螺偏移，旧编码函数却接受该配置并按这些偏移写入，可能越界。旧编码入口应在写入前拒绝非 `ACCEL_GYRO` 配置。
  2. `[中]` `direct/src/lume_direct_imu.c:1432–1436、1973–2009`：看门狗从第一次空读结束才计时；无限等待会让重开逻辑根本不执行。从打开设备时计时，并用剩余期限限制单次读取，补从未收到首包的测试。
  3. `[中]` `direct/src/lume_direct_imu.c:1620–1639、1844–1855`：重开后既沿用上一帧四元数，又把断流间隔压成一个采样周期。断流期间的转头会被算成瞬时高速转动，预测画面突跳。保留序号单调性，但用恢复后的首帧重建差分和滤波基线。
  4. `[中]` `direct/src/lume_direct_imu.c:1533–1561`：滤波在回正之后执行，可能已报告回正而姿态仍没归中，打破 15 ms 约定。先滤波再回正，使用同一姿态基准，并测试实际发布的姿态。
- **结论**：需修改

### PR #154（OpenAI / Codex 席）
- **核对 SHA**：`96b7343b19ca4b46f55777173dc431702568c0ce`（一致）
- **问题清单**：
  1. `[严重]` `desktop/scripts/desktop_branding.py:102–114、197–216`：覆盖文件前，安装器用 `ExecWait` 调旧 EXE 的新参数 `--restore-displays`。没有更新器维护标记时，旧版入口会启动 GUI，安装器一直等到 GUI 退出。不执行旧 EXE 就先确认其能力；不支持时跳过，或使用新安装器自带的恢复工具。补旧版到新版的升级回归。
  2. `[中]` `desktop/extensions/display_topology_win.h:1749–1753、1782–1803`：刷新率回退设成 `0/0`，却保留原扫描顺序，Win32 `SetDisplayConfig` 会拒绝这种组合。回退时同时把扫描顺序设为 `DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED`，并验证实际调用参数。
  3. `[中]` `desktop/extensions/display_topology_win.h:1313–1341、1726–1733、1782–1792`：回退会清掉不在恢复快照中的独立物理屏刷新率，事后又不校验刷新率，可能把正常屏幕降频却报告成功。只放宽需要回退的目标，并严格核对其他屏幕。
  4. `[小]` `desktop/extensions/window_rescue_win.h:313–324、526–532`：等待 250 ms 后，位置不同就再次移动，可能撤销用户已完成的拖动；窗口句柄也可能已被复用。二次移动前核对窗口身份，已安全可见就不再移动。
- **结论**：需修改

---

## 第 3 批：v0.7.0

### PR #157（OpenAI / Codex 席）
- **核对 SHA**：`278d5ba44bcf96366d4d0b879d19a863473e4b83`（一致）
- **问题清单**：
  1. `[中]` `box/audio/src/laf1_ingress.c:270–276、309–319`：启动会删除仍在监听的同名套接字，旧实例停止时又会删除新实例的入口。Activity 生命周期重叠时，句柄有效但发送端无法重连。拒绝替换活监听，停止只清理自己绑定的入口，并补同路径双启动测试。
  2. `[中]` `box/airplay/lume_airplay.c:950–971、1174–1190`；`box/audio/src/laf1_ingress.c:137–163`：回调在拿锁前读取许可，撤销后仍可能按旧许可发帧；接收端断开也不清已排队的 PCM。混音模式可能继续播放已撤销会话的声音。在发送锁内复核许可及会话代次，并在撤销或切换时丢弃旧会话未播帧。
  3. `[中]` `box/audio/src/backend_aaudio.c:296–312`；`box/android/jni/box_audio_jni.c:86–95、210–213`：忽略 AAudio 等待结果和最终状态，未进入 `STARTED` 也可能开放入口或记录重开成功。只在实际启动后报告成功，将超时和断开交给失败／重试路径。
- **结论**：需修改

### PR #158（OpenAI / Codex 席）
- **核对 SHA**：`16761703989327f6fdd5f10825a3315b210963e4`（一致）
- **问题清单**：
  1. `[中]` `box/moonlight/src/gamestream.c:490–495、655–687`；`box/moonlight/src/runtime.c:413–425、515–525`：证书虽经过校验，写入信任库的主机 ID 却来自未认证 HTTP；运行时也不核对 HTTPS 返回的 ID，可能把正确证书绑到错误身份上。从已校验证书的 HTTPS 连接保存 ID，运行时不一致就拒绝向 Hub 申请接入。
  2. `[中]` `box/moonlight/src/cli_pair.c:147–162、192–198`；`box/moonlight/src/pairing.c:432–434、452–463`：配对等待输 PIN 期间，另一个进程完成的 `--forget` 会被配对前读入的旧快照覆盖，已撤销条目可能恢复。更新时持同一把跨进程锁，重读并只修改目标条目。
  3. `[中]` `box/moonlight/src/gs_identity.c:190–209、314–325`：首次启动并发检查后，两个进程能分别覆盖发布私钥和证书，留下不匹配的一对。串行化同目录的身份读取和创建，或原子发布完整身份；补双进程首次启动测试。
  4. `[中]` `box/moonlight/src/runtime.c:839–852`；`box/moonlight/src/gamestream.c:382–386`：退出只中断串流后端，不取消正在等待的 HTTPS `launch`/`resume`，所以 QUIT 或 Hub 断开后仍会卡在清理。把取消信号传给请求，取消后不进入串流连接。
- **结论**：需修改

### PR #160（OpenAI / Codex 席，仅审指定 Gemini 补丁范围）
- **核对 SHA**：`6ae190c311689e67f55404602309f4b37626fb2f`（一致）
- **问题清单**：
  1. `[中]` `hub/internal/esphid/bridge.go:137–149`；`hw/esp-hid/src/lume_ehid_hid.c:84–124`：加固固件已在模式切换时释放旧报告上的按钮，但 Go 仍会按旧逻辑补发。相对模式按住双键，切到绝对模式再松开一键，另一键会被误松再按。对加固固件取消补发；如需兼容旧固件，按能力区分，并补经过 `Bridge.Input` 的回归测试。
- **结论**：需修改

---

## 第 4 批：v0.8.0

### PR #162（OpenAI / Codex 席，仅审指定 Gemini 补丁范围）
- **核对 SHA**：`d921baf53ab3bb454afe7e4355274b499a7e5e97`（一致）
- **问题清单**：
  1. `[中]` `tools/e2e_real/protocol_peers.py:359–366、564–566、612–617`；`box/miracast/src/serve.c:468–476`：M6 宣告 RTP 源端口 19000，实际发送端口却由系统分配。E2E 驱动不核对源端口，生产接收器会过滤，绿灯掩盖了差异。先绑定发送套接字，用实际端口回复 M6，并在 E2E 中核验。
  2. `[中]` `tools/e2e_real/protocol_peers.py:457–473`：LPCM 私有头正确，但完整 PES 缺 WFD Table 106 要求的两个填充字节。无 HDCP 时，头长应是 `0x07` 而非 `0x05`，包长应是 `0x078E` 而非 `0x078C`。在 PTS 后补两个 `0xFF`，同步更新两处长度并断言完整包头。
  3. `[小]` `box/miracast/tests/mice_dtls_peer.py:50–92、102–114`：UDP 夹具构造中途失败不会释放已分配的 `SSL_CTX` 和 `SSL`；`recv(4096)` 也不会报告数据报截断。清理半初始化资源，并显式检测、拒绝截断。
- **结论**：需修改
