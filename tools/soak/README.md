<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Headless Long-Duration Soak & Fault-Injection Harness (`tools/soak/`)

Runs the real cross-language LumeWorkspace processes from `tools/e2e/` (`lumehub` Go `-race`, `lume-e2e-adapter` Go `-race`, `lume-e2e-rtc` / `lume-e2e-media-tx` / `lume-e2e-box-audio` C11 ASan+UBSan+LSan, and `lume-e2e-box-runtime` Rust) continuously for 30+ minutes under four concurrent stress workloads:

1. **Dynamic 3→6 mixed LAU1 tiles + rotating QoS**: cycles `set-slots` across `3 -> 4 -> 5 -> 6 -> 3` with mixed Unix (`SOCK_SEQPACKET` + sealed `memfd`), IPv4 TCP LAU1, and IPv4 fragmented UDP LAU1 streams (H.264 + H.265), rotating `focus` / `peripheral` / `hidden` visibility and cycling `box-audio` routes.
2. **FIFO eviction storms**: attaches surplus sources beyond `slot_limit` while keys are held, verifying `input.release_all < source.evict`, zero stuck keys, hub `online_tiles <= slot_limit`, and dual-fence (`BUS_EVICTED && RENDER_FRAMES_RELEASED`) reclamation.
3. **Contract 6 fault injection**: randomly `SIGKILL`s and `SIGSTOP`s online adapters, verifying `lumehub` detects EOF or `source.ping` timeout and reclaims the slot, `lume-e2e-media-tx` exits with zero orphans, RTC tears down cleanly, and a replacement source re-attaches.
4. **Isolated `tc netem` impairment**: uses rootless `unshare -rn` + child `CLONE_NEWNET` (`veth0` `198.51.100.1/24` ↔ `veth1` `198.51.100.2/24`, RFC 5737 TEST-NET-2) to inject delay/jitter, 5% packet loss, 25% reorder, and `ip link set veth0 down/up` on the TCP/UDP legs without touching host networking, asserting link-up recovery ≤ 3.0 s on both TCP and UDP.

## Usage

```bash
# Offline self-test (evaluator, /proc parser, netem builder, negative controls)
python3 tools/soak/run_soak.py --self-test

# Dry-run plan validation
python3 tools/soak/run_soak.py --dry-run

# 30-minute ASan/LSan + Go -race Linux soak with isolated tc netem
python3 tools/soak/run_soak.py \
  --duration-sec 1800 \
  --sample-interval-sec 10 \
  --build-dir /path/to/build \
  --csv-out /path/to/soak_report.csv \
  --summary-out /path/to/soak_summary.json

# On Ubuntu 24.04 with AppArmor userns restriction, point to an AppArmor-allowed unshare binary:
LUME_UNSHARE_BIN=/path/to/unshare python3 tools/soak/run_soak.py --duration-sec 1800 ...

# Non-Linux or non-netns smoke (disables veth + tc netem, uses 127.0.0.1)
python3 tools/soak/run_soak.py --no-netem --duration-sec 60 --sample-interval-sec 5
```

## End-of-Run Assertions

- Zero `AddressSanitizer` / `LeakSanitizer` / `UndefinedBehaviorSanitizer` / Go `WARNING: DATA RACE` alerts (including LSan on graceful shutdown).
- Bounded RSS, open fds, `memfd` count, and threads across 10 s CSV samples after warmup, plus an explicit zero-tile teardown check asserting `lume-e2e-rtc` holds `0` `memfd`s and zero leaked fds/threads.
- Zero unreclaimed hub or RTC slots across all evictions, `SIGKILL`s, and `SIGSTOP`s.
- TCP and UDP recovery after `ip link set veth0 up` ≤ 3000 ms on every outage cycle.
