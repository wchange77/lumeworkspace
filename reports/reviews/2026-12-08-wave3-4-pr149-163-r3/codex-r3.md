<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Round-3 Cross-House Review — OpenAI / Codex Seat (8 PRs)

- **Reviewer Vendor / Seat**: OpenAI / Codex（严格只读静态终审；未写盘、未拉取/切换、未构建/跑测、未接触设备）
- **Date**: 2026-12-08
- **Overall Result**: 8 条远端 HEAD 全部一致；**`#153`、`#154`、`#160`、`#162` 通过**；`#149`、`#157`、`#158`、`#159` 共余 5 项 `[中]` 需修改（0 `[严重]`）。

---

## 通过（4 条）

- **PR `#153`**（`4076e233514433c6eb4dc236cb920e7155162c65`）：**通过**（1 非阻塞 `[小]`：`direct/src/lume_direct_imu.c:1497-1511` 同一采样间连发两次回正时起点建议直接取 `latest.quat_xyzw`）。
- **PR `#154`**（`b31958544ab2d7472ea4e98571474961b75b818d`）：**通过**（无新问题）。
- **PR `#160`**（`f5d4aa278512791cb72f3b7270f8f46c48035dd5`，仅审 Gemini 补丁段）：**通过**（无新问题）。
- **PR `#162`**（`86a9294f4d362e0c245bdbb148475307adfed556`，仅审 Gemini 补丁段）：**通过**（1 非阻塞 `[小]`：`serve.c:410-416` 本地哈希返回 `-EIO` 时不应置 `pin_mismatch`，应仅在 `rc == 0 && !valid` 时置位）。

## 需修改（4 条，共 5 项 `[中]`）

- **PR `#149`**（`b13072af32fd2c04556fefa11a48788e0e104e7e`）：
  1. `[中]` `tools/hil/board_smoke.sh:678-679、750-762、819-835`：把「没读到共享流记录」当成「独占流」，若目标共享流在两次 `dumpsys` 之间关闭而另一客户端仍在同端点播放会误判通过。独占分支应要求在匹配端点下的 `Registered Streams:` 找到目标客户端的运行中独占流记录，缺记录即拒绝，并补反例。
- **PR `#157`**（`8e195111347caa71dcf1db26cdfd1811a6f8d432`）：
  1. `[中]` `box/airplay/lume_airplay.c:1399-1405、1424-1437`：旧镜像线程在断连后 join 前若触发 `cb_video_size` 会把开放模式许可重设为 `true`，尺寸回调不应改变许可。
  2. `[中]` `box/airplay/lume_airplay.c:1513-1521`、`0002-uxplay-preauth-hardening.patch:634-641`：上游对所有连接调用 `video_flush`，未获准旁路连接关闭时也会清掉在播会话音频；应将最终清理绑定到实际被关闭的会话。
- **PR `#158`**（`141baa467d5192b779a9f6f85970693f64132e04`）：
  1. `[中]` `box/moonlight/src/adapter.c:358`、`backend_limelight.c:652-658,694`、`runtime.c:873-887`：尽管 `LiStartConnection` 收到数值 IP，默认 `STREAM_CFG_AUTO` 在 IPv6 下仍会同步查询 `ipv4only.arpa.`（`Connection.c:402-418`、`PlatformSockets.c:799-815`），DNS 不响应时 QUIT 仍会阻塞；应跳过 `AUTO` 或加可取消期限，补 IPv6 取消用例。
- **PR `#159`**（`94bef845b323ec2a8338475fcc8f05c70fc52e2e`，仅审 Gemini `75732d5`）：
  1. `[中]` `box/scrcpy/src/main.c:496-507、600-604、757-768、884-890`、`scrcpy_stream.c:196-212`：读媒体包时 500 ms 是单次 `recv` 上限而非整包绝对期限，分片缓慢到达会让循环超过 2 秒仍回不到 UHID 清理；应让整包读取受同一绝对期限约束并补「Hub 静默、媒体分片慢到」用例。
