<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-07 · 机器: mac · agent: claude
- 12-06 独立审查结论是**暂不合 `main`**（2 个 P0 + 11 组 P1）。修复已全部 squash 合入 `integration/wave3-4-pre-hil`（`117b2ea`）：`#131`–`#142` 共 12 个 PR，每条修复线都过了双模型（opus + sonnet）互审，`#142` 只改测试、自审。`#107`（→ `main`）保持草稿，`main`（`8daffde`）未动。
- 在 `117b2ea` 上：集成分支完整 CI 全绿；`Release Packages` `v0.6.0` 演练成功（run 47705356047；Windows 桌面包第一次因 Chocolatey 源 503 失败，只重跑那一个任务后通过）。
- 用户 12-07 定：FairPlay 握手代码保持现状并如实披露；二维码 MIT 署名接受；发布 tag 保护照推荐做；AirPlay PIN 全局等待 v0.6.0 保持并写明，v0.6.1 改。
- **发布 tag 保护**（`#143`，本文件所在分支，互审中）：仓库设置已建 tag 规则 `Protect release tags (v*)`（只有仓库管理员能建、改、删 `v*` / `V*` tag）和 Environment `android-release`（只放行 `v*` tag，目前是空的）；工作流把两个 Android 包的签名拆成独立任务，只有这两个任务能拿到密钥，仓库级一旦出现同名 secret，发版和演练都会直接失败。
- **真机**：RK3566 盒子 ADB 已恢复（Android 11，装着 12-04 的 v0.5.0 调试包，信任名单 8 台、其中 2 台已撤销）。正在测，结果另记。

## 下一步
1. `#143`：分支演练通过、两位审查者确认后合入。
2. 真机（不动盒上现有 App 的三项）：Hub 用真实信任名单副本走「v0.5 → v0.6 → v0.5 → v0.6」；AirPlay 接收端 25 + 6 个回归用例上机；硬件解码两次 60 秒恢复加 30 分钟 4 路烤机。要人动手的项（R2 实体键、扫码配对、拔网线、iPhone、眼镜、Windows）照 `docs/HIL_CHECKLIST.md` 第二版。
3. 留给 v0.6.1 以后：AirPlay PIN 等待改成按地址计数加较小的全局上限（用户 12-07 定）；沙箱真加固并接进联网适配器；Windows 虚拟屏识别与恢复兜底；Linux 盒真实渲染后端（现在采下来的画面没有任何程序接收）；桌面安装包依赖锁；P2 五条；给模拟器包一个 x86_64 的 Hub（现在没有任何 CI 关验证 Hub 活着）；AirPlay PIN 失败计数重启后清零；Linux Hub 离线模式仍广播带视频能力位的 `_airplay._tcp`；信任库已同步但目录变只读时，第一次撤销才报错；第三方依赖的许可证没有任何一关自动核对（只有手动 `--online`），要补一份仓库内白名单离线对账；AirPlay：还没开始会话的设备会被别的主机一个请求挤掉（实测「记住的手机」在有人不停发请求时 20 次全失败，老问题），正确 PIN 不分地址地清零占位计数。；发版里 `choco install nsis` 没有重试，社区源 503 就要手动重跑那个任务。

## 待你决定
1. **盒上现有 v0.5.0 要不要卸载**：验证发布变体包必须先卸载（签名不同），会清空盒上 8 台设备的配对。a) 先不卸，只做不动现有 App 的测试（**推荐**：保住配对数据）；b) 卸载后装发布变体包跑 R1 冒烟。
2. **同一台 Mac 上还连着一台 Android 手机**，清单 R4 需要真手机（建虚拟屏、开「设置」、注入键鼠、关主屏）。a) 不碰（**推荐**：默认它是日常机，至今没对它发过命令）；b) 可以用。
3. **给 `android-release` 加「必须本人批准」**：a) 加（**推荐**：每次发版多点一下，但别人触发的重签名、被盗的令牌都会停在这一步）；b) 不加，只靠 tag 规则。
4. **清单 R0 的 ADB 持久化**（常开网络调试口 5555、写 `/vendor`）：a) 不做（**推荐**：USB 够用；盒子是 user 版，`adb root` 多半不成）；b) 跑一次看结果。

## 要你动手的事（不阻塞，回来一起做）
- 生成一把固定的 Android 发布密钥，放进 **Environment `android-release` 的 secrets**（仓库 Settings → Environments → android-release；**不要放仓库级 secrets**，那里任何有写权限的人都读得到）：`ANDROID_RELEASE_KEYSTORE_BASE64`（密钥库文件的 base64）、`ANDROID_RELEASE_KEYSTORE_PASSWORD`、`ANDROID_RELEASE_KEY_ALIAS`、可选 `ANDROID_RELEASE_KEY_PASSWORD`。再建变量 `ANDROID_RELEASE_CERT_SHA256`（**必填**，放这个 Environment 或仓库级都行），值取 `keytool -list -v -keystore <文件> -alias <别名>` 输出里的 `SHA256:` 那一行（冒号和大小写随意）。没有它们时打 tag 的发版会明确失败，分支演练照常用一次性密钥。
- 真机上要人的项：R2 实体键、用手机扫码完成一次配对（R1 后半）、R4 拔网线与热点。
- 确认清理清单（见卡点），我再动手。

## 卡点
- 盒上 App 不能原地升级：盒上 v0.5.0 的调试签名和现在能编出来的包不是同一把密钥，不卸载就装不上 v0.6.0。所以「App 在真机上冷启动、Hub 存活、R1 冒烟」这几项要等上面第 1 项决定。
- 真实发布密钥这条路（Environment 放行 tag、解出密钥库、核对证书指纹）从没跑过，第一次打 tag 就是第一次实测。
- 待你确认后清理：ubuntu 工作盘上本轮新建的 `lume-fix-*`、`lume-hil-*` 临时目录（最大的约 1.8G、1.3G）；远端临时分支 `probe/env-expr`、`verify/*` 和已合入的各修复分支；本地 `r2/*` 分支与本次会话的临时工作树；盒子上 `/data/local/tmp/lume*` 和 App 数据目录里 `hil-hub-scratch/` 的测试文件。
