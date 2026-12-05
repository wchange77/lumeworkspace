<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 真机硬件在环（HIL）一次性验收清单

> **许可协议**：`GPL-3.0-only` · **依据**：[`docs/BRINGUP_GUIDE.md`](./BRINGUP_GUIDE.md) 第 2.2 节、[`docs/OVERHAUL_PLAN.md`](./OVERHAUL_PLAN.md) 第 6 节、[`rtc/BENCHMARKS.md`](../rtc/BENCHMARKS.md)。
>
> **目标**：只列出**主机 CI、Android 模拟器与 Linux 虚拟硬件无法证明**的真机项；凡已在宿主机/虚拟环境验证通过的逻辑不再重复占用真机窗口。全部必选项通过并留存报告后，方可解除草稿 PR #107（`integration/wave3-4-pre-hil` → `main`）的合并冻结。

---

## 0. 已由主机 / 模拟器 / 虚拟硬件覆盖（本清单不重复执行）

| 已验证轨道 | 已覆盖内容 | 仍需真机证明的缺口 |
| :--- | :--- | :--- |
| **基线 CI 与双机 Readiness**（PR #107 28/28，mac 27/27，ubuntu 25/25） | Contracts 1–6 静态与 ABI 校验、C11/C++17 ASan/UBSan、Go `-race`、Rust `--all-features`、四平台桌面安装包构建与冒烟 | 真实设备硬件驱动、射频、时钟、光学与热稳定性 |
| **`rtc/` 并发与基线溯源**（PR #109） | 1-GOP shadow catch-up 与 recovery/hide 竞态（ASan/UBSan/TSan 14/14）、NDK arm64 发行编译（仅链接 5 个允许系统库） | `#87`/`#98`/`#109` 合并后在 RK3566 真实 `OMX.rk.video_decoder` 与 RK3588 `RKMPP` 上的硬件解码与热烤机复测 |
| **Android 模拟器 HIL**（PR #110） | 生产 arm64 Box APK 在 API 32 `ndk_translation` + SwiftShader Vulkan 下启动与 4 个原生库加载、Phase 2 `box/scrcpy` 锁屏虚拟屏投屏与 `source.evict` | 真实 RK3566 `adc-key*` 物理扫描码、真实 Mali Vulkan、真实 `AAudio` MMAP 硬件延迟、真实品牌手机 USB/无线 ADB 与 UHID 兼容 |
| **`hub/` 状态机 TLA+ 形式化验证**（PR #111） | 596 万状态穷举证明 3–6 槽上限、FIFO 顶出、`release_all` 先于 `evict`、双栅栏回收、CAS `base_rev`、拒绝授权不占槽 | 仅覆盖控制面逻辑；不含真实硬件句柄生命周期与物理网络恢复 |
| **Linux 虚拟硬件**（PR #112，`linuxvirt`） | Mesa lavapipe 着色器渲染、64 位 `input_event` HUD/OSK、`veth` 双 netns IPv4LL/mDNS、`dnsmasq`、`mac80211_hwsim`、`v4l2loopback` | 真实 `DRM/KMS` 物理输出、真实 `VA-API`/`RKMPP` `DMA-BUF` Vulkan 导入、真实 `rk_hdmirx`/UVC 热拔插、真实 5 GHz SoftAP 射频与物理 ESP32-S3 |
| **Fuzz & 30 分钟软件 Soak**（PR #113 + `tools/soak/`） | 8 个不可信网络 C 解析器 2.05 亿次 libFuzzer 零崩溃；多瓦片 ASan/LSan 故障注入与 `tc netem` 恢复 | RK3566 4 GB 内存 + 单 VPU 30 分钟真机硬件热稳定与真实网卡拔插重连 |

---

## 1. RK3566 Android 盒单次 ADB 会话验收（总计约 50–56 分钟）

> **执行顺序**：按 `R0 → R5` 顺序在**一次 USB ADB 连接**内一口气跑完。先做 `R0` 持久化 ADB，再跑冒烟、实体按键、硬件解码 30 分钟烤机、断网重连与 GPL §6 替换验证。准备变量：`SERIAL=<RK3566_SERIAL>`、`OUT_DIR=<可写结果目录>`（大产物避免放 `/tmp`）。

### R0. 会话预检与 ADB 持久化（~3 分钟）
- **设备**：RK3566 Android ARM64 盒（USB ADB 直连主机）+ 主机（macOS / Linux）
- **精确命令**（先演练再落盘；若已有预编译 `box/android/build/lumebox-android-arm64.apk` 可跳过第一条）：
  ```bash
  bash box/android/scripts/stage_native.sh --apk
  adb -s "$SERIAL" get-state
  bash tools/hil/rk3566_persist_adb.sh --dry-run --serial "$SERIAL" --pubkey ~/.android/adbkey.pub --port 5555
  bash tools/hil/rk3566_persist_adb.sh --serial "$SERIAL" --pubkey ~/.android/adbkey.pub --port 5555
  ```
- **通过阈值**：`/data` 可用空间 **≥ 512 MiB**；脚本返回 `0`；盒体重启一次后 USB 与 TCP `:5555` ADB 均自动在线，无需手工点授权。
- **预计耗时**：~3 分钟（若需现场编 APK 另加 ~2 分钟）。

### R1. 零触控冷启动、真实 `adc-key*` 扫描码与 `AAudio` MMAP 硬件通路（~3 分钟）
- **设备**：RK3566 盒（接显示器或眼镜，**不接外接键鼠**）
- **精确命令**（`--report` 依赖 PR #110 合入 `tools/hil/board_smoke.sh`）：
  ```bash
  mkdir -p "$OUT_DIR"
  bash tools/hil/board_smoke.sh \
    --serial "$SERIAL" \
    --apk box/android/build/lumebox-android-arm64.apk \
    --report "$OUT_DIR/rk3566-smoke-report.json"
  ```
- **通过阈值**：退出码 `0` 且 `$OUT_DIR/rk3566-smoke-report.json` 中 `status == "PASS"`；`data_free_mb ≥ 512`；首帧 `verdict == "valid_frame"`（非全黑、非绿屏）；真实 `AAudio/MMAP` 命中且 `latency_ms > 0`；自动探测到 `adc-key*` evdev 节点并完成全部 7 步原始 `sendevent`（`106/103/108/353/158 长按≥1s/139×2`）后应用 `PID` 不变、无 ANR/闪退。
- **预计耗时**：~3 分钟。

### R2. 真实物理按键全闭环操作（无键鼠，~5 分钟）
- **设备**：RK3566 盒（仅使用板载 `adc-key2s` 方向键 + `adc-keys` 功能键，禁止接键盘鼠标）
- **精确命令**（后台抓键码与 HUD 日志，同时手工按盒体实体键）：
  ```bash
  adb -s "$SERIAL" shell getevent -lt /dev/input/event* > "$OUT_DIR/rk3566-getevent.log" &
  GETEVENT_PID=$!
  adb -s "$SERIAL" logcat -v time -s LumeBox:I LumeHud:I > "$OUT_DIR/rk3566-hud.log" &
  LOGCAT_PID=$!
  # 手工实测：方向键切焦点 -> 确认进 TileControl -> 长按 Back ≥1s 退出并回收控制
  # -> 短按 Menu 走遍 6 项顶层菜单 + OSK 输入流地址 -> 接入第 4 路观察 FIFO 顶出提示
  # 完成后停止采集：
  kill "$GETEVENT_PID" "$LOGCAT_PID"
  ```
- **通过阈值**：全程零外接键鼠完成 `BoxNav ↔ TileControl` 切换、长按 `BACK ≥ 1 s` 立即回收控制并触发 `release_all`、HUD 6 项顶层菜单与 OSK 输入无连击/漏键、第 4 路接入触发 FIFO 自动顶出最早一路并弹出提示。
- **预计耗时**：~5 分钟。

### R3. RK3566 真实 `OMX.rk.video_decoder` 硬件解码复测：切屏恢复 + 30 分钟 4 路烤机（~35 分钟）
- **设备**：RK3566 盒（USB ADB）+ 主机（已装 Android NDK 与 `ffmpeg`）
- **精确命令**（在 `$OUT_DIR` 下生成闭 GOP 码流、交叉编译并推板，依次跑 H.264 恢复、H.265 热保留恢复与 30 分钟 4 路并发烤机）：
  ```bash
  bash rtc/tools/gen-test-streams.sh "$OUT_DIR/streams" 30
  cmake -S rtc -B "$OUT_DIR/build-rtc-android" \
    -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 -DCMAKE_BUILD_TYPE=Release
  cmake --build "$OUT_DIR/build-rtc-android" --target lume-rtc-devbench
  adb -s "$SERIAL" shell mkdir -p /data/local/tmp/lume
  adb -s "$SERIAL" push \
    "$OUT_DIR/build-rtc-android/lume-rtc-devbench" \
    "$OUT_DIR/build-rtc-android/liblume_rtc.so" \
    "$OUT_DIR/streams/focus_1080p60.h264" "$OUT_DIR/streams/periph_720p15.h264" \
    "$OUT_DIR/streams/focus_1080p60.h265" "$OUT_DIR/streams/periph_720p15.h265" \
    /data/local/tmp/lume/
  # (a) H.264 隐藏/唤醒恢复 (60s)
  adb -s "$SERIAL" shell 'cd /data/local/tmp/lume && LD_LIBRARY_PATH=. ./lume-rtc-devbench --focus focus_1080p60.h264 --tiles 1 --hide-every-ms 1000 --seconds 60' | tee "$OUT_DIR/rk3566-resume-h264.log"
  # (b) H.265 短暂隐藏热保留恢复 (60s，≤3s 隐藏)
  adb -s "$SERIAL" shell 'cd /data/local/tmp/lume && LD_LIBRARY_PATH=. ./lume-rtc-devbench --focus focus_1080p60.h265 --h265 --tiles 1 --hide-every-ms 1000 --seconds 60' | tee "$OUT_DIR/rk3566-resume-h265.log"
  # (c) 4 路 30 分钟硬件烤机（1x 1080p60 focus + 3x 720p15 peripheral）+ 温度核对
  adb -s "$SERIAL" shell 'cd /data/local/tmp/lume && LD_LIBRARY_PATH=. ./lume-rtc-devbench --focus focus_1080p60.h264 --periph periph_720p15.h264 --tiles 4 --seconds 1800' | tee "$OUT_DIR/rk3566-soak-30m.log"
  adb -s "$SERIAL" shell 'cat /sys/class/thermal/thermal_zone*/temp' | tee "$OUT_DIR/rk3566-thermal.log"
  adb -s "$SERIAL" logcat -d | grep -E 'OMX\.google|c2\.android' || true
  ```
- **通过阈值**：
  - **100% 硬件解码**（`OMX.rk.video_decoder.{avc,hevc}`，零 `OMX.google` / `c2.android` 软解回退），`decode_errors == 0`，无花屏/绿帧；
  - `hidden` 期间推流解码为 **0**；唤醒恢复：H.264 `max ≤ 150 ms`，H.265 热保留窗口（≤ 3 s 隐藏）`max ≤ 150 ms`（与 [`rtc/BENCHMARKS.md`](../rtc/BENCHMARKS.md) `v0.2.0`/`v0.3.0` 基线比对无退化）；
  - 30 分钟 4 路烤机：focus 维持 **~60 fps**、每路 peripheral 维持 **~15 fps**，RSS 无单调增长泄漏，无过热降频崩溃，退出后句柄归零。
- **预计耗时**：~35 分钟（含编推 ~3 分钟 + 两次 60 s 恢复 + 30 分钟烤机）。

### R4. 真实网络恢复、盒载离线热点、真机 Android `scrcpy` 与多屏声画同步（~8 分钟）
- **设备**：RK3566 盒 + 真实 Android 13+ 手机（USB/无线 ADB）+ 局域网 RTSP/DLNA 测试源
- **精确命令**（构建 `lume-scrcpy` 并验证真机锁屏单应用虚拟屏、记录断网重连日志，并核验盒载离线热点）：
  ```bash
  # (a) 真实 Android 手机锁屏下虚拟屏投屏 + UHID 控制
  cmake -S box/scrcpy -B "$OUT_DIR/build-scrcpy" -DCMAKE_BUILD_TYPE=Release
  cmake --build "$OUT_DIR/build-scrcpy"
  "$OUT_DIR/build-scrcpy/lume-scrcpy" --list-devices
  "$OUT_DIR/build-scrcpy/lume-scrcpy" --new-display 1280x720/240 --start-app com.android.settings \
    --serial <PHONE_SERIAL> --tile-id 2 --lau1-host 127.0.0.1 --lau1-port 15002 --uhid --screen-off
  # (b) 物理拔掉网线或切换 Wi-Fi，测重连恢复时间；另关闭路由器测盒载 5 GHz 热点直连
  adb -s "$SERIAL" logcat -v time -s LumeBox:I LumeHub:I | grep -E 'reconnect|evict|audio|tile'
  ```
- **通过阈值**：
  - 拔插物理网线或切换 Wi-Fi 后活跃会话 **≤ 3 s** 恢复，且不波及无关瓦片；
  - 路由器断电下开启 Android 盒热点，手机直连投屏成功；
  - 真实品牌手机锁屏状态下 `scrcpy` 虚拟屏渲染正常、UHID 键鼠可控；
  - RTSP 收藏源 + DLNA + 手机/AirPlay 三路并发时，`focus` 音频切换 30 ms 淡入淡出无爆音、肉眼口型同步无明显漂移。
- **预计耗时**：~8 分钟。

### R5. GPL-3.0 §6 用户自编译替换验证（~2 分钟）
- **设备**：RK3566 盒
- **精确命令**：
  ```bash
  adb -s "$SERIAL" install -r box/android/build/lumebox-android-arm64.apk
  adb -s "$SERIAL" shell am start -W -n org.lumeworkspace.box/.MainActivity
  ```
- **通过阈值**：使用本公开仓库源码按 [`docs/BRINGUP_GUIDE.md`](./BRINGUP_GUIDE.md) 自编译的 APK 可直接覆盖安装并启动，设备无出厂签名锁死或防替换限制。
- **预计耗时**：~2 分钟。

---

## 2. NUC (x86_64) / RK3588 (ARM64) Linux 旗舰盒真机验收（约 50–58 分钟）

### L1. 物理 `DRM/KMS` 直出扫描与硬件零拷贝探测（`VA-API` / `RKMPP`）（~5 分钟）
- **设备**：NUC (x86_64 Linux) 或 RK3588 (ARM64 Linux)，物理直连显示器或 AR 眼镜
- **精确命令**：
  ```bash
  cargo run --manifest-path box/Cargo.toml --locked -p lume-box-linux -- --target auto
  vulkaninfo 2>/dev/null | grep -E 'deviceName|apiVersion|VK_EXT_external_memory_dma_buf|VK_EXT_image_drm_format_modifier|VK_KHR_sampler_ycbcr_conversion' | sort -u
  ```
- **通过阈值**：正确识别 `nuc_x86_64_vaapi` 或 `rk3588_arm64_rkmpp` 硬件解码管线、真实物理 `DRM/KMS` 连接器及 `DMA-BUF` Vulkan 扩展；直出扫描无撕裂、纯黑 OLED 背景与 2D/3D SBS 切换正常。
- **预计耗时**：~5 分钟。

### L2. Linux 盒真实硬件解码门禁与 30 分钟烤机（~35 分钟）
- **设备**：RK3588 Linux 盒（`RKMPP`）或 NUC Linux 盒（`VA-API`）
- **精确命令**（RK3588 直接使用仓库自带 `rtc/tools/box-bench.sh`）：
  ```bash
  bash rtc/tools/gen-test-streams.sh "$OUT_DIR/streams" 30
  cmake -S rtc -B "$OUT_DIR/build-rtc-rkmpp" -DCMAKE_BUILD_TYPE=Release -DLUME_RTC_WITH_RKMPP=ON
  cmake --build "$OUT_DIR/build-rtc-rkmpp"
  bash rtc/tools/box-bench.sh "$OUT_DIR/build-rtc-rkmpp" "$OUT_DIR/streams" "$OUT_DIR/rk3588-bench" 30
  ```
- **通过阈值**：`box-bench.sh` 退出码 `0`（`all gates passed`）：`hw_decode_only == true`、`decode_errors == 0`、`focus_ready_p99 ≤ 10 ms`、`focus_delivery ≥ 99%`、`resume_latency ≤ 150 ms`、`worker_rss_stable == true`；3–6 路 1080p60（或 4K60）稳定不掉帧。
- **预计耗时**：~35 分钟。

### L3. 真实物理采集（UVC 采集棒 / RK3588 `rk_hdmirx` `DMA-BUF`）+ 物理 ESP32-S3 HID（~8 分钟）
- **设备**：RK3588（接真实 HDMI 输入源）或 NUC（插真实 UVC 采集棒）+ 物理 ESP32-S3 TinyUSB 模块（连向被控设备）
- **精确命令**（UVC 采集棒将 `--backend hdmirx` 改为 `--backend v4l2`）：
  ```bash
  cmake -S box/capture -B "$OUT_DIR/build-capture" -DCMAKE_BUILD_TYPE=Release
  cmake --build "$OUT_DIR/build-capture"
  "$OUT_DIR/build-capture/lume-capture" --list-devices --json
  "$OUT_DIR/build-capture/lume-capture" --probe-esp-hid --json
  "$OUT_DIR/build-capture/lume-capture" --run --backend hdmirx --device /dev/video0 \
    --tile-id 1 --esp-hid auto --local-unix "/run/user/$(id -u)/lume-media.sock"
  ```
- **通过阈值**：真实 HDMI/UVC 画面零拷贝输出正常；热拔插 HDMI 线及切换 720p↔1080p（`V4L2_EVENT_SOURCE_CHANGE`）自动重协商无崩溃、零 fd 泄漏；焦点移入该瓦片可操控物理 ESP32-S3 键鼠，移走焦点或物理拔下 ESP32-S3 立刻发出 `RELEASE_ALL (0x11)` 且目标机零卡键。
- **预计耗时**：~8 分钟。

### L4. 路由器断电 4 路径物理离线实测 + 蓝牙遥控/GPIO 实体键闭环（~10 分钟）
- **设备**：NUC / RK3588 盒（**物理路由器断电**）+ 蓝牙遥控器/空鼠/GPIO 键 + 物理 Android 手机（USB）+ 物理 iPhone（USB）+ 物理 PC（网线直连）
- **精确命令**：
  ```bash
  "$OUT_DIR/build-capture/lume-offline-net" --probe-iphone --json
  "$OUT_DIR/build-capture/lume-offline-net" --probe-ipv4ll --json
  "$OUT_DIR/build-capture/lume-offline-net" --mdns-probe --json
  lumehub status --json
  ```
- **通过阈值**：路由器断电下 4 条物理离线路径全部通过：① `hostapd` 5 GHz SoftAP 可连接投屏（单网卡切换互斥、插第二块 USB Wi-Fi 后自动并发）；② USB 手机（Android `scrcpy` / iPhone `ipheth`）自动发现并投屏；③ PC 网线直连协商 `169.254.x.x` 并通过 mDNS 发现 Hub；④ 蓝牙遥控器/空鼠/GPIO 键 + 局域网 Web Remote 无键鼠闭环控制正常。
- **预计耗时**：~10 分钟。

---

## 3. iPhone AirPlay 与 iOS LumeCast 真机验收（约 15 分钟）

### I1. iPhone 零安装 AirPlay 屏幕镜像、视频 URL 移交与 AAC/ALAC 音频（~8 分钟）
- **设备**：真实 iPhone / iPad（iOS 16+）+ 运行 `LumeBox` 的盒（RK3566 / NUC / RK3588，同局域网）
- **精确命令**（确保 RK3566 Box APK 已打包 `liblumeairplay.so` 并启动；实时跟踪 AirPlay 授权与 Hub 事件，同时在 iPhone 下拉「控制中心 → 屏幕镜像 → LumeBox」）：
  ```bash
  # 确认 APK 内置 liblumeairplay.so 已随 stage_native.sh 编入并运行，观测握手/授权/视频 URL 移交日志
  adb -s "$SERIAL" shell 'ps -Af | grep -E "lumeworkspace|liblumeairplay|liblumehub"'
  adb -s "$SERIAL" logcat -v time -s LumeAirPlay:I LumeBox:I
  # 若同时接 Linux Hub 控制面，同步观测 Contract 3 授权/焦点事件：
  lumehub watch
  ```
- **通过阈值**：零安装发现 `LumeBox`；眼镜内弹出 Accept/Reject 授权卡（拒绝即 0 帧断流，确认后正常出画）；竖屏↔横屏旋转原位刷新不断流；iOS 视频 App 投屏成功触发 AirPlay URL 移交至 `box/stream/` 播放；AAC/ALAC 音频与画面口型同步；未绑 ESP-HID 时严格 View-Only。
- **预计耗时**：~8 分钟。

### I2. iOS `LumeCast` 真机侧载、ReplayKit 投屏与物理 ESP-HID 控制（~7 分钟）
- **设备**：macOS（Xcode 26+ / XcodeGen）+ USB 直连 iPhone（iOS 16+）+ 运行中的 Hub +（可选）物理 ESP32-S3 HID
- **精确命令**：
  ```bash
  bash ios/LumeCast/scripts/build_ios.sh --sideload --team-id <YOUR_APPLE_TEAM_ID>
  # 可选：绑定物理 ESP-HID 控 iPhone（未绑定时验证软件输入返回 source_unavailable）
  lumehub -hid '<TILE_ID>@<IOS_DEVICE_ID>=serial:<TTY_PATH>'
  ```
- **通过阈值**：Ed25519 SPKI 固定指纹 TLS 1.3 配对成功（错误指纹直接拒连、零明文回退）；ReplayKit 推流正常，`hidden` 时发送码率降至 **0 bps**、回焦立即出干净 IDR；未绑 ESP-HID 严格拒收软件输入，绑定物理 ESP-HID 后键鼠可控且失焦立即 `RELEASE_ALL`。
- **预计耗时**：~7 分钟。

---

## 4. Windows `Win+K` (Miracast `[MS-MICE]`) 与桌面端真机验收（约 15 分钟）

### W1. Windows `Win+K` 局域网 `[MS-MICE]` 零安装投屏（~8 分钟）
- **设备**：真实 Windows 10/11 PC + 启用 `box/miracast`（Tier 2 可选插件）的盒（同局域网）
- **精确命令**（盒侧启用并运行 `lume-miracast`，Windows 按 `Win+K` 选择 `LumeBox`；RK3566 多路改用 `--profile 720p30`）：
  ```bash
  cmake -S box/miracast -B "$OUT_DIR/build-miracast" -DLUME_ENABLE_MIRACAST=ON -DCMAKE_BUILD_TYPE=Release
  cmake --build "$OUT_DIR/build-miracast"
  "$OUT_DIR/build-miracast/lume-miracast" --serve --listen-port 7250 --rtsp-port 7236 \
    --rtp-port 15550 --profile 1080p --tile-id 1 \
    --media-unix "/run/user/$(id -u)/lume-media.sock"
  ```
- **通过阈值**：Windows `Win+K` 列表发现设备并完成 `[MS-MICE]`（TCP `7250`）+ RTSP M1–M7 协商；眼镜内弹出 Accept/Reject 授权卡（允许前 0 帧泄出；尝试记住设备严格返回 `remember_forbidden`）；画面与 48 kHz LPCM 音频正常；触发 `source.evict` 或 Windows 断开时立刻发出 M8 `TEARDOWN` 与 `STOP_PROJECTION` 零残留。
- **预计耗时**：~8 分钟。

### W2. Windows MIT `Virtual-Display-Driver` (`MttVDD`) 与 Direct-Plug `WGC` 实机验收（~7 分钟）
- **设备**：真实 Windows 10/11 PC（安装发布的 `lumeworkspace-win-x64-<ver>-hubbridge.exe` 并按 [`desktop/ENHANCEMENTS.md`](../desktop/ENHANCEMENTS.md) 预置 MIT `MttVDD`）
- **精确命令**（PowerShell）：
  ```powershell
  python desktop/scripts/bringup_check.py
  lume-direct-win.exe --self-test
  lume-direct-win.exe --list-displays
  lume-direct-win.exe --capture-display 0 --fps 60 --seconds 3
  ```
- **通过阈值**：`LumeWorkspaceService` 开机自启且无人值守默认关闭；无 UAC 提权启动、`--capture-window` 单窗隔离正常；MIT `MttVDD` 启用 `require-pipe-dacl` 核验通过、零闭源虚拟屏驱动残留；`lume-direct-win.exe` 零 NT 句柄泄漏。
- **预计耗时**：~7 分钟。

---

## 5. AR 眼镜真实 USB HID IMU、3DoF 舒适度与 M2P 延迟实测（约 25 分钟）

### G1. 真实眼镜 USB HID IMU 接入、采样率、回中与 15 分钟静态舒适度（~18 分钟）
- **设备**：真实 AR 眼镜（通过外部运行时 `GlassesProfile` JSON `≤ 4 KiB` 加载，开源仓零硬编码 VID/PID）分别直连目标盒（RK3566 / NUC / RK3588）或桌面 Direct-Plug（macOS / Windows）
- **精确命令**：
  ```bash
  # Linux 盒探测真实 hidapi / IMU 设备
  cargo run --manifest-path box/Cargo.toml --locked -p lume-box-linux -- --target auto
  # macOS Direct-Plug 桌面 GUI 会话实测 ScreenCaptureKit -> IOSurface 零拷贝
  bash direct/macos/build_and_test.sh "$OUT_DIR/build-direct-macos"
  "$OUT_DIR/build-direct-macos/lume-direct-macos" --list-windows
  "$OUT_DIR/build-direct-macos/lume-direct-macos" --capture-display 0 --fps 60 --seconds 3
  ```
- **通过阈值**：外部 `GlassesProfile` 加载正常；IMU 实测采样率 **≥ 200 Hz**（标称 500 Hz）；静态佩戴 **15 分钟**无肉眼可见文字抖动、Yaw 漂移受控；按下回中键（RK3566 短按 `KEY_RECORD` / Linux `KEY_HOME`）在 **≤ 1 帧（< 16 ms）** 内平滑回中到位；USB 热拔插重连无崩溃。
- **预计耗时**：~18 分钟（含 15 分钟静态佩戴观察）。

### G2. Motion-to-Photon (M2P) 与端到端玻璃到玻璃（Glass-to-Glass）高速相机实测（~7 分钟）
- **设备**：真实 AR 眼镜 + 目标盒（RK3566 / NUC / RK3588 或 Direct-Plug PC）+ 高速相机（≥ 240 fps 慢动作）+ 时间码/LED 触发器
- **精确命令**（构建主机端 `lume-au-send` 推送 1080p60 闭 GOP 码流，同时用高速相机同框拍摄物理转动/触发与眼镜目镜画面变化帧差）：
  ```bash
  cmake -S rtc -B "$OUT_DIR/build-rtc-host" -DCMAKE_BUILD_TYPE=Release
  cmake --build "$OUT_DIR/build-rtc-host" --target lume-au-send
  adb -s "$SERIAL" forward tcp:15000 tcp:15000
  "$OUT_DIR/build-rtc-host/lume-au-send" --file "$OUT_DIR/streams/focus_1080p60.h264" \
    --host 127.0.0.1 --port 15000 --tcp --fps 60 --seconds 60
  ```
- **通过阈值**：
  - 3DoF **Motion-to-Photon (M2P) ≤ 15 ms**（目标 **≤ 10 ms**）；
  - Direct-Plug 玻璃到玻璃延迟 **≤ 16 ms**；
  - 局域网 1080p60 Focus 端到端玻璃到玻璃延迟 **≤ 35 ms**（参见 [`rtc/BENCHMARKS.md`](../rtc/BENCHMARKS.md)）。
- **预计耗时**：~7 分钟。

---

## 6. 真机验收签核汇总（解除 PR #107 合并冻结前填完）

| 编号 | 验收项 | 设备 | 关键实测值 / 报告路径 | 结果（PASS / FAIL） |
| :--- | :--- | :--- | :--- | :--- |
| R0–R1 | ADB 持久化 + `board_smoke.sh`（真实 `adc-key*` + `AAudio` MMAP） | RK3566 | `rk3566-smoke-report.json` | [ ] |
| R2 | 全无键鼠物理按键闭环 + FIFO 顶出 | RK3566 | | [ ] |
| R3 | 真实 `OMX.rk` H.264/H.265 恢复 + 30 分钟 4 路烤机 | RK3566 | `resume_max / fps / thermal / RSS` | [ ] |
| R4–R5 | 断网 ≤3 s 恢复 + 离线热点 + 真机 `scrcpy` + 声画同步 + GPL §6 | RK3566 + Android 手机 | | [ ] |
| L1–L4 | `DRM/KMS` + `box-bench.sh` + 物理采集/ESP-HID + 4 路径断网离线 | NUC / RK3588 | `rk3588-bench/` | [ ] |
| I1–I2 | iPhone AirPlay 镜像/URL/音频 + iOS `LumeCast` 侧载/ReplayKit | iPhone + Box/Hub | | [ ] |
| W1–W2 | Windows `Win+K` `[MS-MICE]` + MIT `MttVDD` + `WGC` | Windows PC + Box | | [ ] |
| G1–G2 | 真实眼镜 IMU 15 分钟静态舒适度 + M2P ≤15 ms / G2G 实测 | AR 眼镜 + 高速相机 | `M2P ms / G2G ms` | [ ] |
