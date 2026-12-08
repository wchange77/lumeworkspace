<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 真机硬件在环（HIL）一次性验收清单

> **许可协议**：`GPL-3.0-only` · **依据**：[`docs/BRINGUP_GUIDE.md`](./BRINGUP_GUIDE.md) 第 2.2 节、[`docs/OVERHAUL_PLAN.md`](./OVERHAUL_PLAN.md) 第 6 节、[`rtc/BENCHMARKS.md`](../rtc/BENCHMARKS.md)。
>
> **目标**：只列出**主机 CI、Android 模拟器与 Linux 虚拟硬件无法证明**的真机项；凡已在宿主机/虚拟环境验证通过的逻辑不再重复占用真机窗口。全部必选项通过并留存报告后，方可解除草稿 PR #107（`integration/wave3-4-pre-hil` → `main`）的合并冻结。
>
> **第二版（2026-12-07）**：按 12-06 独立审查修订。改了按原文跑不通的 7 项（R3、R4、R5、L1、I1、W1、W2），补上原清单没有的 16 类场景（一部分并进了 R0、R1、L3、L4、I1、W2、G1，其余是新增的第 6 节 X1–X11），并把 v0.6.0 **未启用**的功能从通过判据里划掉：DLNA 投屏、AirPlay 视频 URL 移交、Miracast（`Win+K`）、Moonlight、Linux 盒真实渲染输出、Windows 显示拓扑自动恢复。这些功能的代码和主机测试还在，但产品通路没接线，真机上不验、也不算通过。

---

## 0. 已由主机 / 模拟器 / 虚拟硬件覆盖（本清单不重复执行）

| 已验证轨道 | 已覆盖内容 | 仍需真机证明的缺口 |
| :--- | :--- | :--- |
| **基线 CI 与双机 Readiness**（PR #107 28/28，mac 27/27，ubuntu 25/25） | Contracts 1–6 静态与 ABI 校验、C11/C++17 ASan/UBSan、Go `-race`、Rust `--all-features`、四平台桌面安装包构建与冒烟 | 真实设备硬件驱动、射频、时钟、光学与热稳定性 |
| **`rtc/` 并发与基线溯源**（PR #109） | 1-GOP shadow catch-up 与 recovery/hide 竞态（ASan/UBSan/TSan 14/14）、NDK arm64 发行编译（仅链接 5 个允许系统库） | `#87`/`#98`/`#109` 合并后在 RK3566 真实 `OMX.rk.video_decoder` 与 RK3588 `RKMPP` 上的硬件解码与热烤机复测 |
| **Android 模拟器 HIL**（PR #110） | 生产 arm64 Box APK 在 API 32 `ndk_translation` + SwiftShader Vulkan 下启动与 4 个原生库加载、Phase 2 `box/scrcpy` 锁屏虚拟屏投屏与 `source.evict` | **盒上 Hub 是否能启动**：arm64 的 Hub 在 x86 模拟器的指令翻译层里每次启动都段错误，模拟器这关从来没有过活着的 Hub（冒烟报告里记为 `hub_check: not_checked_translated_abi`）。Hub 存活、配对、瓦片总线在 Android 上只有真机能证，见 R1。另有真实 RK3566 `adc-key*` 物理扫描码、真实 Mali Vulkan、真实 `AAudio` MMAP 硬件延迟、真实品牌手机 USB/无线 ADB 与 UHID 兼容 |
| **`hub/` 状态机 TLA+ 模型检查**（PR #111） | 在**有界模型**内（最多 3 个槽位；产品默认 3、可设 1–6）穷举检查槽位上限、FIFO 顶出、`release_all` 先于 `evict`、双栅栏回收、CAS `base_rev` | 检查的是模型，不是 Go 代码本身（靠函数指纹防漂移）。「拒绝授权不占槽」只在模型的申请/裁决流程里成立，Hub 的接入路径自己不查裁决结果。不含真实硬件句柄生命周期与物理网络恢复 |
| **Linux 虚拟硬件**（PR #112，`linuxvirt`） | Mesa lavapipe 着色器渲染、64 位 `input_event` HUD/OSK、`veth` 双 netns IPv4LL/mDNS、`dnsmasq`、`mac80211_hwsim`、`v4l2loopback` | 真实 `DRM/KMS` 物理输出、真实 `VA-API`/`RKMPP` `DMA-BUF` Vulkan 导入、真实 `rk_hdmirx`/UVC 热拔插、真实 5 GHz SoftAP 射频与物理 ESP32-S3 |
| **Fuzz & 30 分钟软件 Soak**（PR #113 + `tools/soak/`） | 8 个不可信网络 C 解析器 2.05 亿次 libFuzzer 零崩溃；多瓦片 ASan/LSan 故障注入与 `tc netem` 恢复（Soak 只在手动触发时跑，不是每次提交的门） | RK3566 4 GB 内存 + 单 VPU 30 分钟真机硬件热稳定与真实网卡拔插重连 |

---

## 1. RK3566 Android 盒单次 ADB 会话验收（总计约 60 分钟）

> **执行顺序**：按 `R0 → R5` 顺序在**一次 USB ADB 连接**内一口气跑完。先做 `R0` 预检（v0.6.0 这一轮不做 ADB 持久化，见 R0 里的例外），再跑冒烟、实体按键、硬件解码 30 分钟烤机、断网重连与 GPL §6 替换验证。这一轮做不到一口气跑完：R3 已在 12-07 单独做过，要装新包的各项等卸载之后再接着做。准备变量：`SERIAL=<RK3566_SERIAL>`、`OUT_DIR=<可写结果目录>`（大产物避免放 `/tmp`）。

### R0. 会话预检与 ADB 持久化（~3 分钟）
- **设备**：RK3566 Android ARM64 盒（USB ADB 直连主机）+ 主机（macOS / Linux）
- **精确命令**（先演练再落盘；若已有按第一条方式编好的 `box/android/build/lumebox-android-arm64.apk` 可跳过它）：
  ```bash
  # --release 编的是和发布包同一种（不可调试）变体；本机没有发布密钥，用一次性密钥签名。
  # 不带 --release 是调试包，和要发布的不是一回事，不要拿它验收。
  # LUME_VERSION_NAME 让包和包里的 Hub 报要验收的版本；不带它两者都报 build.gradle.kts 里的默认值。
  LUME_VERSION_NAME=0.6.0 bash box/android/scripts/stage_native.sh --apk --release
  adb -s "$SERIAL" get-state
  # 盒上已有别的签名的包（v0.5.0 调试包、别的机器编的包）时，R1 的覆盖安装会因签名不一致失败。先卸掉（会清空配对数据）：
  adb -s "$SERIAL" uninstall org.lumeworkspace.box || true
  # 下面两行仅限实验室开发盒无人调试（禁止在发货机运行；发货机必须保持 5555 关闭并通过 --shipping-check）：
  bash tools/hil/rk3566_persist_adb.sh --dry-run --serial "$SERIAL" --pubkey ~/.android/adbkey.pub --port 5555
  bash tools/hil/rk3566_persist_adb.sh --serial "$SERIAL" --pubkey ~/.android/adbkey.pub --port 5555
  ```
- **通过阈值**：`/data` 可用空间 **≥ 512 MiB**；脚本返回 `0`；盒体重启一次后 USB 与 TCP `:5555` ADB 均自动在线，无需手工点授权。
- **v0.6.0 这一轮的两处例外**（用户 2026-12-07 定）：`rk3566_persist_adb.sh` 那两行不执行（USB 够用；它要常开网络调试口并写 `/vendor`），阈值里「脚本返回 `0`」和「盒体重启一次后 USB 与 TCP `:5555` ADB 均自动在线，无需手工点授权」整条随之不验（12-07 的预检没有重启盒子），在签核表「关键实测值」一栏记「持久化：不做」。`uninstall` 那一行先不执行（它会清空盒上已有的配对）；在它执行之前，要在这台盒上装 v0.6.0 包的各项（R1、R2、R5，以及 R4 和 X 里在这台盒上做的部分）都做不了，签核表里不能记 PASS。
- **顺手记下**（后面几项要用）：`adb -s "$SERIAL" shell 'getprop ro.build.version.release; getconf PAGE_SIZE; ls -ld /data/user/0; stat -f -c %T /data'`（Android 版本、页大小、应用数据目录是不是软链、`/data` 的文件系统类型）。
- **预计耗时**：~3 分钟（若需现场编 APK 另加 ~2 分钟）。

### R1. 零触控冷启动、Hub 存活、真实 `adc-key*` 扫描码与 `AAudio` MMAP 硬件通路（~4 分钟）
- **设备**：RK3566 盒（接显示器或眼镜，**不接外接键鼠**）
- **精确命令**（`--report` 依赖 PR #110 合入 `tools/hil/board_smoke.sh`）：
  ```bash
  mkdir -p "$OUT_DIR"
  bash tools/hil/board_smoke.sh \
    --serial "$SERIAL" \
    --apk box/android/build/lumebox-android-arm64.apk \
    --report "$OUT_DIR/rk3566-smoke-report.json"
  ```
- **通过阈值**：退出码 `0` 且 `$OUT_DIR/rk3566-smoke-report.json` 中 `status == "PASS"`；`data_free_mb ≥ 512`；首帧 `verdict == "valid_frame"`（非全黑、非绿屏）；音频检查默认 `--audio-mode platform`（v0.6.0 盒端 APK 暂未接入音频放音，验 `AudioFlinger` 输出线程健康且采样率/帧计数非零；v0.7.0 接入盒端音频后改用 `--audio-mode strict` 强验 `AAudio/MMAP` 客户端）；自动探测到 `adc-key*` evdev 节点（RK3566 拆分在 `adc-key2s` 与 `adc-keys` 两个节点，脚本按扫描码能力自动双节点路由）并完成全部 7 步原始 `sendevent`（`106/103/108/353/158 长按≥1s/139×2`）后应用 `PID` 不变、无 ANR/闪退。
- **Hub 真的活着（本版第一次能在 Android 上验）**：报告里 `hub_check == "checked"` 且 `hub_pid` 非空（脚本在真机上强制检查 Hub 进程启动后存在、跑完 PID 不变）；随后用手机扫盒上二维码**完成一次配对**并在 HUD 看到这台设备。Hub 起不来时 `adb logcat -s LumeHub` 里有它自己的报错。（2026-12-07 21:18 用户定：眼镜内无法用手机扫码，Hub 配对改为「眼镜显示配对码、手机输入」排进 v0.6.1，本轮 R1 扫码配对暂记为待改。）
- **预计耗时**：~4 分钟。

### R2. 真实物理按键全闭环操作（无键鼠，~5 分钟）
- **设备**：RK3566 盒（仅使用板载 `adc-key2s` 方向键 + `adc-keys` 功能键，禁止接键盘鼠标）
- **精确命令**（后台抓键码与 HUD 日志，同时手工按盒体实体键）：
  ```bash
  adb -s "$SERIAL" shell getevent -lt /dev/input/event* > "$OUT_DIR/rk3566-getevent.log" &
  GETEVENT_PID=$!
  # 盒上 App 自己几乎不打日志（没有 LumeBox / LumeHud 这样的标签），按进程号全量抓；Hub 的输出在 LumeHub 标签下
  adb -s "$SERIAL" logcat -v time --pid="$(adb -s "$SERIAL" shell pidof org.lumeworkspace.box | tr -d '\r')" > "$OUT_DIR/rk3566-hud.log" &
  LOGCAT_PID=$!
  # 手工实测：方向键切焦点 -> 确认进 TileControl -> 长按 Back ≥1s 退出并回收控制
  # -> 短按 Menu 走遍 6 项顶层菜单 + OSK 输入流地址 -> 接入第 4 路观察 FIFO 顶出提示
  # 完成后停止采集：
  kill "$GETEVENT_PID" "$LOGCAT_PID"
  ```
- **通过阈值**：全程零外接键鼠完成 `BoxNav ↔ TileControl` 切换、长按 `BACK ≥ 1 s` 立即回收控制并触发 `release_all`、HUD 6 项顶层菜单与 OSK 输入无连击/漏键、第 4 路接入触发 FIFO 自动顶出最早一路并弹出提示。判据以现场观察和 `getevent` 键码为准，logcat 只作旁证。
- **预计耗时**：~5 分钟。

### R3. RK3566 真实 `OMX.rk.video_decoder` 硬件解码复测：切屏恢复 + 30 分钟 4 路烤机（~35 分钟）
- **设备**：RK3566 盒（USB ADB）+ 主机（已装 Android NDK 与 `ffmpeg`）
- **精确命令**（在 `$OUT_DIR` 下生成闭 GOP 码流、交叉编译并推板，依次跑 H.264 恢复、H.265 热保留恢复与 30 分钟 4 路并发烤机）：
  用 zsh（macOS 默认）时，先单独执行一次 `setopt interactivecomments` 再粘贴：它的交互模式默认不认 `#` 注释，不执行的话每条注释行会报一条无害的错。整段在同一个 shell 里跑。
  ```bash
  # 会读键盘的命令（ffmpeg、adb shell）都把输入接到 /dev/null：不接的话，逐行粘贴时它们会把后面几行当输入吃掉。
  set -o pipefail
  bash rtc/tools/gen-test-streams.sh "$OUT_DIR/streams" 30 < /dev/null
  cmake -S rtc -B "$OUT_DIR/build-rtc-android" \
    -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 -DCMAKE_BUILD_TYPE=Release
  cmake --build "$OUT_DIR/build-rtc-android" --target lume-rtc-devbench
  adb -s "$SERIAL" shell mkdir -p /data/local/tmp/lume < /dev/null
  adb -s "$SERIAL" push \
    "$OUT_DIR/build-rtc-android/lume-rtc-devbench" \
    "$OUT_DIR/build-rtc-android/liblume_rtc.so" \
    "$OUT_DIR/streams/focus_1080p60.h264" "$OUT_DIR/streams/periph_720p15.h264" \
    "$OUT_DIR/streams/focus_1080p60.h265" \
    /data/local/tmp/lume/
  # 下面两条打出的 SHA-256 要一致：推送没成功时，盒上剩下的是以前推过的旧文件。这段命令不会遇错即停，编译成没成功看上面 cmake 的输出
  adb -s "$SERIAL" shell 'cd /data/local/tmp/lume && sha256sum lume-rtc-devbench liblume_rtc.so' < /dev/null
  shasum -a 256 "$OUT_DIR/build-rtc-android/lume-rtc-devbench" "$OUT_DIR/build-rtc-android/liblume_rtc.so"
  # 解码器的名字只在它被打开的那一刻进 logcat，所以从头录到尾，跑完再查
  adb -s "$SERIAL" logcat -v threadtime -T 1 > "$OUT_DIR/rk3566-r3.logcat" 2>&1 < /dev/null &
  LOGCAT_PID=$!
  # (a) H.264 隐藏/唤醒恢复 (60s)。2>&1：bench 把失败原因打在 stderr
  adb -s "$SERIAL" shell 'cd /data/local/tmp/lume && LD_LIBRARY_PATH=. ./lume-rtc-devbench --focus focus_1080p60.h264 --tiles 1 --hide-every-ms 1000 --seconds 60 2>&1' < /dev/null | tee "$OUT_DIR/rk3566-resume-h264.log"; echo "exit=$?" | tee -a "$OUT_DIR/rk3566-resume-h264.log"
  # (b) H.265 短暂隐藏热保留恢复 (60s，≤3s 隐藏)
  adb -s "$SERIAL" shell 'cd /data/local/tmp/lume && LD_LIBRARY_PATH=. ./lume-rtc-devbench --focus focus_1080p60.h265 --h265 --tiles 1 --hide-every-ms 1000 --seconds 60 2>&1' < /dev/null | tee "$OUT_DIR/rk3566-resume-h265.log"; echo "exit=$?" | tee -a "$OUT_DIR/rk3566-resume-h265.log"
  # (c) 4 路 30 分钟硬件烤机（1x 1080p60 focus + 3x 720p15 peripheral），全程每分钟采一次内存、线程、fd、温度和降频档位
  ( while sleep 60; do date '+%H:%M:%S'; adb -s "$SERIAL" shell 'set -- $(pidof lume-rtc-devbench); p=$1; echo "pid=${p:-none} bench_procs=$#"; if [ -n "$p" ]; then grep -E "VmRSS|Threads" /proc/$p/status; echo "fds=$(ls /proc/$p/fd | wc -l)"; fi; for z in /sys/class/thermal/thermal_zone*; do echo "temp $(cat $z/type) $(cat $z/temp)"; done; for c in /sys/class/thermal/cooling_device*; do echo "cool $(cat $c/type) $(cat $c/cur_state)"; done' < /dev/null; done ) > "$OUT_DIR/rk3566-thermal-rss.log" 2>&1 &
  SAMPLER_PID=$!
  adb -s "$SERIAL" shell 'cd /data/local/tmp/lume && LD_LIBRARY_PATH=. ./lume-rtc-devbench --focus focus_1080p60.h264 --periph periph_720p15.h264 --tiles 4 --seconds 1800 2>&1' < /dev/null | tee "$OUT_DIR/rk3566-soak-30m.log"; echo "exit=$?" | tee -a "$OUT_DIR/rk3566-soak-30m.log"
  kill "$SAMPLER_PID" "$LOGCAT_PID"
  grep -c 'software decoder; refusing' "$OUT_DIR/rk3566-resume-h264.log" "$OUT_DIR/rk3566-resume-h265.log" "$OUT_DIR/rk3566-soak-30m.log"
  grep -a -c 'OMX\.rk\.video_decoder\.avc' "$OUT_DIR/rk3566-r3.logcat"
  grep -a -c 'OMX\.rk\.video_decoder\.hevc' "$OUT_DIR/rk3566-r3.logcat"
  grep -a -E '(OMX\.google|c2\.android)\.(h264|avc|hevc)\.decoder' "$OUT_DIR/rk3566-r3.logcat" || true
  ```
- **通过阈值**（bench 只在启动失败、解码出错、恢复后拿到旧帧或销毁瓦片失败时返回非零；下面带「人工读」的几条它不会替你卡，要对着日志填数）：
  - 盒上两个文件的 SHA-256 与主机刚编出来的一致；三份日志最后一行都是 `exit=0`，并且 (a)(b) 的 `RESULT tile=0` 行里 `resumes=29`（一次都没恢复出画面时 bench 照样返回 0）；
  - **100% 硬件解码**：依据是库只收硬件解码器，被塞了软解码器会在日志里写 `software decoder; refusing`，所以三份日志的这个计数都要是 0，同时 `resumes=29`、帧率达标。旁证：logcat 里 `.avc`、`.hevc` 两个计数都大于 0，最后一条 `grep` 无输出（没有 `OMX.google` / `c2.android` 的视频软解）。logcat 不分进程，别的 App 在放视频也会计进去；
  - 每条 `RESULT tile=` 行 `decode_errors=0`、`stale_after_resume=0`、`dropped_invalid=0`。bench 不出画面、不看像素，花屏/绿帧它判不了，这三个数只是旁证；
  - 人工读：隐藏的那几秒（`t=` 为偶数的行：`t=  2s`、`t=  4s` … `t= 58s`）`T0 fps=0 … out=0`。bench 隐藏时自己就不推流，所以这也只是旁证；唤醒恢复看 `resume_max_ms`：H.264 **≤ 150**，H.265 热保留窗口（≤ 3 s 隐藏）**≤ 150**（与 [`rtc/BENCHMARKS.md`](../rtc/BENCHMARKS.md) `v0.2.0`/`v0.3.0` 基线比对无退化）；
  - 人工读：30 分钟 4 路烤机 focus **≥ 57 fps**、每路 peripheral **≥ 14 fps**；`VmRSS` 看 `rk3566-soak-30m.log` 里 bench 自己打的 `t=300s` 和 `t=1799s` 两行的 `rss=`，增长 **< 10%**；`rk3566-thermal-rss.log` 里从第 5 次采样到最后一次 `pid=` 是数字的采样，`Threads` 和 `fds=` 不增（bench 退出后的采样是 `pid=none`，不算），温度没有触发降频（`cool` 行一直是 0，帧率不随温度台阶式下跌）。
  - 这一节复测的是基本的解码、隐藏、恢复路径：bench 不打开 GOP 影子追帧、瓦片调度和本地传输。
- **预计耗时**：~35 分钟（含编推 ~3 分钟 + 两次 60 s 恢复 + 30 分钟烤机）。

### R4. 真实网络恢复、盒载离线热点、真机 Android `scrcpy` 与多屏声画同步（~8 分钟）
- **设备**：RK3566 盒 + 真实 Android 13+ 手机（USB/无线 ADB）（RTSP/SRT 流收藏和 DLNA 在 v0.6.0 未启用，不测）
- **精确命令**（构建 `lume-scrcpy` 并验证真机锁屏单应用虚拟屏、记录断网重连日志，并核验盒载离线热点）：
  ```bash
  # (a) 真实 Android 手机锁屏下虚拟屏投屏 + UHID 控制
  cmake -S box/scrcpy -B "$OUT_DIR/build-scrcpy" -DCMAKE_BUILD_TYPE=Release
  cmake --build "$OUT_DIR/build-scrcpy"
  "$OUT_DIR/build-scrcpy/lume-scrcpy" --list-devices
  # 适配器启动时要连上 LAU1 端口，连不上 5 秒后以 "failed connecting LAU1 channel" 退出。
  # 先在主机上放一个只收不处理的监听（传统版 netcat 写作 nc -l -p 15002）：
  nc -l 127.0.0.1 15002 >/dev/null &
  "$OUT_DIR/build-scrcpy/lume-scrcpy" --new-display 1280x720/240 --start-app com.android.settings \
    --serial <PHONE_SERIAL> --tile-id 2 --lau1-host 127.0.0.1 --lau1-port 15002 --uhid --screen-off
  # (b) 物理拔掉网线或切换 Wi-Fi，用秒表或录屏计重连恢复时间；另关闭路由器测盒载 5 GHz 热点直连。日志只作旁证：
  adb -s "$SERIAL" logcat -v time --pid="$(adb -s "$SERIAL" shell pidof org.lumeworkspace.box | tr -d '\r')" | tee "$OUT_DIR/rk3566-net.log"
  ```
- **通过阈值**：
  - 拔插物理网线或切换 Wi-Fi 后活跃会话 **≤ 3 s** 恢复，且不波及无关瓦片；
  - 路由器断电下开启 Android 盒热点，手机直连投屏成功；
  - 真实品牌手机锁屏状态下 `scrcpy` 虚拟屏出流正常、UHID 键鼠可控；画面静止 **2 分钟**后适配器仍在（修复前 30 秒会把自己当空闲回收）；
  - 至少两路盒上确实能出画的来源并发时（如 AirPlay 镜像 + 桌面主机投屏；流收藏点了不会播放，不算一路），两路画面流畅不互相干扰；盒端音频放音与 `focus` 音频切换在 v0.6.0 未启用（留 v0.7.0 验收）。
- **本项证明不了的**：(a) 的命令把码流发到**主机**的 `127.0.0.1:15002`，没有任何东西把它转进盒子。它只证明「真机手机锁屏出流 + UHID 可控」；「手机码流进盒硬解」v0.6.0 没有任何一关覆盖。从终端这样启动的适配器不会被空闲回收，用 Ctrl-C 结束。
- **预计耗时**：~8 分钟。

### R5. GPL-3.0 §6 用户自编译替换验证（~3 分钟）
- **设备**：RK3566 盒
- **精确命令**：
  ```bash
  adb -s "$SERIAL" uninstall org.lumeworkspace.box   # 发布包用固定发布密钥签名，自编译包签名不同，必须先卸载
  adb -s "$SERIAL" install box/android/build/lumebox-android-arm64.apk
  adb -s "$SERIAL" shell am start -W -n org.lumeworkspace.box/.MainActivity
  ```
- **通过阈值**：使用本公开仓库源码按 [`docs/BRINGUP_GUIDE.md`](./BRINGUP_GUIDE.md) 自编译的 APK 在卸载发布包后可以安装并启动，设备无出厂签名锁死或防替换限制。卸载会清掉配对数据（`hub.key`、`trust.json`），这是 Android 签名机制决定的，不算失败。
- **预计耗时**：~3 分钟。

---

## 2. NUC (x86_64) / RK3588 (ARM64) Linux 旗舰盒真机验收（约 65 分钟）

### L1. 物理 `DRM/KMS` 直出扫描与硬件零拷贝探测（`VA-API` / `RKMPP`）（~5 分钟）
- **设备**：NUC (x86_64 Linux) 或 RK3588 (ARM64 Linux)，物理直连显示器或 AR 眼镜
- **精确命令**：
  ```bash
  cargo run --manifest-path box/Cargo.toml --locked -p lume-box-linux -- --target auto
  vulkaninfo 2>/dev/null | grep -E 'deviceName|apiVersion|VK_EXT_external_memory_dma_buf|VK_EXT_image_drm_format_modifier|VK_KHR_sampler_ycbcr_conversion' | sort -u
  ```
- **通过阈值**：探测 JSON 里 `probe.target` 为 `nuc_x86_64_vaapi` 或 `rk3588_arm64_rkmpp`，`decode_pipeline` 与之对应，`probe.card_nodes` 和 `probe.render_nodes` 非空，`vaapi` 或 `rkmpp` 一栏显示运行库可用；`vulkaninfo` 列出三个 `DMA-BUF` 相关扩展。这条命令不报告显示连接器，连接器状态另用 `cat /sys/class/drm/*/status` 记录。
- **v0.6.0 不验**：直出扫描无撕裂、纯黑 OLED 背景、2D/3D SBS 切换。这条命令只打印探测结果，Linux 盒在本版没有真实渲染后端（只有 mock），上述画面项留给接上渲染后端的版本。
- **预计耗时**：~5 分钟。

### L2. Linux 盒真实硬件解码门禁与 30 分钟烤机（~35 分钟）
- **设备**：RK3588 Linux 盒（`RKMPP`）。`box-bench.sh` 写死了 `rkmpp` 后端，NUC（`VA-API`）没有现成的门禁脚本，v0.6.0 不验
- **精确命令**（RK3588 直接使用仓库自带 `rtc/tools/box-bench.sh`）：
  ```bash
  bash rtc/tools/gen-test-streams.sh "$OUT_DIR/streams" 30
  cmake -S rtc -B "$OUT_DIR/build-rtc-rkmpp" -DCMAKE_BUILD_TYPE=Release -DLUME_RTC_WITH_RKMPP=ON
  cmake --build "$OUT_DIR/build-rtc-rkmpp"
  bash rtc/tools/box-bench.sh "$OUT_DIR/build-rtc-rkmpp" "$OUT_DIR/streams" "$OUT_DIR/rk3588-bench" 30
  ```
- **通过阈值**：`box-bench.sh` 退出码 `0`（`all gates passed`）：`hw_decode_only == true`、`decode_errors == 0`、`focus_ready_p99 ≤ 10 ms`、`focus_delivery ≥ 99%`、`resume_latency ≤ 150 ms`、`worker_rss_stable == true`；3–6 路 1080p60（或 4K60）稳定不掉帧。
- **预计耗时**：~35 分钟。

### L3. 真实物理采集（UVC 采集棒 / RK3588 `rk_hdmirx` `DMA-BUF`）+ 物理 ESP32-S3 HID（~15 分钟）
- **设备**：RK3588（接真实 HDMI 输入源）或 NUC（插真实 UVC 采集棒）+ 物理 ESP32-S3 TinyUSB 模块（连向被控设备）
- **先说清本项验不了什么**：v0.6.0 的 Linux 盒没有显示后端，采下来的原始帧没有任何程序接收，**看不到画面**；也没有任何程序把 Hub 的事件接给采集适配器（它的控制总线是标准输入）。所以本项验的是「采集设备协商与热插拔、适配器存活、适配器收到指令或断线后是否松键」，不是「画面正确」和「Hub 到适配器的整条链路」。
- **精确命令**（UVC 采集棒将 `--backend hdmirx` 改为 `--backend v4l2`）：
  ```bash
  cmake -S box/capture -B "$OUT_DIR/build-capture" -DCMAKE_BUILD_TYPE=Release
  cmake --build "$OUT_DIR/build-capture"
  cmake -S box/sandbox -B "$OUT_DIR/build-sandbox" -DCMAKE_BUILD_TYPE=Release
  cmake --build "$OUT_DIR/build-sandbox"
  CAP="$OUT_DIR/build-capture/lume-capture"
  RUN=(--run --backend hdmirx --device /dev/video0 --tile-id 1 --esp-hid auto)
  "$CAP" --list-devices --json
  "$CAP" --probe-esp-hid --json

  # (a) 采集与热插拔：从终端直接跑，适配器定期打印一行心跳。Ctrl-C 结束。
  "$CAP" "${RUN[@]}" | tee "$OUT_DIR/l3-capture.ndjson"

  # (b) 卡键，四种情况各跑一次。每条都是：等 2 秒让转接头绑定 -> 按下一个键不松
  #     （HID 用途码 4，美式键盘的 a）-> 5 秒后发生一件事。目标机上先开一个文本框。
  KEY_DOWN='{"v":1,"type":"input.event","tile_id":1,"kind":"key","nx":0,"ny":0,"code":4,"down":true}'
  # b1 总线断开（管道关闭；Hub 进程被杀时适配器看到的就是这个）：
  ( sleep 2; echo "$KEY_DOWN"; sleep 5 ) | "$CAP" "${RUN[@]}" --idle-timeout-ms 5000
  # b2 收到「全部松开」（Hub 在焦点移走时发的指令）：
  ( sleep 2; echo "$KEY_DOWN"; sleep 5; echo '{"v":1,"type":"input.release_all","tile_id":1}'; sleep 3 ) | "$CAP" "${RUN[@]}" --idle-timeout-ms 5000
  # b3 这一路被顶出（Hub 在 FIFO 顶出时发的指令），适配器随即退出：
  ( sleep 2; echo "$KEY_DOWN"; sleep 5; echo '{"v":1,"type":"source.evict","tile_id":1,"reason":"operator_close"}'; sleep 3 ) | "$CAP" "${RUN[@]}"
  # b4 按住期间物理拔下 ESP32-S3（30 秒内自己动手拔）：
  ( sleep 2; echo "$KEY_DOWN"; sleep 30 ) | "$CAP" "${RUN[@]}" --idle-timeout-ms 5000

  # (c) 沙箱在这台内核上的真实状态：
  "$OUT_DIR/build-sandbox/lume-sandbox-exec" --probe --json
  "$CAP" "${RUN[@]}" --sandbox strict | tee "$OUT_DIR/l3-capture-strict.ndjson"
  ```
- **通过阈值**：
  - (a) 心跳里 `"state":"active"`；信号源切换 720p↔1080p（`V4L2_EVENT_SOURCE_CHANGE`）后仍是 `active`，`open_fds` 前后相同；
  - (a) **HDMI 线**：不插线启动一次、运行中拔线再插回一次。判据是**进程仍在且心跳回到 `active`**，不是「没崩」（代码里疑似一拔线就以退出码 0 退出，本项就是来确认的）；
  - (b) 四种情况里，目标机都在事件发生后 **≤ 1.5 秒**内停止重复输入（b1–b3 是适配器立刻发 `RELEASE_ALL (0x11)`，b1 还会停心跳；b4 和丢包时由转接头自己的 1 秒看门狗兜底）。b1、b2、b4 的适配器在总线关闭 5 秒后以退出码 `0` 自己退出，b3 立即退出；
  - (c) 记下探测结果里的 Landlock ABI 版本；加 `--sandbox strict` 后适配器照常启动、心跳为 `active`（采集设备节点没被挡）。
- **预计耗时**：~15 分钟。

### L4. 路由器断电 4 路径物理离线实测 + 蓝牙遥控/GPIO 实体键闭环（~10 分钟）
- **设备**：NUC / RK3588 盒（**物理路由器断电**）+ 蓝牙遥控器/空鼠/GPIO 键 + 物理 Android 手机（USB）+ 物理 iPhone（USB）+ 物理 PC（网线直连）
- **精确命令**：
  ```bash
  "$OUT_DIR/build-capture/lume-offline-net" --probe-iphone --json
  "$OUT_DIR/build-capture/lume-offline-net" --probe-ipv4ll --json
  "$OUT_DIR/build-capture/lume-offline-net" --mdns-probe --json
  lumehub status --json
  ```
- **通过阈值**：路由器断电下 4 条物理离线路径全部通过：① `hostapd` 5 GHz SoftAP 可连接投屏（单网卡切换互斥、插第二块 USB Wi-Fi 后自动并发）；② USB 手机（Android `scrcpy` / iPhone `ipheth`）自动发现并投屏；③ PC 网线直连协商 `169.254.x.x` 并通过 mDNS 发现 Hub（仓库里没有运行时代码替盒子配这个地址，靠的是系统镜像：在盒上 `tcpdump -ni <网口> arp` 抓到盒子自己发出的 ARP 探测并配上 `169.254` 地址才算过）；④ 蓝牙遥控器/空鼠/GPIO 键 + 局域网 Web Remote 无键鼠闭环控制正常。
- **预计耗时**：~10 分钟。

---

## 3. iPhone AirPlay 与 iOS LumeCast 真机验收（约 22 分钟）

### I1. iPhone 零安装 AirPlay 屏幕镜像与 AAC/ALAC 音频，含对抗场景（~15 分钟）
- **设备**：真实 iPhone / iPad（iOS 16+）×2（第二台当旁路设备，没有就用同网段一台电脑）+ 运行 `LumeBox` 的盒（RK3566 / NUC / RK3588，同局域网）
- **精确命令**（确保 RK3566 Box APK 已打包 `liblumeairplay.so` 并启动；实时跟踪 AirPlay 授权与 Hub 事件，同时在 iPhone 下拉「控制中心 → 屏幕镜像 → LumeBox」）：
  ```bash
  adb -s "$SERIAL" shell 'ps -Af | grep -E "lumeworkspace|liblumeairplay|liblumehub"'
  adb -s "$SERIAL" logcat -v time -s LumeAirPlay:V LumeHub:V
  # 若同时接 Linux Hub 控制面，同步观测 Contract 3 授权/焦点事件：
  lumehub watch
  ```
- **通过阈值**：零安装发现 `LumeBox`；眼镜内弹出 Accept/Reject 授权卡（拒绝即 0 帧断流，确认后立即出桌面画面）；竖屏↔横屏旋转原位刷新不断流且画面比例自动跟随；未绑 ESP-HID 时严格 View-Only。（盒端 AAC/ALAC 音频放音在 v0.6.0 未启用，留 v0.7.0 验收。）
- **对抗场景**（A 机正在镜像时由 B 机或电脑发起，每条都要过；前两条用电脑发原始请求，请求内容照抄 `box/airplay/test_airplay_preauth.c` 里的同名用例，端口用 `adb -s "$SERIAL" shell ss -ltn` 对比打开 AirPlay 开关前后多出来的 TCP 端口）：
  - B 向盒子的 AirPlay 端口发 `POST /play`（带一个视频地址）：盒子**不播放、不弹卡**，A 的镜像不受影响；
  - B 发带 `Session-ID` 的畸形请求：AirPlay 接收进程不崩；万一崩了，首次约 **1 秒**后自动重启（连续崩溃时间隔翻倍，最多 30 秒），A 能重新连上；
  - 先在盒子的 AirPlay 设置里打开「连接时验证 4 位 PIN 码」（默认是关的，不开这一条什么也验不到）。B 不看盒上显示的 PIN，直接用 `0000` 配对：被拒；
  - B 只建立连接不发任何数据（空连接）：A 的镜像**不被踢掉**；
  - 授权卡晾 **2 分钟**再点允许：出画干净，不花屏。
  - 打开 PIN 后，用一台**没配对过**的 iPhone 走完一次正常的 PIN 配对并出画（PIN 只认发起请求的那个地址、120 秒内有效；真 iPhone 两步请求是否总用同一个地址没验过。若 PIN 刚显示就配对失败，先怀疑这一条）；
- **v0.6.0 未启用，不验**：iOS 视频 App 的「投放视频」（AirPlay 视频 URL 移交）。接收端以 `--no-video-url` 启动，不再对外通告这个能力；iPhone 上看不到或投不出去属于预期。
- **预计耗时**：~15 分钟。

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

## 4. Windows `Win+K` (Miracast `[MS-MICE]`) 与桌面端真机验收（约 10 分钟）

### W1. Windows `Win+K` 局域网 `[MS-MICE]` 零安装投屏：v0.6.0 未启用，不验
- `box/miracast` 的协议解析和状态机有主机测试，但产品通路没接线：它只监听本机回环，握手后没有 RTSP 协商、授权卡和出流，真实 Windows 连不上。本版不在真机范围内，签核表里记「未启用」。

### W2. Windows MIT `Virtual-Display-Driver` (`MttVDD`) 与 Direct-Plug `WGC` 实机验收（~10 分钟）
- **设备**：真实 Windows 10/11 PC（安装发布的 `lumeworkspace-win-x64-<ver>-hubbridge.exe` 并按 [`desktop/ENHANCEMENTS.md`](../desktop/ENHANCEMENTS.md) 预置 MIT `MttVDD`）
- **精确命令**（PowerShell）：
  ```powershell
  python desktop/scripts/bringup_check.py --doctor --json
  lume-direct-win.exe --doctor --json
  lume-direct-win.exe --self-test
  lume-direct-win.exe --list-displays
  lume-direct-win.exe --capture-display 0 --fps 60 --seconds 3
  lume-direct-win.exe --list-windows
  lume-direct-win.exe --capture-window <上一条列出的 HWND> --fps 60 --seconds 3
  ```
- **通过阈值**：`LumeWorkspaceService` 开机自启且无人值守默认关闭；无 UAC 提权启动；`--capture-window` 只出那一个窗口的画面；两条 `--doctor --json` 里没有闭源虚拟屏驱动残留（`mit_vdd_hardening` 一栏如实记录，见下）；`lume-direct-win.exe` 零 NT 句柄泄漏。
- **本版改了判据的两条**：
  - `require-pipe-dacl`（体现在 `--doctor` 的 `mit_vdd_hardening`）：原版 `MttVDD` 驱动建管道时给的是 Everyone 完全控制，这条核验用原版驱动**预期失败**，如实记录即可。要它通过得自己改驱动的 SDDL 并重新签名，本版不要求；
  - 显示拓扑恢复：v0.6.0 **不会自动保存和恢复**显示布局，`lume-direct-win.exe --restore-displays` 在没有快照时是空操作。虚拟屏弄黑屏时手动按 `Win+P` 或进系统设置恢复。
- **真机补充**（见第 6 节 X11）：在「x64 Native Tools Command Prompt for VS」里跑一遍 `desktop\direct_win\test_msvc.cmd "%TEMP%\lume-direct-win-test"`（不带目录参数它只打印用法并以 2 退出）；导出各显示路径的标识，记下虚拟屏有没有被识别成虚拟屏。
- **预计耗时**：~10 分钟。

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
- **IMU 时间轴三条**（原清单没有）：拔出 **10 秒以上**再插回，立刻回中，画面跟手不滞后；连续佩戴 **超过 72 分钟**（32 位微秒时间戳约 71.6 分钟回绕）后姿态仍在更新；待机 5 分钟后恢复，USB 没掉、姿态立刻可用。任何一条出现「显示已连接但画面不跟头动」都算失败。
- **预计耗时**：~18 分钟（含 15 分钟静态佩戴观察）；72 分钟佩戴另计，可与其他项并行。

### G2. Motion-to-Photon (M2P) 与端到端玻璃到玻璃（Glass-to-Glass）高速相机实测（~7 分钟）
- **设备**：真实 AR 眼镜 + 目标盒（RK3566 / NUC / RK3588 或 Direct-Plug PC）+ 高速相机（≥ 240 fps 慢动作）+ 时间码/LED 触发器
- **精确命令**（构建主机端 `lume-au-send` 推送 1080p60 闭 GOP 码流，同时用高速相机同框拍摄物理转动/触发与眼镜目镜画面变化帧差）：
  ```bash
  cmake -S rtc -B "$OUT_DIR/build-rtc-host" -DCMAKE_BUILD_TYPE=Release
  cmake --build "$OUT_DIR/build-rtc-host" --target lume-au-send
  # PORT 和 TILE_ID 取盒上「高级选项 → ADB 本地视频」里显示的接收端口和对应的瓦片号（盒上没有固定的 15000 端口）
  adb -s "$SERIAL" forward "tcp:$PORT" "tcp:$PORT"
  "$OUT_DIR/build-rtc-host/lume-au-send" --file "$OUT_DIR/streams/focus_1080p60.h264" \
    --host 127.0.0.1 --port "$PORT" --tile "$TILE_ID" --tcp --fps 60 --seconds 60
  ```
- **通过阈值**：
  - 3DoF **Motion-to-Photon (M2P) ≤ 15 ms**（目标 **≤ 10 ms**）；
  - Direct-Plug 玻璃到玻璃延迟 **≤ 16 ms**；
  - 局域网 1080p60 Focus 端到端玻璃到玻璃延迟 **≤ 35 ms**（参见 [`rtc/BENCHMARKS.md`](../rtc/BENCHMARKS.md)）。
- **预计耗时**：~7 分钟。

---

## 6. 原清单没有、真机必须补的场景

| 编号 | 场景 | 怎么做 | 通过判据 |
| :--- | :--- | :--- | :--- |
| X1 | **原地升级** | 先装 v0.5.0 发布包，配 2–3 台设备并撤销其中一台，再 `adb install -r` 装 v0.6.0 发布包 | v0.5.0 是 debug 密钥签的，这一步**预期因签名不一致失败**，只能卸载重装（配对数据清空），发版说明里已写明。之后用两个都由发布密钥签名的包再做一次（v0.6.0 → 下一个版本或同版本重打包）：覆盖安装成功，Hub 指纹不变，已撤销的设备仍被拒 |
| X2 | **回滚演练**（Linux 或桌面 Hub） | v0.6 配对 A、B 并撤销 B → 换回 v0.5.0 二进制启动 → 在 v0.5 下撤销 A、配对 C → 再换回 v0.6 | v0.5 能正常启动并读到同一份 `trust.json`；回到 v0.6 后 A、B 都不可用，C 可用。按发版说明，回滚前先删 `trust.json.bak` |
| X3 | **真实断电** | 在配对和撤销写入的瞬间拔电，至少 20 次，记录 `/data` 文件系统类型 | 每次重启后 Hub 都能起来；不出现「已撤销的设备又能连」；最多丢最后一次还没确认的操作 |
| X4 | **写满** | 把 `/data` 填满后做一次撤销，再重启 | 撤销要么成功、要么明确报错（不能报成功却没落盘）；重启后 Hub 能起；被撤销设备的现有连接被踢 |
| X5 | **16 KB 页设备** | 找一台 `getconf PAGE_SIZE` 为 16384 的 Android 15/16 设备，装 Box APK 和 Android 版 LumeCast | 4 个原生库加载，Hub 和 AirPlay 子进程存活 30 分钟，出首帧 |
| X6 | **Moonlight** | 不测 | v0.6.0 未启用（默认构建是 mock），签核表记「未启用」 |
| X7 | **全栈 30 分钟** | APK + Hub + 至少两路**确实进到盒里**的真实来源（如 AirPlay 镜像 + LumeCast 手机或桌面投屏；R4 的手机 scrcpy 码流不进盒，不算）连续跑 30 分钟，每分钟采一次 App 与 Hub 的内存、fd 数、线程数 | 三项都不单调增长；R3 只是 bench 回放文件，不能代替这一条 |
| X8 | **发布产物本体** | 从 draft release 页面下载每个平台的包各装一次（R0–R5 装的是本地构建，签名不同，Android 上要先卸载） | 都能安装启动；`apksigner verify --print-certs` 显示两个 Android 包是同一把发布密钥、证书不含 “NOT FOR RELEASE”；App 自报版本是 0.6.0 |
| X9 | **盒子实际监听端口** | `adb -s "$SERIAL" shell ss -ltnup`（发货前另经 USB 跑 `bash tools/hil/board_smoke.sh --serial "$SERIAL" --shipping-check`） | 对照预期清单逐个说明用途；重点看 AirPlay、MediaMTX、ADB 5555，以及不该出现的 DLNA 端口。开发盒这一轮没跑持久化脚本，5555 仍可能在听：有的 Rockchip 固件自带「网络 ADB」开关（12-07 在验收用的 RK3566 盒上见到），板级 init 文件里有这条规则时，`persist.internet_adb_enable` 为 `1` 就把 `service.adb.tcp.port` 设成 5555。开发盒把这个属性的值一起记下；**发货固件**须默认关闭网络 ADB 并通过 `--shipping-check` 门禁 |
| X10 | **Android 版本与数据目录** | R0 记下的 Android 版本、`ls -ld /data/user/0` | 应用数据目录经软链到达时 Hub 照样启动（R1 的 Hub 检查通过即证明）。`/data/user/0` 是真目录的设备验不到这种情况，在它上面 R1 通过不算证明（12-07 预检：验收用的 RK3566 盒，Android 11，就是真目录） |
| X11 | **Windows 显示与安全软件** | 装好虚拟屏驱动后导出各显示路径标识；设成「仅虚拟屏显示」后杀进程、重启；复制模式、144 Hz、HDR、150% 缩放各试一次；开着 Defender 连续配对和撤销 50 次 | 记录虚拟屏是否被正确识别；每种情况下能用 `Win+P` 手动恢复到可用画面；50 次配对撤销全部成功、`trust.json` 可读 |

---

## 7. 真机验收签核汇总（解除 PR #107 合并冻结前填完）

| 编号 | 验收项 | 设备 | 关键实测值 / 报告路径 | 结果（PASS / FAIL / 未启用） |
| :--- | :--- | :--- | :--- | :--- |
| R0–R1 | 预检（ADB 持久化这一轮不做）+ `board_smoke.sh`（Hub 存活 + 一次配对 + 真实 `adc-key*` + 音频平台检查） | RK3566 | 12-07 预检：Android 11/4096B/f2fs 774 MiB，持久化：不做；`rk3566-smoke-report-ae6902d.json` PASS（`hub_check=checked`，`hub_pid=13401`，`evdev=/dev/input/event3,/dev/input/event2`，`platform_audioflinger` 48 kHz）；**115% 屏幕大小目视 PASS**；R1 扫码配对按用户 21:18 决定暂记为待改（v0.6.1 改眼镜显示配对码、手机输入） | [ ] |
| R2 | 全无键鼠物理按键闭环 + FIFO 顶出 | RK3566 | 12-07 **R2 实体按键实机 PASS**（方向键/确认/菜单响应正常）；完整 6 项菜单/OSK/FIFO 顶出留待补测 | [ ] |
| R3 | 真实 `OMX.rk` H.264/H.265 恢复 + 30 分钟 4 路烤机 | RK3566 | 12-07 PASS：`OMX.rk.video_decoder.avc/.hevc`，`resumes=29`，`resume_max` 122.3/41.3 ms，30m 59.98/15.00 fps，RSS +0.40%，`cool=0` | [x] PASS |
| R4–R5 | 断网 ≤3 s 恢复 + 离线热点 + 真机 `scrcpy` + GPL §6 | RK3566 + Android 手机 | 12-07 R5 PASS（卸载旧签包并自编译 v0.6.0 release 包冷启动 973 ms / `ae6902d` 1015 ms）；R4 进行中 | [ ] |
| L1–L4 | 硬件探测 + `box-bench.sh` + 物理采集/卡键/HDMI 拔插/沙箱 + 4 路径断网离线 | NUC / RK3588 | `rk3588-bench/`、四次松键时间 | [ ] |
| I1–I2 | iPhone AirPlay 镜像（音频 v0.6.0 未启用）/五条对抗场景 + iOS `LumeCast` 侧载/ReplayKit | iPhone ×2 + Box/Hub | 12-07 **I1 基础镜像实机 PASS**（零安装发现、点允许即出桌面、2.5 min 连续投屏 + 10 次 `498×1080↔1920×884` 旋转不断流）；12-08 **RK3566 电脑侧对抗 PASS**（`POST /play` 403、`X-Apple-Session-ID` 400、畸形 `Session-ID` 与 2 s 空连接干净断开、无 `/pair-pin-start` 试探 403，`liblumeairplay.so` PID 不变零崩）；双机并发对抗/真 iPhone PIN 闭环与 I2 待测 | [ ] |
| W1 | Windows `Win+K` `[MS-MICE]` | — | — | 未启用 |
| W2 | MIT `MttVDD` + `WGC` + `test_msvc.cmd` 真机跑 | Windows PC | | [ ] |
| G1–G2 | 真实眼镜 IMU 15 分钟静态舒适度 + 时间轴三条 + M2P ≤15 ms / G2G 实测 | AR 眼镜 + 高速相机 | 12-08 **macOS Direct-Plug 主机自测 PASS**（`direct/macos/build_and_test.sh` `--self-test` 与 `--list-windows` 绿，`kit-vt-guard` 0 隐患）；真实眼镜 15m/72m 佩戴、高速相机 M2P/G2G 待测 | [ ] |
| X2 | **回滚演练**（v0.6.0 ↔ v0.5.0 Hub 二进制互切） | macOS / Linux Hub | 12-08 **PASS**：真实 `v0.5.0` tag（`5ddbc67`）与当前 `v0.6.0` 二进制实跑配对 A/B → 撤销 B → 删 `trust.json.bak` → 切 `v0.5.0` 读同一份 `trust.json` 撤销 A 配对 C（Hub SPKI 指纹不变）→ 切回 `v0.6.0` 实时 TLS 1.3 `lume-mobile-sim` 实测 A/B 拒连、C 成功注册 Tile 4 | [x] PASS |
| X1/X3–X5 | 原地升级、断电 20 次、写满、16 KB 页设备 | RK3566 / Android 15+ | | [ ] |
| X6 | Moonlight | — | — | 未启用 |
| X7–X11 | 全栈 30 分钟、发布产物本体、监听端口、数据目录、Windows 显示与 Defender | 各平台 | 12-07 & 12-08 X9 两次复核（PR `#150` 包连跑 >3 h 稳定，`persist.internet_adb_enable=1`，`*:5555` adbd、`*:8443` Hub、`*:44521` AirPlay `--pin-mode 1 --consent --no-mdns --no-video-url`，无本仓 DLNA/MediaMTX）；X10 记为 Android 11 真目录（本机验不到软链）；X7/X8/X11 未测 | [ ] |
