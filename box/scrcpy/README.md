<!-- SPDX-License-Identifier: GPL-3.0-only -->
# LumeBox Thin `scrcpy-server` Ingress Adapter (`box/scrcpy`)

Pure portable C11 + POSIX sockets thin client for upstream **`Genymobile/scrcpy`** (`Apache-2.0`, `scrcpy-server` v3.1+), providing Android off-screen single-app virtual display casting (`--new-display --start-app`), direct `LAU1` TCP video encapsulation into `rtc/`, accessibility-free UHID keyboard/mouse reverse control, and Contract 3 v0.2 consent & FIFO eviction handling.

## Design Boundaries
- **Zero GUI shells or heavy toolkits**: strictly no Qt, Electron, Java/Kotlin wrappers, or `APSL-2.0` (`mDNSResponder`).
- **No vendored binary JARs**: upstream `scrcpy-server` is pinned by version and SHA-256 in [SCRCPY_SERVER_PIN.txt](./SCRCPY_SERVER_PIN.txt) and deployed to `/data/local/tmp/scrcpy-server` on the Android phone.
- **Allowlist-validated ADB wire commands**: direct TCP client speaking the official ADB server protocol (`127.0.0.1:5037` by default) with strict allowlist validation on `serial`, `host`, `port`, `package_name`, `new_display`, and 31-bit `scid` to prevent shell or protocol injection.
- **Direct `LAU1` framing**: caches `CONFIG` parameter sets (H.264 SPS/PPS, H.265 VPS/SPS/PPS) in a bounded 64 KiB buffer, prepends them to every `KEY_FRAME` / IRAP AU with checked arithmetic against the 1 MiB `LUME_AU_DEFAULT_MAX_AU` ceiling, and supports bidirectional `LUME_AU_PKT_KEY_REQUEST` (type=2) packets on the same TCP socket.
- **Anti-stuck-key UHID & FIFO eviction**: emits standard USB HID 1.11 keyboard (`id=1`, 6KRO) and relative mouse (`id=2`, clamped `[-127, 127]`) reports with generic virtual USB IDs (`0x0000`/`0x0000`). On Contract 3 `input.release_all` or `source.evict`, immediately emits zeroed UHID reports for all held keys/buttons, followed on `source.evict` by `UHID_DESTROY` and a clean transition to `EVICTED`.

## Modules
- `include/lume_scrcpy_adb.h`, `src/adb_client.c` — ADB TCP client (`host:devices-l`, wireless `connect`/`disconnect`, `forward`/`killforward`, `list_apps` + `pm list packages -3` fallback, allowlist-validated `scrcpy-server` command builder).
- `include/lume_scrcpy_protocol.h`, `src/scrcpy_stream.c`, `src/lau1_bridge.c` — `scrcpy-server` v3.x handshake & packet demuxer, bounded `CONFIG` caching, and exact 44-byte big-endian `LAU1` TCP framing.
- `include/lume_scrcpy_gop_queue.h`, `src/lau1_gop_queue.c` — bounded non-blocking latest-GOP `LAU1` delivery queue (anti-HOL congestion drop + jump to next IDR/IRAP) and Linux Unix-domain `SOCK_SEQPACKET` / non-blocking TCP transport helpers.
- `include/lume_scrcpy_uhid.h`, `src/uhid_control.c` — UHID keyboard/mouse state trackers and big-endian `scrcpy` v3.x control message encoders (`UHID_CREATE`, `UHID_INPUT`, `UHID_DESTROY`, `SET_DISPLAY_POWER`, `BACK_OR_SCREEN_ON`, `RESET_VIDEO`).
- `include/lume_scrcpy_adapter.h`, `src/adapter.c` — Contract 3 v0.2 NDJSON `source.request` / `tile.upsert` builders, `source.decision` / `source.evict` / `input.event` / `input.release_all` parser, adapter state machine, and dual-condition (`BUS_EVICTED && RENDER_FRAMES_RELEASED`) reclamation fence.
- `src/main.c` — `lume-scrcpy` CLI entrypoint with on-demand `--idle-timeout-ms` (reclaims the adapter while it has no active tile, e.g. an unanswered consent request, or after its hub bus on stdin has closed, even if the phone screen keeps moving; a tile showing a static screen with the bus attached, or launched from a terminal, is never idle; a stdin that is not a terminal and is already at end-of-file at launch, such as `</dev/null`, counts as a closed bus), `--req-id`, and `--lau1-unix` support.

## Host Build & Sanitizer Tests (Linux / macOS)
```bash
cmake -S box/scrcpy -B box/scrcpy/build -DLUME_SCRCPY_ENABLE_SANITIZERS=ON
cmake --build box/scrcpy/build
ctest --test-dir box/scrcpy/build --output-on-failure -V
```

## Android ARM64 PIE Cross-Compile
```bash
bash box/scrcpy/build_android_arm64.sh --ndk "$ANDROID_NDK_HOME"
```

The [Box staging script](../android/scripts/stage_native.sh) builds and checks the ARM64 PIE and stages it next to `liblumehub.so`. Gradle copies the pin into `assets/SCRCPY_SERVER_PIN.txt`. Verify the separately downloaded phone server against the pinned SHA-256 before deploying it.

## Hub session

Open the Hub pairing window and enroll a dedicated adapter key. Use the Hub pin printed by enrollment when starting the session.

```bash
lumehub enroll-code --addr "$HUB_ADDRESS" --code "$PAIR_CODE" \
  --identity "$SCRCPY_IDENTITY" --kind scrcpy --label "Box scrcpy"
lumehub scrcpy --address "$HUB_ADDRESS" --pin "$HUB_PIN" --identity "$SCRCPY_IDENTITY" \
  --adapter /path/to/lume-scrcpy -- --new-display 1920x1080/320 --start-app com.example.app \
  --serial "$PHONE_SERIAL" --tile-id 1 --lau1-host 127.0.0.1 --lau1-port 5001 --uhid
```

Omit `--adapter` to use the packaged Hub's sibling `liblumescrcpy.so`. The Hub executable authenticates both sides over TLS 1.3 before starting the C adapter on private pipes. The owner approves each phone session once. Hidden tiles stop sending new frames and request a fresh IDR on resume. Loss of TLS closes the control pipe and releases input. Start a fresh session to reconnect. LAU1 stays on a local Unix socket or IPv4 loopback in this mode.

## Native TLS loopback

Build the host adapter and sanitizer tests first. The loopback runs the Hub, the real C child and mock ADB, scrcpy and LAU1 endpoints.

```bash
(cd hub && go build -o ../box/scrcpy/build/lumehub ./cmd/lumehub)
export LUME_SCRCPY_HUB_BIN="$PWD/box/scrcpy/build/lumehub"
export LUME_SCRCPY_LOOPBACK="$PWD/box/scrcpy/build/test_idle_reclaim"
(cd hub && go test ./cmd/lumehub -run '^TestScrcpy' -v)
```

## Standalone diagnostics
```bash
lume-scrcpy --list-devices
lume-scrcpy --list-apps --serial <SERIAL>
```
