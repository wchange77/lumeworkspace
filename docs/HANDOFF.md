<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace 交接文档

## 当前状态  2026-12-07 · 机器: mac · agent: claude
- `integration/wave3-4-pre-hil` 已合入第 1–3 轮共 19 个加固 PR（明细见 `docs/log.tsv` 12-06 各行）；`#107`（→ `main`）保持草稿，`main`（`8daffde`）未动。
- 12-06 独立只读审查结论：**暂不合 `main`**。2 个 P0（`trust.json` 回滚陷阱、AirPlay 视频 URL 借别人的批准）+ 11 组 P1（认证前崩溃 / 踢人 / PIN、Hub 在软链目录下不启动、撤销不踢人、卡键、scrcpy 30 秒自杀、6 处“报成功但没接线”、CI 假绿、发布包 debug 签名等）。
- 用户 12-07 定：五项待定全选推荐项（见 log）。修复分 7 条线，各自独立分支 + PR，双模型互审后按 B1 → D → C → A → B2 → E 的顺序 squash 合入本分支：
  - B1 `#131`（已开，CI 绿）：Android 启动器固定带 `--no-video-url`。
  - A `#132`（已开）：`trust.json` 保持 v0.5 可读、只有 `.bak` 带摘要、主文件可读就以它为准；`.bak` 写失败不再算操作失败；状态目录祖先软链放行；Hub stderr 进 logcat。已用真实 v0.5.0 代码往返验证。
  - C `#133`（已开）：Hub 断开立即松键并停心跳；scrcpy 活跃瓦片不再被空闲回收。
  - B2（进行中）：AirPlay 认证前加固（assert 崩溃、空连接踢人、PIN 0000、关通道后 URL 处理器仍可达、崩溃自启）。
  - D（进行中）：`audit-public.sh` 私钥检查失效、`board_smoke.sh` PID / Hub 存活、`verify_contracts.py` 文件缺失即过、TLA 漂移脚本未被发现。
  - E（未开始）：发版门禁接 CI、真实 e2e / TLC / Windows job、action 全部钉 commit。
  - F / H / G（未开始）：四个没接线功能标成未启用；Android release 签名接线；真机清单第二版 + NOTICES + 措辞降级。

## 下一步
1. 等 `#131`–`#133` 双模型互审结论，按意见修完后依序合入；收 B2、D 的结果并各开 PR。
2. 做 E 线（只动 `.github/workflows/**`），放在最后合入，因为它会把新 job 变成门。
3. 做 F、H、G；全部合入后 CI 全绿、逐条复核 P0 / P1，再重跑 `Release Packages` `v0.6.0` 演练，之后才上真机。
4. 本轮不做、留给 v0.6.1 以后：沙箱真加固并接进联网适配器、Windows 虚拟屏识别与恢复兜底、Linux 盒真实渲染后端、桌面安装包依赖锁、P2 五条、scrcpy 忽略总线 EOF（UHID 按键不松）。

## 待你决定
- 暂无（五项已定）。

## 要你动手的事（不阻塞，回来一起做）
- 生成一把固定的 Android 发布密钥并放进仓库 Actions secrets（决定 3a）；H 线只接线，不碰密钥内容。接线完成后在这里补 secrets 名字。
- 真机 RK3566 盒子恢复 ADB。

## 卡点
- 真机 HIL 仍被 ADB 卡住；修复 PR 不依赖真机。
- ubuntu 临时目录待清理（收尾时列清单请你确认后走 `kit-trash`）：`/home/data_1/work/lume-fix-{b,b2,c,d}`。
