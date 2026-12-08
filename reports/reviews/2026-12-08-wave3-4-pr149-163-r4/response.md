<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Round-4 Cross-House Final Review Response & Merge Sign-Off (PR #149–#163)

- **Date**: 2026-12-08
- **Integration Branch**: `integration/wave3-4-pre-hil`（冻结基线 `main` `8daffde`、Draft PR `#107`、`v0.6.0` tag 与外部 PR `#35` 维持不动）
- **Round-4 Inputs**:
  - `codex-r4.md`（OpenAI / Codex 席：`#149`/`#157`/`#158`/`#159`/`#162` **5/5 全部通过**）
  - `claude-r4.md`（Anthropic / Claude 席：`#162`/`#159`/`#158` **3/3 全部通过**）

---

## 1. 全线 15 条 PR 满额跨家终审总表（15/15 全部通过，零阻塞）

| 波次 | PR | 分支 | 过审最终 HEAD SHA | 通过席位（均与作者异厂） | 远端 CI 状态 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| v0.6.0 | `#163` | `fix/v060-android-hub-exclusive-renameat2` | `2caeabd0519ca0fa3647aeaa92a58e7f6818ced8` | Codex (R1) + Claude (R2) | 33/33 绿 |
| v0.6.0 | `#149` | `fix/board-smoke-strict-f0` | `f81ff1e18c5b1c253a6c7dc6f39c5d64b36a6793` | Codex (R4) | 33/33 绿 |
| v0.6.0 | `#150` | `fix/v060-hil-pin-and-3dof-jitter` | `d7e1f51fc7f1c903b02cd97b9301419a9a16743e` | Claude (R2) | 33/33 绿 |
| v0.6.1 | `#156` | `feat/v061-win-desktop-hardening` | `0ce71c21dbd288d5ab213137f1af49f16aaa6d0f` | Claude (R2) | 37/37 绿 |
| v0.6.1 | `#154` | `feat/v061-win-desktop-pr35-port` | `b31958544ab2d7472ea4e98571474961b75b818d` | Codex (R3) + Claude (R3) | 36/37 绿（0 失败） |
| v0.6.1 | `#151` | `feat/v061-hub-manual-pairing-code` | `9e2da1d7049a493f71fea1cbce65325d72fb44c5` | Claude (R2) | 37/37 绿 |
| v0.6.1 | `#152` | `feat/v061-airplay-pin-and-shipping-adb` | `df6b3e8775f2603f58182166b3649083c49ee51c` | Codex (R2) + Claude (R2) | 33/33 绿 |
| v0.6.1 | `#153` | `feat/v061-pr35-imu-tuning` | `4076e233514433c6eb4dc236cb920e7155162c65` | Codex (R3) | 33/33 绿 |
| v0.6.1 | `#155` | `feat/v061-supplychain-ci-gates` | `d1be54c7b6dc92887f3721eda189c5fbe6646a7d` | Claude (R2) | 33/33 绿 |
| v0.7.0 | `#157` | `feat/v070-android-audio` | `f83b564790d956c09e94d92e8af40203604d0183` | Codex (R4) | 33/33 绿 |
| v0.7.0 | `#158` | `feat/v070-pc-to-box` | `6e40e0cda68af14f34620d11984d1d9d4a8476f0` | Codex (R4) + Claude (R4) | 33/33 绿 |
| v0.7.0 | `#159` | `feat/v070-scrcpy-tls` | `7a898fb9b73f74720fcf9ca50b8aededc47adf6f` | Codex (R4) + Claude (R4) (+ Gemini R3) | 33/33 绿 |
| v0.7.0 | `#160` | `feat/v070-esp-hid-hardening` | `f5d4aa278512791cb72f3b7270f8f46c48035dd5` | Codex (R3) + Claude (R3) | 33/33 绿 |
| v0.8.0 | `#161` | `feat/v080-linux-box-renderer` | `356f3feca8063b7775bb7418b753577b85d8052e` | Claude (R2) | 33/33 绿 |
| v0.8.0 | `#162` | `feat/v080-miracast-mice-serve` | `33eb00aa0b3bfc78ef9b01e90f6f344f49ea917e` | Codex (R4) + Claude (R4) | 33/33 绿 |

---

## 2. 本轮非阻塞 `[小]` 项处置（均归 `记下`，保留已过审 SHA 合入集成分支）

1. **`#162` Codex `[小]`**（`box/miracast/src/serve.c:297–307、433–455、876–881`：显示 PIN 后本地哈希错误 `-EIO` 误计为该 IP 弃权）：**记下**。后续真机 Miracast 联调补丁顺手区分本地错误与对端断开。
2. **`#162` Claude `[小]`**（`test_serve_loopback.py` 80 ms 慢机场景下忙拒与冷却拒外在表现一致；及 16 槽 LRU 既定边界）：**记下**。后续测试改为确认前一次连接已释放后再发起第 3 次验证。
3. **`#159` Claude `[小]`**（整包 500 ms 绝对时限在拥挤 WiFi 无线 ADB 1080p 关键帧下可能偏紧）：**记下**。上实机无线 ADB 1080p 实测验证，如触发误断则将视频包时限放宽至 Hub 剩余空闲时间（维持 ≤2 s 释键安全目标）。
4. **`#158` Claude `[小]`**（非标准公网 NAT64 前缀在 `shortcut:` 注释中一并注明）：**记下**。随 `#158` App UI 接线小 PR 顺手补注。
