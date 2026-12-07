<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-07 22:50 · 机器: mac · agent: agy
- **分支与主干**：`main`（`8daffde`）与草稿 PR `#107`（`integration/wave3-4-pre-hil` → `main`）仍保持合并冻结，未打 `v0.6.0` tag。PR `#148` 已合入 `integration/wave3-4-pre-hil`（`289b6cd`）；另有两份待跨家审 PR 指向 `integration/wave3-4-pre-hil`：**PR `#149`**（`fix/board-smoke-strict-f0`，CI 26/26 全绿）与 **PR `#150`**（`fix/v060-hil-pin-and-3dof-jitter`，HEAD `19567a3`，CI 27/27 全绿）。
- **无人值守 A 轨已落地并实机验收（PR `#150`，HEAD `19567a3`）**：
  1. **AirPlay PIN 眼镜不显示 + 预认证断连清空**：原实现仅把 4 位 PIN 写在侧边 `ScrollView` 第 `1849 px`（屏幕下沿 `805 px` 之外），且 `reduceAirPlayEvent` 在 `Connected`/`Disconnected` 上立即清空 `pinCode`（与 `0002` `PIN_LIFETIME=120s` 跨连接保活冲突）。已在 `StereoOverlayFrame` 内新增居中高对比 `airplayPinOverlay`（大号等宽数字 + 120 s 倒计时 + 返回键关闭，z-order 低于同意卡与 OSK），并在 `PIN_PROMPT` 期间跨预认证断连/重连保活 PIN（零改 `box/airplay` C 安全补丁）。RK3566 实机实测 `POST /pair-pin-start` → 断 TCP #1 → TCP #2 `GET /info` 断连全程居中可见，按返回键干净关闭无崩溃。
  2. **RK3566 3DoF 静止偶发抖动**：实机抓包定位三处根因——① 音频待机（`AudioHardwareTiny` 关设备）致 USB HID IMU 停顿 ~1.4 s，超过 `ImuStreamArbiter` 500 ms 超时后盒端内置 200 Hz `Invensense Gyroscope` 抢占 `HeadTracker`；② 佩戴微颤单样本 `≥0.035 rad/s` 破锁进 25 ms `predict_pose`，且 Kotlin `0.40 s` 静止窗慢于 Rust `0.25 s` 致双估计器互殴反拉；③ 900 kHz 硬件时钟 1 s 校准过慢在冷启期触发 `+501.93 ms` 重锚跳变。已在 `RenderHost`/`ExternalPoseBridge`/`UsbHidImuCodec` 落地：USB IMU `ACTIVE` 时停用内置 `ImuFeed` 并锁外部硬件优先级、25 ms 低通去尖峰 + `0.12 rad/s` 零延迟直通 + `0.20 s` 静止窗、250 ms 快速 900 kHz 校准。RK3566 实机 `dumpsys sensorservice` 已归零内置 `ImuFeed` 连接，USB IMU 500–505 Hz / `clk=900kHz` 稳态锁定。
- **本轮自动化验证**：Android `:app:testDebugUnitTest` & `:app:testReleaseUnitTest` 123/123 全绿、`box/airplay` ASan/UBSan `test_airplay_preauth` 24/24 绿、Rust `box/crates/pose`（含 15 分钟 `stationary_replay`）全绿、`audit-public.sh` & `verify_contracts.py` 全绿；固定 dev key（`-PlumeVersionName=0.6.0`）`adb install -r` 原位装上 RK3566，保留 USB 权限零弹窗，充电正常。
- **定位与前期决定**：本仓专注纯软件 + 系统自带投屏 + 离线直连 + 单 ESP32 反控；`android-release` secrets 与 `v*` tag 保护已就位；Hub 改为「眼镜出码手输」排进 v0.6.1；盒端声音（含 RK3566 `card 1` DP 音频路由）排进 v0.7.0 ①。

## 下一步
1. 用户回到盒旁后：① 用真 iPhone 走完 AirPlay PIN 输入与镜像；② 戴眼镜实测 3DoF 静止稳定性与转头跟手度（盒上已装好 PR `#150` 签名包，可直接测）。
2. 为 PR `#150`（仅 Android Kotlin，需 1 家非 Google 跨家审）与 PR `#149` 完成独立跨家审并等 CI 全绿后合入 `integration/wave3-4-pre-hil`，随后重跑 `Release Packages` 演练。
3. 补完 `docs/HIL_CHECKLIST.md` 剩余必选项（R1 扫码配对已按 21:18 决定暂记待改留 v0.6.1）：R2 菜单/OSK/FIFO、R4、L1–L4、I1 对抗/PIN、I2、W2、G1–G2、X1–X5、X7–X8、X10（软链机）、X11；签完再解除 `#107` 合并冻结、合 `main` 并打 `v0.6.0` tag。
4. **v0.6.1 / v0.7.0**：v0.6.1 先做 Hub 眼镜出码手输、AirPlay PIN 按地址计数、发货关网络 ADB、许可证离线白名单等；v0.7.0 ① 接通 `box/audio` 与 RK3566 `card 1` DP 放音。

## 待你决定
- **临时构建目录清理**（打 `v0.6.0` tag 后或现在）：本次在工作盘与共享盘产生了临时构建目录与诊断日志（尚未删除）；可选 A（推荐）留到 `v0.6.0` 实机验收并打 tag 后统一经 `kit-trash` 挪入待删区，或 B 现在即列清单挪入待删区。

## 卡点
- `#107`（→ `main`）按 `HIL_CHECKLIST.md` 规定在剩余必选真机项签核与 `#149`/`#150` 跨家审完成前保持冻结。
- PR `#150` 的真 iPhone 输码闭环与戴眼镜 3DoF 体感需用户回归后复核；本次无人状态已验证 RTSP `/pair-pin-start` → 断连重连 → 返回键隐藏与内置传感器解绑。
- 真实 `android-release` 签名路径要到首次打 `v0.6.0` tag 时才首次实跑；RK3566 DP 音频路由留待 v0.7.0 ①。
