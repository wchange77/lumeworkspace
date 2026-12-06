<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-07 · 机器: mac · agent: claude
- 12-06 独立审查结论是**暂不合 `main`**（2 个 P0 + 11 组 P1）。用户 12-07 对五项待定全选推荐项，修复分线做、每条双模型（opus + sonnet）互审后 squash 合入 `integration/wave3-4-pre-hil`。`#107`（→ `main`）保持草稿，`main`（`8daffde`）未动。
- **已合入（8 条）**：B1 `#131`（AirPlay 视频 URL 通道固定关闭）、A `#132`（`trust.json` 回滚安全）、C `#133`（Hub 断开立即松键、scrcpy 不再 30 秒自杀）、D `#135`（四处假绿门）、E `#136`（发版先过完整 CI、汇总门、action 钉 commit）、E2 `#137`（真实 e2e / TLC / Windows 三个 job 进门）、F `#139`（五个没接线的功能如实标成未启用：DLNA、AirPlay 视频 URL、Miracast、Moonlight、盒上「流收藏」）、H `#140`（Android 发布签名：只有打 tag 才碰真密钥，签名单独一步，核对证书指纹；真密钥这条路还没跑过）。
- **待合入**：
  - B2 `#138` AirPlay 认证前加固：第三轮的 10 条意见已修并经两位审查者确认；确认审查又要求两处：开 PIN 时「配对中保留位置」能被反复续期占位（这次修复带进来的），以及一条只发不收的连接能卡死整个接收端（老问题）。修复中，回来后还要再确认一次。
  - G `#141`（本文件所在分支）：真机清单第二版、`docs/RELEASE_NOTES_v0.6.0.md`、NOTICES。最后合。
## 下一步
1. 收 B2 修复 → 合并最新集成分支（`ci.yml` 可能冲突）→ CI → 确认审查 → 合入；最后合 G（只合并、不变基、不强推）。
2. 全部合入后：集成分支 CI 全绿、逐条复核 P0 / P1、重跑 `Release Packages` `v0.6.0` 演练，然后才上真机（照 `docs/HIL_CHECKLIST.md` 第二版）。
3. 留给 v0.6.1 以后：沙箱真加固并接进联网适配器；Windows 虚拟屏识别与恢复兜底；Linux 盒真实渲染后端（现在采下来的画面没有任何程序接收）；桌面安装包依赖锁；P2 五条；给模拟器包一个 x86_64 的 Hub（现在没有任何 CI 关验证 Hub 活着）；AirPlay PIN 失败计数重启后清零；Linux Hub 离线模式仍广播带视频能力位的 `_airplay._tcp`；信任库已同步但目录变只读时，第一次撤销才报错；第三方依赖的许可证没有任何一关自动核对（只有手动 `--online`），要补一份仓库内白名单离线对账。

## 待你决定
1. **默认 APK 里的 FairPlay 握手代码**（UxPlay 的 `lib/playfair` GPL-3.0 与 `lib/fairplay_v2`，AirPlay 镜像必须用）：a) 保持现状、NOTICES 如实披露（**推荐**：镜像是主功能，披露已补全；但这是法律判断，我下不了结论）；b) 默认包不带 AirPlay，另出一个带的；c) 公开发二进制前先问法律意见。
2. **二维码编码器署名**：我比对后认定 `QrCode.kt` 的公式与 Nayuki 的 MIT 库一致，已自行补了 MIT 署名。a) 接受（**推荐**：零成本、消除许可证风险）；b) 改成重写或直接依赖该库。
3. **发布 tag 的保护**：工作流里的「tag 必须在 `main` 上」只能防手滑。a) 在仓库设置里加 tag ruleset，并把签名 secrets 放进只允许 `v*` tag 的 Environment（**推荐**：这才是真正的闸）；b) 先不做，v0.6.0 只靠维护者自律。
4. **AirPlay PIN 输错后的等待是全局的**（只影响开了 PIN 的用户，PIN 默认关）：一台机器故意输错，所有新设备的 PIN 配对都要等，最长 1 小时。a) v0.6.0 保持现状并写进已知限制，v0.6.1 改成按地址计数加较小的全局上限（**推荐**：防猜最强，不再给这块第三方补丁加码）；b) 现在把上限降到约 1 分钟；c) 现在就做按地址计数（要再走一轮修复和互审）。

## 要你动手的事（不阻塞，回来一起做）
- 生成一把固定的 Android 发布密钥，建仓库 secrets：`ANDROID_RELEASE_KEYSTORE_BASE64`（密钥库文件的 base64）、`ANDROID_RELEASE_KEYSTORE_PASSWORD`、`ANDROID_RELEASE_KEY_ALIAS`、可选 `ANDROID_RELEASE_KEY_PASSWORD`；再建仓库变量 `ANDROID_RELEASE_CERT_SHA256`，值取 `keytool -list -v -keystore <文件> -alias <别名>` 输出里的 `SHA256:` 那一行（冒号和大小写随意）。没有它们时打 tag 的发版会明确失败，分支演练照常用一次性密钥。
- RK3566 盒子恢复 ADB。恢复后第一件事：装包后看 Hub 进程是否活着并完成一次配对（清单 R1）。
- 确认清理清单（见卡点），我再动手。

## 卡点
- 真机 HIL 仍被 ADB 卡住；所有修复都不依赖真机，但也因此**没有任何一条在真机上验过**。
- 待你确认后清理：ubuntu 工作盘上本轮新建的 `lume-fix-*` 临时目录（b、b2、c、d、e、f，最大的两个约 449M、692M）；远端临时分支 `verify/d-plus-a-emulator`、`verify/a-plus-e2-windows` 和已合入的各修复分支；本地 `r2/*` 分支与本次会话的临时工作树。
