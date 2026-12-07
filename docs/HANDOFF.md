<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeWorkspace · v0.8.0 Linux 盒交接

## 当前状态  2026-12-07 20:02 · 机器 ubuntu · agent codex

- `feat/v080-linux-box-renderer` 从 `14e7f7b` 建立，改动限于 `box/linux/` 和两份交接文件。v0.6.0 发版状态见基准提交的交接。
- `lume-box-linux --run` 接通已登记的 Hub scene 认证、瓦片上下线、LAU1、3DoF、evdev 和 Web remote。运行参数与依赖见 [Linux 盒说明](../box/linux/README.md)。
- Ubuntu 上默认构建 42 项、`kms` 构建 44 项测试通过，两种构建的 Linux crate Clippy 零警告。NUC 和 RK3588 的离线 `--self-test` 通过。无头回环与 C UBSan 回环均提交并归还 11 帧，退出时 0 个帧占用，端口可重新绑定。公开卫生审计通过。
- 物理出屏已编译至 DMA-BUF → EGL/GBM → DRM/KMS。直接 Vulkan 导入与光学校正仍待补齐。无头回环使用 CPU_SHM 和模拟 IMU，真实驱动与眼镜仍待验证。

## 下一步

1. 后续由 Orca 安排跨家审，保留本分支作为审查输入。
2. 经授权在 NUC 和 RK3588 分别验证 VA-API / RKMPP 的导出格式、真实出屏、3DoF、延迟和拔插。用实测决定 modifier 与光学校正接法。

## 待你决定

- 无。

## 卡点

- 全依赖 Clippy 严格模式在基准 `box/crates/pose` 有既存警告。Linux crate 使用 `--no-deps -- -D warnings` 两种构建均通过。
- 硬件验收与直接 Vulkan 导入未完成。
