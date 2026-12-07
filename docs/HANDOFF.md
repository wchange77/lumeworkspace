<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-08 02:10 · 机器: mac · agent: agy
- **v0.6.0 主干仍冻结**：`main`（`8daffde`）、草稿 PR `#107` 与 `v0.6.0` tag 保持不动；PR `#149`（CI 26/26 绿）与 PR `#150`（HEAD `19567a3`，CI 27/27 绿，已原位装在 RK3566 上保留 USB 权限与充电）待跨家审。
- **无人期间按用户新指令推进 v0.6.1 + v0.7.0 ① + PR `#35` 能力移植（均以 Draft PR 隔离提交，不合并）**：
  1. **PR `#151`**（`feat/v061-hub-manual-pairing-code` → `integration/wave3-4-pre-hil`，`9e2da1d`）：Hub 眼镜居中 6 位配对码覆盖层（`StereoOverlayFrame`），Android/iOS/Desktop 补手动 `host:port` + 6 位码 SPAKE2-P256 回退；本机 Box 121/121、Mobile 46/46、iOS `swift test` 9/9 + 25/25 + `kit-vt-guard` 0 错、Desktop 9/9 全绿；CI 29 项绿（含 Win/Ubuntu 桌面包与模拟器 HIL），`macos-26` 因并发排队超时取消，待 macOS runner 空闲重跑。
  2. **PR `#152`**（`feat/v061-airplay-pin-and-shipping-adb` → `integration/wave3-4-pre-hil`，`4fb6881`）：AirPlay 按地址 16 槽 PIN 退避（2..3600 s、全局上限 8 s）与 `/pair-verify` 两阶段防抢占；`board_smoke.sh` 加 USB-only `--shipping-check` 严查 `:5555` 关闭。ASan/UBSan 29+1、HIL 16/16 与 **CI 28/28 全绿**（安全/状态机改动，合并前需 **2 家**非 Google 跨家审）。
  3. **PR `#153`**（`feat/v061-pr35-imu-tuning` → `integration/wave3-4-pre-hil`，`b29c277`）：无硬编码 VID/PID 移植 PR `#35` IMU 调优——6 s 静默流自动重开、配置驱动 Q30 四元数、可选 `YawDriftAbsorber` 与切空间 1-Euro 滤波（C11 + Rust `lume-pose`）。C11 ASan/UBSan、CMake 3/3、Rust 10/10 + 15 分钟静止回放与 **CI 29/29 全绿**。
  4. **PR `#154`**（`feat/v061-win-desktop-pr35-port` → `feat/v061-win-desktop-hardening`，`b3a49be`）：移植 PR `#35` Windows 剩余缺口——显示拓扑刷新率回退与断路器、每屏 DPI 窗口救援、`lumeworkspace.exe --doctor` / `--restore-displays`、NSIS 升/卸载前后显示恢复钩子（CI 捕获并修复上游 `Call un.UnregisterInstalledService` 接缝）。`LumeWorkspace CI` **25/25 全绿**，`Desktop Packages` Win-2022（含实机 NSIS 与 `--doctor --json` 零拓扑变更冒烟）与 Ubuntu-24.04 **全绿**，macOS 打包收尾中。
  5. **v0.7.0 ① 盒端音频路由定位**：RK3566 实机无声 AAudio 探针与只读内核检查证实，`box/audio` 默认 `deviceId=0` **已直接驱动** `card 1`（`edp-sound` / `fe460000.spdif` → `fe0c0000.edp`，`48 kHz S16_LE 2ch`，DMA ~95 IRQ/s，`card 0` 关闭，12-07 实耳测试时 `-24.5 dBFS` 信号已达 `AudioStreamOut`）；强指 `deviceId=45` 反被 FastTrack 静音（`-inf dB`）；AR 眼镜 EDID 确认 2ch 48 kHz LPCM（`card 2` 仅麦克风）。既有 `origin/feat/v070-android-audio`（`85ec017`）代码侧可无冲突自动合并。
- **其余预备分支已核对**：`origin/feat/v061-supplychain-ci-gates`（`983ff49`）、`origin/feat/v061-win-desktop-hardening`（`963a21f`，含 `hdiutil`/NSIS 重试与 MIT VDD 核心恢复）、`origin/feat/v070-android-audio`（`85ec017`）相对当前集成分支均零代码冲突（仅交接文档需收口）。

## 下一步
1. 用户回归盒旁先完成 v0.6.0 实机复核：用真 iPhone 验 PR `#150` AirPlay PIN 输码与镜像、戴眼镜验 3DoF 静止稳定性，并顺手用正常音量播放/核对眼镜硬件音量键验证 DP 音频出声。
2. 跨家审并按序合入：先收 `#149`、`#150` 完结 `v0.6.0` HIL 签核与打 tag；随后待 `#151` 补跑完 `macos-26` CI，分批推进 v0.6.1（`v061-supplychain-ci-gates`、`v061-win-desktop-hardening` → `#154`、`#151`、`#152`［需 2 家审］、`#153`）与 v0.7.0 ①（`v070-android-audio`）。
3. 补齐 `docs/HIL_CHECKLIST.md` 剩余必选项（R1 扫码已记待改由 `#151` 承接）：R2、R4、L1–L4、I1–I2、W2、G1–G2、X1–X5/X7–X8/X10–X11，签核后解除 `#107` 冻结。

## 待你决定
1. **临时构建目录与新增工作树清理**：本次在工作盘、共享盘产生了构建/诊断产物，并新建了 2 个隔离开发工作树（均未删）；可选 A（推荐）留到 `v0.6.0` 打 tag 且 `#151`/`#154` 合入后统一列清单经 `kit-trash` 挪入待删区，或 B 现在即列清单清理。
2. **外部 PR `#35` 去留**：其工程缺口已由 `v061-win-desktop-hardening`、`#153` 与 `#154` 脱敏移植完毕（无硬编码 VID/PID、无捆绑驱动）；可选 A（推荐）继续留着不动，等 `#153`/`#154` 合入后致谢并关闭，或 B 另行审阅保留。

## 卡点
- 本轮全部代码 PR（`#149`–`#154`）均未做异厂商跨家审（当前模型为 Google/Gemini），按规则禁止自审合并；`#152` 涉及安全/状态机需 2 家非 Google 厂商只读审查。
- PR `#151` 的 `macos-26` 两项任务因 GitHub Actions macOS 并发排队超 15 分钟被取消，待 `#154` macOS 构建释放 runner 后需补跑以使 `CI Gate` 全绿。
- PR `#150` 真 iPhone 输码/戴眼镜 3DoF 体感及 RK3566 正常音量 DP 眼镜出声（排除 `-24.5 dBFS` 过小或眼镜机身音量静音）均需用户回到盒旁实测确认。
