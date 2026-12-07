<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-07 15:50 · 机器: mac · agent: agy
- **本分支 · 2026-12-07 · win-desktop / codex**：`feat/v061-supplychain-ci-gates` 从 `14e7f7b` 隔离开工。CI 离线对账 84 条许可证记录；未签名 APK 在计算交接指纹前，静态核对内置 Hub 版本与发布版本。模拟器独立打包 x86_64，冒烟后检查 Box 启动的 Hub 子进程持续存活；ARM64 发布路径及 16 KB 门禁保留。本地 102 项工具单测通过；两架构真实 Hub 样包验对、验错及对齐结果见 `docs/log.tsv`。
- **本分支待验**：到 GitHub Actions 用官方构建环境实跑 ARM64 APK 与 x86_64 APK/KVM 冒烟；跨家审走 Orca。当前只推本分支，不开 PR、不打 tag、不合并、不操作真机。下方 v0.6.0 交接仍有效。
- **项目定位与路线边界确立（12-07 下午）**：本仓专注 **「纯软件 + 手机/电脑/Pad 系统自带投屏（AirPlay / Miracast / DLNA / scrcpy）+ 无网离线投屏 + 最多 1 颗 ESP32 物理反控」** 路线；免装硬件采集豆路线已独立拆仓，互不混杂。从前期原型榨干的 10 类实机避坑经验（单卡 AP/P2P 互斥、Miracast 首包/PES/丢16包陷阱、离线 CA、Edge 0-ICE 本地 TURN、ESP32 串口与刷机、Windows 键鼠并存、Android 15/16 与 macOS 权限/硬编红线）已脱敏沉淀进 `docs/LESSONS_LEARNED.md`。
- **Android 发布密钥已就位并核验（12-07 15:34）**：`#147` 已合入 `integration/wave3-4-pre-hil`；`gh` 只读核对 `android-release` Environment 确认 3 个 Secret（`ANDROID_RELEASE_KEYSTORE_BASE64`、`ANDROID_RELEASE_KEYSTORE_PASSWORD`、`ANDROID_RELEASE_KEY_ALIAS`）与变量 `ANDROID_RELEASE_CERT_SHA256` 均已就位（仅核对名字，不看秘密值）。
- 12-06 独立审查结论是**暂不合 `main`**（2 个 P0 + 11 组 P1）。修复已全部 squash 合入 `integration/wave3-4-pre-hil`：`#131`–`#147`。`#107`（→ `main`）保持草稿，`main`（`8daffde`）未动。
- 集成分支代码的最后一个提交 `2225394`：`Release Packages` `v0.6.0` 演练成功（run 47728801402，44 项成功、2 项按设计跳过），演练出的盒子包里的 Hub 在盒上报 `0.6.0`；`LumeWorkspace CI` 全绿；`Desktop Packages` 四个平台都过，其中 macOS ARM 第一次在打 DMG 时 `hdiutil` 报 `Resource busy` 失败，只重跑这一个任务后通过（run 47728782925 第 2 次尝试，代码没动）。`#107` 检查 36 项通过、1 项跳过。
- **发布 tag 保护已合入**（`#143`，用户 12-07 同意）：tag 规则 `Protect release tags (v*)`（只有仓库管理员能建、改、删 `v*` / `V*` tag）；Environment `android-release` 只放行 `v*` tag，目前是空的；两个 Android 包在各自独立的任务里签名，只有这两个任务能拿到密钥，并且只签构建任务报出指纹的那个包；仓库级出现同名 secret、或 tag 以大写 `V` 开头，发版第一步就失败。
- **用户 12-07 定四项，都按推荐**：盒上 v0.5.0 先不卸；同一台 Mac 上的手机不碰；`android-release` 加「必须本人批准」（已设并读回：审批人是仓库所有者，Environment 只放行 `v*` tag 的部署规则和仓库的 tag 规则都还在，secrets 仍是空的；没实测过任务真的停下等批准；按 GitHub 的规则另一位协作者批不了也绕不过，但拿到所有者本人令牌的人能代批——此前给这一项写的理由「被盗的令牌都会停在这一步」说大了）；清单 R0 的 ADB 持久化不做（清单已标，「重启后自动在线」那条随之不验，预检没重启盒子）。R0 只读预检：Android 11、页大小 4096、`/data` 是 f2fs、可用 768 MiB、`/data/user/0` 是真目录（所以 X10 的软链情况在这台盒上验不到）。顺带看到盒上有进程在听 `*:5555`（`service.adb.tcp.port=5555`，应是 adbd），对应固件自带的「网络 ADB」开关 `persist.internet_adb_enable=1`；本次会话没改过它，是出厂默认还是以前有人打开的不知道。
- **用户 12-07 下午又定四项，都按推荐**（在新会话里问的）：清理照 1a 做了（下一条）；盒上 v0.5.0 等你到盒子旁那次再卸，和扫码配对一起做；5555 先不动（清单 X9 本来就要求把那个属性的值记下），「发货固件默认关网络 ADB」记进 v0.6.1 以后；发布密钥你现在自己生成并放进 Environment，密钥和密码不经过 agent，放好后只核对名字在不在。
- **清理（1a）已做**：ubuntu 工作盘 8 个临时目录（约 4.4G）和 Mac 上那个会话的临时目录（2.3G，含 28 个工作树，`git worktree prune` 清了登记）挪进各自盘的待删区 `20261207-lumeworkspace-v060-scratch`，30 天后（2027-01-06 起）才真删；GitHub 上 16 个已合入的 PR 分支删了（46 个剩 30 个），本地删 24 个（含 8 个 `r2/*`，逐个核对过都包含在合入的 PR 里）；盒上 `/data/local/tmp/lume-*` 四个目录（156M）挪进盒上的 `/data/local/tmp/_dup_待删除/20261207-lumeworkspace-v060-scratch/`，没腾出空间（`/data` 可用 767M）。**留着**：共享盘 `lume-hil-r3`、`lume-hil-evidence-1207`（打 tag 后再清）；`probe/env-expr`、`verify/*`（没合入，要清得你明说）；盒上 `hil-hub-scratch/`（卸 v0.5.0 时随 App 数据清掉）。
- **真机三项都过**（RK3566 盒，Android 11，12-07 上午）。盒上现有 App 和它已有的数据没动，只在它的数据目录里新建了测试目录 `hil-hub-scratch/`：
  - Hub：拿真实信任名单的副本走 v0.5 → v0.6 → v0.5 → v0.6，8 台设备、2 台撤销始终不变；回滚后在 v0.5 下新撤销的一台，v0.6 认。发布说明写的那条限制也复现了：回滚后不删 `trust.json.bak`、之后主文件又丢了，v0.6 会用旧备份把那台设备带回来。
  - AirPlay 接收端（取自发布演练包）：默认 25 例跑了两遍都全过（中间隔着慢用例），6 个慢用例全过。
  - 硬件解码：H.264 / H.265 各 29 次隐藏后恢复全部成功（最慢 122.3 ms / 41.3 ms，上限 150 ms）；4 路 30 分钟 59.98 / 15.00 fps，解码错误 0，内存 +0.40%，线程和 fd 不涨，降频档位一直是 0。解码器是 `OMX.rk.video_decoder.avc` / `.hevc`。和旧基线比两项恢复都慢了一点（H.264 最慢 +8 ms，H.265 中位 +14 ms），没有定过容差。
  - 真机顺带查出 `#140` 带进来的毛病：演练包里的 Hub 自报 `0.3.0`。`#144` 已修，修后的包在盒上报 `0.6.0`。
- 这三项**没有证明**的：盒子 SELinux 是 Permissive（Hub 读 `somaxconn` 和开 netlink 的几条拒绝只因此才放行）；Hub 没开 `--listen`、没有真的配对客户端，Hub 和 AirPlay 都是从 adb 起的二进制，不是 App 自己拉起的；AirPlay 用例走回环地址，没有真 iPhone，没有 ASan；解码压测每项只跑了一次，不出画面，不打开 GOP 影子追帧、瓦片调度、本地传输，30 分钟那段是脱离 adb 在盒上跑的，H.265 走硬解是从解码器名字推断的。
- `docs/HIL_CHECKLIST.md` 的 R3 命令照实测改过：原来 `pipefail` 那行在 zsh 里是语法错误，整段粘贴时后面的测试根本不跑，逐条执行时失败也显示 `exit=0`。

## 下一步
1. 等「要你动手的事」：发布密钥已就位，约一次到 RK3566 盒子旁边的时间一次性做完必选 HIL 验收。
2. 照 `docs/HIL_CHECKLIST.md` 第二版做完必选项，**全部通过并留报告后才解除 `#107` 的合并冻结**（清单开头的规定）。今天只做完 R3；Hub 回滚和 AirPlay 回归是清单之外的补充，不顶替 X1、X2、I1。R0 只做了预检（持久化按用户决定不做）。还没做：R1、R2、R4–R5（要在盒上装 v0.6.0 的部分，等你到盒子旁那次先卸 v0.5.0，12-07 定）、L1–L4、I1–I2、W2、G1–G2、X1–X5、X7–X11。
3. 清单签完后：`#107` 转正式并合 `main`，再打 `v0.6.0` tag（第一次真用发布密钥，两个签名任务要等你在 Actions 页点批准；失败会停在签名任务，不会发出包）。
4. **v0.7.0 优先补齐主链路断链**（源码审计确认）：① 把已有 `box/audio` 接进 Android APK 与 AirPlay 音频通道；② 打通电脑画面进盒子（优先接通 `box/moonlight` 对接开源 Apollo 或补 `direct/` LAU1 推流）；③ 将 `box/scrcpy` 补齐 Hub TLS 并打包进盒；④ 实测无网 5 GHz 热点 + 单颗 ESP32 物理反控闭环；随后 v0.8.0 接通 Miracast / DLNA / Linux 盒真实渲染。
5. 留给 v0.6.1 以后：AirPlay PIN 等待改成按地址计数加较小的全局上限（用户 12-07 07:37 回复第 4 项「安早推荐修复」，我理解为 v0.6.0 不改、留到这里）；沙箱真加固并接进联网适配器；Windows 虚拟屏识别与恢复兜底；Linux 盒真实渲染后端（现在采下来的画面没有任何程序接收）；桌面安装包依赖锁；P2 五条；AirPlay PIN 失败计数重启后清零；Linux Hub 离线模式仍广播带视频能力位的 `_airplay._tcp`；信任库已同步但目录变只读时，第一次撤销才报错；AirPlay：还没开始会话的设备会被别的主机一个请求挤掉（实测「记住的手机」在有人不停发请求时 20 次全失败，老问题），正确 PIN 不分地址地清零占位计数；发版里 `choco install nsis` 没有重试，社区源 503 就要手动重跑那个任务；版本号的次、补丁位到 100 以上时，发版要到 Gradle 那一步才失败；`lume-rtc-devbench` 运行期间 `dumpsys media.resource_manager` 在盒上会超时；打 DMG 的 `hdiutil create` 没有重试（`desktop/scripts/build_desktop.py`），构建机偶发 `Resource busy` 就要手动重跑那个任务；发货固件默认关掉网络 ADB（5555）：验收盒的固件自带开关 `persist.internet_adb_enable=1`，出厂是不是默认开着不知道（12-07 用户定这一轮不动）。

## 待你决定
- 暂无。12-07 下午的三项都已定，见「当前状态」和 `docs/log.tsv`。

## 要你动手的事（不阻塞，回来一起做）
- ~~生成 Android 发布密钥~~：**已完成并核对（12-07 15:34）**——`android-release` 的 3 个 secret 和 `ANDROID_RELEASE_CERT_SHA256` 均已在 GitHub 就位；你只需确认密码管理器 + 离线 U 盘备份稳妥后再清理本机副本。
- **到盒子旁边那一次（12-07 定一次做完）**：卸 v0.5.0（会清掉盒上 App 的数据，包括 8 台已配对的设备，`hil-hub-scratch/` 也跟着清掉）→ 装 v0.6.0 → R1（App 冷启动、App 自己拉起 Hub、用手机扫码完成一次配对）、R2 实体键、R5、R4 拔网线与热点、X 里在这台盒上做的项。其余要人的项照清单第二版：L1–L4（Linux 盒）、I1–I2（iPhone）、W2（Windows）、G1–G2（眼镜）、X 各项。R4(a) 的手机投屏要一台能用 adb 的 Android 13+ 手机：Mac 上连着的那台按 12-07 的决定我不碰，由你自己操作或另备一台。X10 要另找一台 `/data/user/0` 是软链的 Android 设备（和 X5 一样不在这台盒上做）。
- 发版那天：打 `v0.6.0` tag 后，到 Actions 页给两个 Android 签名任务点批准（`android-release` 现在要你本人批准）。

## 卡点
- 盒上 App 不能原地升级：盒上 v0.5.0 的调试签名和现在能编出来的包不是同一把密钥，不卸载就装不上 v0.6.0。所以「App 在真机上冷启动、App 自己拉起 Hub、R1 冒烟」要等卸载那一次（用户 12-07 定等你到盒子旁那次再卸）。
- 真实发布密钥这条路（Environment 放行 tag、解出密钥库、核对证书指纹）从没跑过，第一次打 tag 就是第一次实测。
