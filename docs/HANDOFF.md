<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-07 21:30 · 机器: mac · agent: agy
- **分支与主干**：`main`（`8daffde`）与草稿 PR `#107`（`integration/wave3-4-pre-hil` → `main`）仍保持合并冻结。**PR `#148`（RK3566 真机修复，HEAD `abfbf88`）已由 `8c5b5a48`（Anthropic 席）跨家审放行且 CI 全绿，于 21:29 squash 合入 `integration/wave3-4-pre-hil`（`289b6cd`）**。
- **定位与发版准备**：本仓专注纯软件 + 系统自带投屏（AirPlay/Miracast/DLNA/scrcpy）+ 离线直连 + 最多 1 颗 ESP32 物理反控（前期避坑沉淀在 `docs/LESSONS_LEARNED.md`）。GitHub `android-release` 3 个 secret + `ANDROID_RELEASE_CERT_SHA256`、`Protect release tags (v*)` 与本人审批均已就位。
- **用户 12-07 晚间关键决定（19:30 & 21:18）**：① **Hub 配对改成「眼镜显示配对码、手机输入」排进 v0.6.1**，本轮 R1 的扫码配对暂记为待改；② **盒端声音照原计划放 v0.7.0**（v0.6.0 盒端保持纯视频，发版说明与清单已明示），先把 v0.6.0 验收做完、发版。
- **v0.7.0 ① 实机音频关键发现（RK3566 + AR 眼镜）**：`feat/v070-android-audio` 的 440 Hz `device_audio_probe` 实跑两遍软件零错（`48 kHz/2ch/low_latency=1/0 xruns`），但**用户眼镜里完全无声**。盒上声卡：`card 0` 为板载喇叭 `rk817`、`card 1` 为 DisplayPort 眼镜音频 `rockchip-cdndp-sound`（`spdif`）、`card 2`（AR 眼镜 USB 音频）**仅麦克风无放音**；Android 11 `AAudio low_latency=1` 大概率路由去了 `card 0`，v0.7.0 ① 必须显式验证/适配 `card 1` DP 音频输出。
- **RK3566 实机 5 项阻断修复与真机验证全过**（分支 `fix/v060-hil-rk3566-blockers`，`ubuntu` 编出 `LUME_VERSION_NAME=0.6.0 --release` APK 16 KB 全过，盒内 `lumehub 0.6.0`）：
  - ① `rtc` 稳态 `-EAGAIN` 100 ms 切片重试（限片不越截止）且停流先 `request_stop` 再停接收线程；② `vulkan_scene.c` 保留离视野静态纹理；③ `scene`/`render` 分离声明分辨率与渲染分辨率（在线元数据 re-upsert 保留渲染比例，周边降 1280 后聚焦仍回 1920 且当帧可见性/QoS 一致）；④ 默认画布倍率 `80%→115%` 并在 `workspace_zoom_v4` 迁移保留全部有效旧值（含显式 `0.80`）；⑤ `onResume` 恢复焦点与全屏、`board_smoke.sh` 要求 `getevent -p` 能力核验（支持 `*` 后缀，空输出/缺码不盲路由）及 `strict` 仅放行目标 PID 活跃播放轨道/专属活跃流自身时间基准。
  - 真机结果（12-07 晚已实机通过）：**115% 屏幕大小 PASS**、**R2 实体按键 PASS**、**I1 基础镜像 PASS**（零安装发现、即出桌面、2.5 min + 10 次横竖屏不断流）、**R1 冒烟 PASS**（`rk3566-smoke-report-ae6902d.json`，`hub_check=checked`，`hub_pid=13401`）、**R5 GPL §6 PASS**、**R3 PASS**、**X9/X10 已记**。会话 `8c5b5a48` 正带用户在盒旁继续做 I1 PIN 与 R4。原始证据留共享盘 `lume-hil-r3`、`lume-hil-evidence-1207`、`lume-hil-v060-1207`（打 tag 后再清）。
- **主机全量门禁**：`cargo test`（box 全部）、`rtc` CTest 14/14、JNI 测试、Android `:app:testDebugUnitTest`、`test_hil_scripts.py` 14/14、`verify_contracts.py`、`audit-public.sh` 全绿。

## 下一步
1. 会话 `8c5b5a48` 继续带用户完成 RK3566 盒旁 I1 PIN 与 R4，随后在 `integration/wave3-4-pre-hil`（`289b6cd`）重跑 `Release Packages` 演练。
2. 补完 `docs/HIL_CHECKLIST.md` 剩余必选项（R1 扫码配对已按 21:18 决定暂记待改留 v0.6.1）：R2 菜单/OSK/FIFO、R4、L1–L4、I1 对抗/PIN、I2、W2、G1–G2、X1–X5、X7–X8、X10（软链机）、X11；签完再解除 `#107` 合并冻结、合 `main` 并打 `v0.6.0` tag（Actions 页本人批准两个 Android 签名任务）。
3. **v0.6.1 优先补齐**：Hub 配对改为「眼镜显示配对码、手机输入」（用户 21:18 定）；AirPlay PIN 按地址计数、发货固件默认关网络 ADB 5555、模拟器 x86_64 Hub、DMG `hdiutil` 重试、依赖许可证离线白名单、Linux 盒真渲染后端等（详见 `docs/log.tsv`）。
4. **v0.7.0 优先顺序**：① 接通 `box/audio` 进 Android APK/AirPlay 并修复 RK3566 DP 眼镜 `card 1` 放音路由；② 打通 PC 画面进盒（Moonlight/direct LAU1）；③ `box/scrcpy` 补 Hub TLS 打包进盒；④ 无网 5 GHz 热点一键开关 + ESP32 物理反控 + 只读画面按确认键开菜单体验优化。

## 待你决定
- 暂无。12-07 晚间音频方案 A、先收口分支（2A）、以及 `orca-review pack` 命中范围拦截后转 GitHub PR `#148` 交独立跨家审（A）均已定，见 `docs/log.tsv`。

## 卡点
- `#107`（→ `main`）按 `HIL_CHECKLIST.md` 规定在剩余必选真机项签核完成前保持冻结。
- PR `#148` 在 `ubuntu` 跑 `orca-review pack` 时触发受限清单拦截，按红线未探测/未改写绕过，已按用户决定改走 GitHub PR 交独立跨家审（同 12-05 `#115` 先例）。
- 真实 `android-release` 签名路径（tag 放行 + 解密签名 + 证书校验）要到首次打 `v0.6.0` tag 时才首次实跑。
- RK3566 接 AR 眼镜在 `AAudio low_latency=1` 下无声（疑似走 `card 0 rk817` 而非 `card 1` DP 声卡），留待 v0.7.0 ① 轨道专攻。
