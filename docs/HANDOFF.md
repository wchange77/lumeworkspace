<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-07 · 机器: mac · agent: claude
- 12-06 独立审查结论是**暂不合 `main`**（2 个 P0 + 11 组 P1）。修复已全部 squash 合入 `integration/wave3-4-pre-hil`：`#131`–`#144` 共 14 个 PR。互审由 opus、sonnet 两个子代理做，结论记在各 PR 描述或 `docs/log.tsv` 里，GitHub 上没有 review 记录；`#134`（文档）和 `#142`（只改测试）没有互审。`#107`（→ `main`）保持草稿，`main`（`8daffde`）未动。
- 集成分支代码的最后一个提交 `2225394`：`Release Packages` `v0.6.0` 演练成功（run 47728801402，44 项成功、2 项按设计跳过），演练出的盒子包里的 Hub 在盒上报 `0.6.0`；`LumeWorkspace CI` 全绿；`Desktop Packages` 四个平台都过，其中 macOS ARM 第一次在打 DMG 时 `hdiutil` 报 `Resource busy` 失败，只重跑这一个任务后通过（run 47728782925 第 2 次尝试，代码没动）。`#107` 检查 36 项通过、1 项跳过。
- **发布 tag 保护已合入**（`#143`，用户 12-07 同意）：tag 规则 `Protect release tags (v*)`（只有仓库管理员能建、改、删 `v*` / `V*` tag）；Environment `android-release` 只放行 `v*` tag，目前是空的；两个 Android 包在各自独立的任务里签名，只有这两个任务能拿到密钥，并且只签构建任务报出指纹的那个包；仓库级出现同名 secret、或 tag 以大写 `V` 开头，发版第一步就失败。
- **用户 12-07 定四项，都按推荐**：盒上 v0.5.0 先不卸；同一台 Mac 上的手机不碰；`android-release` 加「必须本人批准」（已设并读回：审批人是仓库所有者，`v*` tag 规则还在，secrets 仍是空的；没实测过任务真的停下等批准；所有者自己的令牌被盗时这一道拦不住）；清单 R0 的 ADB 持久化不做（清单已标）。R0 只读预检：Android 11、页大小 4096、数据目录不是软链、`/data` 是 f2fs、可用 768 MiB。顺带看到盒子固件自带的「网络 ADB」开关开着（`persist.internet_adb_enable=1`），adbd 已在听 `*:5555`，不是本轮开的。
- **真机三项都过**（RK3566 盒，Android 11，12-07 上午）。盒上现有 App 和它已有的数据没动，只在它的数据目录里新建了测试目录 `hil-hub-scratch/`：
  - Hub：拿真实信任名单的副本走 v0.5 → v0.6 → v0.5 → v0.6，8 台设备、2 台撤销始终不变；回滚后在 v0.5 下新撤销的一台，v0.6 认。发布说明写的那条限制也复现了：回滚后不删 `trust.json.bak`、之后主文件又丢了，v0.6 会用旧备份把那台设备带回来。
  - AirPlay 接收端（取自发布演练包）：默认 25 例跑了两遍都全过（中间隔着慢用例），6 个慢用例全过。
  - 硬件解码：H.264 / H.265 各 29 次隐藏后恢复全部成功（最慢 122.3 ms / 41.3 ms，上限 150 ms）；4 路 30 分钟 59.98 / 15.00 fps，解码错误 0，内存 +0.40%，线程和 fd 不涨，降频档位一直是 0。解码器是 `OMX.rk.video_decoder.avc` / `.hevc`。和旧基线比两项恢复都慢了一点（H.264 最慢 +8 ms，H.265 中位 +14 ms），没有定过容差。
  - 真机顺带查出 `#140` 带进来的毛病：演练包里的 Hub 自报 `0.3.0`。`#144` 已修，修后的包在盒上报 `0.6.0`。
- 这三项**没有证明**的：盒子 SELinux 是 Permissive（Hub 读 `somaxconn` 和开 netlink 的几条拒绝只因此才放行）；Hub 没开 `--listen`、没有真的配对客户端，Hub 和 AirPlay 都是从 adb 起的二进制，不是 App 自己拉起的；AirPlay 用例走回环地址，没有真 iPhone，没有 ASan；解码压测每项只跑了一次，不出画面，不打开 GOP 影子追帧、瓦片调度、本地传输，30 分钟那段是脱离 adb 在盒上跑的，H.265 走硬解是从解码器名字推断的。
- `docs/HIL_CHECKLIST.md` 的 R3 命令照实测改过：原来 `pipefail` 那行在 zsh 里是语法错误，整段粘贴时后面的测试根本不跑，逐条执行时失败也显示 `exit=0`。

## 下一步
1. 等「待你决定」和「要你动手的事」。
2. 照 `docs/HIL_CHECKLIST.md` 第二版做完必选项，**全部通过并留报告后才解除 `#107` 的合并冻结**（清单开头的规定）。今天只做完 R3；Hub 回滚和 AirPlay 回归是清单之外的补充，不顶替 X1、X2、I1。R0 只做了预检（持久化按用户决定不做）。还没做：R1、R2、R4–R5（其中要盒上装 v0.6.0 包的部分得先卸载 v0.5.0，见待你决定 2）、L1–L4、I1–I2、W2、G1–G2、X1–X5、X7–X11。
3. 清单签完后：`#107` 转正式并合 `main`，再打 `v0.6.0` tag（第一次真用发布密钥，两个签名任务要等你在 Actions 页点批准；失败会停在签名任务，不会发出包）。
4. 留给 v0.6.1 以后：AirPlay PIN 等待改成按地址计数加较小的全局上限（用户 12-07 定）；沙箱真加固并接进联网适配器；Windows 虚拟屏识别与恢复兜底；Linux 盒真实渲染后端（现在采下来的画面没有任何程序接收）；桌面安装包依赖锁；P2 五条；给模拟器包一个 x86_64 的 Hub（现在没有任何 CI 关验证 Hub 活着）；AirPlay PIN 失败计数重启后清零；Linux Hub 离线模式仍广播带视频能力位的 `_airplay._tcp`；信任库已同步但目录变只读时，第一次撤销才报错；第三方依赖的许可证没有任何一关自动核对（只有手动 `--online`），要补一份仓库内白名单离线对账；AirPlay：还没开始会话的设备会被别的主机一个请求挤掉（实测「记住的手机」在有人不停发请求时 20 次全失败，老问题），正确 PIN 不分地址地清零占位计数；发版里 `choco install nsis` 没有重试，社区源 503 就要手动重跑那个任务；发版没有任何一关核对包里 Hub 自报的版本号（arm64 的 Hub 在 CI 机器上跑不起来，`#144` 是真机查出来的）；版本号的次、补丁位到 100 以上时，发版要到 Gradle 那一步才失败；`lume-rtc-devbench` 运行期间 `dumpsys media.resource_manager` 在盒上会超时；打 DMG 的 `hdiutil create` 没有重试（`desktop/scripts/build_desktop.py`），构建机偶发 `Resource busy` 就要手动重跑那个任务。

## 待你决定
1. **清理清单**（内容见卡点）：a) 除共享盘上的 R3 原始结果外都清（**推荐**：那份结果留到打 tag 当证据）；b) 全清；c) 先都不动。ubuntu 和共享盘上的是挪进待删区、30 天后才真删；git 分支和工作树直接删；盒子上没有待删区，只能直接删。
2. **盒上要装 v0.6.0 的那些项什么时候做**：先不卸 v0.5.0，R1（App 冷启动、App 自己拉起 Hub）、R2、R5，以及 R4 和 X 里要在这台盒上装新包的部分就都做不了，而清单规定必选项全过才能合 `main`。a) 等你到盒子旁边做动手项那次再卸载，然后这些项和扫码配对一起做（**推荐**：扫码配对本来就要你在场，配对到时重做）；b) 换一台没有数据的盒子做；c) v0.6.0 不做这些项，改清单的规定并在发版说明里写明没验。
3. **盒子的网络 ADB（5555）已经开着**（固件自带开关，连接要密钥授权）：a) 先不动（**推荐**：和这次发版无关，X9 里如实记下）；b) 关掉（`setprop persist.internet_adb_enable 0`，你点头我来执行）。

## 要你动手的事（不阻塞，回来一起做）
- 生成一把固定的 Android 发布密钥，放进 **Environment `android-release` 的 secrets**（仓库 Settings → Environments → android-release；**不要放仓库级 secrets**，那里任何有写权限的人都读得到）：`ANDROID_RELEASE_KEYSTORE_BASE64`（密钥库文件的 base64）、`ANDROID_RELEASE_KEYSTORE_PASSWORD`、`ANDROID_RELEASE_KEY_ALIAS`、可选 `ANDROID_RELEASE_KEY_PASSWORD`。再建变量 `ANDROID_RELEASE_CERT_SHA256`（**必填**，放这个 Environment 或仓库级都行），值取 `keytool -list -v -keystore <文件> -alias <别名>` 输出里的 `SHA256:` 那一行（冒号和大小写随意）。没有它们时打 tag 的发版会明确失败，分支演练照常用一次性密钥。
- 真机上要人的项照清单第二版：R2 实体键、用手机扫码完成一次配对（R1 后半）、R4 拔网线与热点、L1–L4（Linux 盒）、I1–I2（iPhone）、W2（Windows）、G1–G2（眼镜）、X 各项。
- 发版那天：打 `v0.6.0` tag 后，到 Actions 页给两个 Android 签名任务点批准（`android-release` 现在要你本人批准）。

## 卡点
- 盒上 App 不能原地升级：盒上 v0.5.0 的调试签名和现在能编出来的包不是同一把密钥，不卸载就装不上 v0.6.0。所以「App 在真机上冷启动、App 自己拉起 Hub、R1 冒烟」要等卸载那一次（用户 12-07 定先不卸，见待你决定 2）。
- 真实发布密钥这条路（Environment 放行 tag、解出密钥库、核对证书指纹）从没跑过，第一次打 tag 就是第一次实测。
- 清理清单（待你决定 1，没定之前什么都不删）：ubuntu 工作盘上本轮新建的 `lume-fix-*`、`lume-hil-*` 临时目录（最大的约 1.8G、1.3G）；共享盘上的 `lume-hil-r3` 结果目录（约 120M）；远端临时分支 `probe/env-expr`、`verify/*` 和已合入的各修复分支；本地 `r2/*` 分支与本次会话的临时工作树；盒子上 `/data/local/tmp/lume-*`（四个目录，约 150M）和 App 数据目录里的 `hil-hub-scratch/`（约 17M）。
