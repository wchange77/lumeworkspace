<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Round-2 Cross-House Review — OpenAI / Codex Seat (8 PRs)

- **Reviewer Vendor / Seat**: OpenAI / Codex（严格只读静态复审；未写盘、未拉取/切换、未构建/跑测、未接触设备）
- **Date**: 2026-12-08
- **Overall Result**: 8 条远端 HEAD 全部一致；**`#152` 通过**，`#154` 上轮 `[严重]` 升级卡死问题已关闭，无新 `[严重]`；其余 7 条共留 9 项 `[中]` 与 1 项 `[小]` 需修改（`#160`、`#162` 仅复审指定 Gemini 修复段；末尾合并提交 `#157`/`#158`/`#160`/`#154` 经核对无业务代码变更）。

---

## 逐 PR 结论与剩余问题

### PR `#149`（`64cf8884a366014d574d5adc90a860f14f5d14f1`）— 需修改
- 已关闭：`FAST` track `<` 部分欠载；共享 MMAP 按端口关联且未恢复全局 HAL 延迟兜底。
- 剩余问题：
  1. `[中]` `tools/hil/board_smoke.sh:730–742、794–802`：独占 MMAP 端点 `port handle` 与应用活跃轨道 `Port Id` 在 Android 11（`Threads.cpp#8818`）并非同一值，应通过同一播放线程关联端点进度与目标 PID 活跃轨道，并用两个不同端口补正例。

### PR `#152`（`df6b3e8775f2603f58182166b3649083c49ee51c`）— **通过**
- 上轮 3 项 `[中]` 全部关闭。
- 新 `[小]`：`0002-uxplay-preauth-hardening.patch:472–477、583–588` 与 `test_airplay_preauth.c:1205–1209` 计时截到整秒，跨秒边界时首次退避可能短于 1 s（不阻塞合并）。

### PR `#153`（`9874b5ab451bdedfe84655fa4e9a8f11a2ee4a43`）— 需修改
- 已关闭：Q30 编码拒收、看门狗自打开起算、重开重建基线。
- 剩余问题：
  1. `[中]` `direct/src/lume_direct_imu.c:1497–1503、1552–1576`；`direct/tests/test_direct_imu.c:662–682`：急转刚停就回正时偏置取了滞后滤波姿态，滤波器继续追赶导致 12 ms 后偏离中心并漂移。应使用不再追赶旧运动的同一姿态基线，补「转头刚停就回正」及后续帧断言。

### PR `#154`（`55c72310e7e30296af18dc43558f21521f043f5c`）— 需修改
- 已关闭：**`[严重]` 旧版升级卡死**、`SetDisplayConfig` 回退同清 `scanLineOrdering=UNSPECIFIED`。
- 剩余问题：
  1. `[中]` `desktop/extensions/display_topology_win.h:336–350、1402–1412、1335–1342、1967–1971`：快照内所有物理屏均被标为可回退，导致单屏失败时清掉快照内其他未变化物理屏刷新率且事后放宽验收。应按实际需变更路径构造回退掩码，保留未变化屏严格验收。
  2. `[小]` `desktop/extensions/window_rescue_win.h:197–228、352–370`：250 ms 复核要求整窗被单一工作区完全包含，严于初次规划的可达判据，跨双屏但标题栏可达的拖动仍会被拉回；应复用可达判据。

### PR `#157`（`54f8c978b0c0cd434803c6d5b14b0e72f6719522`）— 需修改
- 已关闭：AAudio 严校等待结果与 `STARTED` 状态。
- 剩余问题：
  1. `[中]` `box/audio/src/laf1_ingress.c:156–169、290–313、351–367、392–405`：用真 `connect()` 探测会触发活监听 `accept()` 并踢掉正在播放的发送端，且 `bind` 后 `listen` 前存在竞态。应改用同路径独占所有权锁串行化建/删，不用数据连接探测。
  2. `[中]` `box/airplay/lume_airplay.c:1174–1197、1339–1365、1397–1404`：开放模式断连时 `reset_client_consent` 立即重设 `media_admitted=true`，而 UxPlay 在通知 `conn_destroy` 之后才停止旧 RTP 线程（`raop.c:552-572`），迟到旧回调可拿到新代次并重开音频连接。应先禁发、等旧生产者停稳终清后再放行新会话。

### PR `#158`（`684e471639298018b906b98891bb534a8deb341a`）— 需修改
- 已关闭：证书钉扎 HTTPS 主机 ID、跨进程目录锁 RMW、身份创建串行化。
- 剩余问题：
  1. `[中]` `box/moonlight/src/gs_http.c:326–349`、`runtime.c:867–881`：`launch`/`resume` 仍调用阻塞 `getaddrinfo()`，返回后才查取消与期限；应复用已校验证书的数值地址或将解析纳入可取消期限。
  2. `[中]` `box/moonlight/src/pairing.c:227–282、436–461、493–513`：锁内重读把读错误当作正常 EOF，残缺名单可能写回删掉无关主机；需检查 `ferror()` 并禁止错误时写回。

### PR `#160`（`0d842663c5d7431cc69561dbc267f63ed1bbe340`，仅审 Gemini 修复段）— 需修改
- 已关闭：Go `esphid/bridge.go` 去掉多余相对按钮补发并补 `Bridge.Input` 回归测试。
- 新发现：
  1. `[中]` `box/capture/src/esp_hid_binder.c:627–659、763–787`、`main_capture.c:680–684`：读到 `NAK 5` 后若首次 `RELEASE_ALL` 写失败，回复已被消费却未保留待解锁状态，后续输入可能继续被丢；应持久保留待解锁状态到写成功为止并在转发新输入前重试，并区分串口真读错误与无数据。

### PR `#162`（`63f985698ddecff1d659d2a62692ac15d957a8b9`，仅审 Gemini 修复段）— 需修改
- 已关闭：M6/RTP 预绑定与源端口校验、Table 106 LPCM PES 两字节 `0xFF` 填充与长度更新、DTLS 夹具异常清理与截断检测。
- 新发现：
  1. `[中]` `box/miracast/src/serve.c:205–212、260–265、380–412、743–746、829–834`：未提交 PIN 的早期超时或 DTLS 后普通断线也会计入全局 PIN 失败，网络波动或用户取消可能锁死其他正常设备；应仅将真实校验不匹配的 PIN 计入全局指数退避，握手超时改走短时单来源限制。
