#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Headless Android emulator wrapper for board_smoke.sh:
#   Boot software-rendered AVD (-no-window -gpu swiftshader_indirect) ->
#   wait for sys.boot_completed=1 -> dismiss keyguard -> run board_smoke.sh --emulator ->
#   verify clean teardown via adb emu kill + bounded process reap.

set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
BOARD_SMOKE="${SCRIPT_DIR}/board_smoke.sh"

SDK_DIR="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}"
AVD_HOME="${ANDROID_AVD_HOME:-}"
AVD_NAME="lume-box-api32"
SYSTEM_IMAGE="system-images;android-32;google_apis;x86_64"
DEVICE_PROFILE="pixel_4"
APK_PATH=""
PACKAGE="org.lumeworkspace.box"
ACTIVITY=".MainActivity"
EMU_PORT="5560"
MEMORY_MB="2048"
CORES="4"
BOOT_TIMEOUT="240"
MIN_FREE_MB="512"
INPUT_MODE="auto"
MAX_EMULATORS="2"
CREATE_AVD="0"
KEEP_RUNNING="0"
REQUIRE_NATIVE_HUB="0"
DRY_RUN="0"

usage() {
  cat <<'EOF'
Usage: emu_smoke.sh [options]

Options:
  --sdk <dir>            Android SDK root (default: $ANDROID_HOME or $ANDROID_SDK_ROOT)
  --avd-home <dir>       AVD storage directory (default: $ANDROID_AVD_HOME)
  --avd <name>           AVD name to boot (default: lume-box-api32)
  --system-image <pkg>   System image package if --create-avd is used
                         (default: system-images;android-32;google_apis;x86_64)
  --apk <path>           Box APK to install and smoke-test via board_smoke.sh
  --package <name>       Android package name (default: org.lumeworkspace.box)
  --activity <name>      Launch activity name (default: .MainActivity)
  --port <even-port>     Emulator console port 5554..5584, even (default: 5560)
  --memory-mb <mb>       Emulator RAM in MiB (default: 2048)
  --cores <n>            Emulator vCPU count 1..8 (default: 4)
  --boot-timeout <sec>   Max boot wait seconds (default: 240)
  --min-free-mb <mb>     Minimum /data free MiB for board_smoke.sh (default: 512)
  --input-mode <mode>    Input mode for board_smoke.sh: auto | evdev | keyevent (default: auto)
  --max-emulators <n>    Refuse to start if >= N emulators already running (default: 2)
  --create-avd           Create AVD (1280x720 landscape, swiftshader_indirect) if missing
  --keep-running         Skip emulator shutdown on exit (debugging only)
  --require-native-hub   Verify the app launches a stable native x86_64 Hub child after smoke
  --dry-run              Validate arguments and print planned steps without launching QEMU
  --help                 Show this help text and exit
EOF
}

die() {
  printf '[emu_smoke] ERROR: %s\n' "$*" >&2
  exit 1
}

is_uint() {
  [[ "$1" =~ ^[0-9]+$ ]]
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --sdk)
      [[ $# -ge 2 ]] || die "--sdk requires a value"
      SDK_DIR="$2"
      shift 2
      ;;
    --avd-home)
      [[ $# -ge 2 ]] || die "--avd-home requires a value"
      AVD_HOME="$2"
      shift 2
      ;;
    --avd)
      [[ $# -ge 2 ]] || die "--avd requires a value"
      AVD_NAME="$2"
      shift 2
      ;;
    --system-image)
      [[ $# -ge 2 ]] || die "--system-image requires a value"
      SYSTEM_IMAGE="$2"
      shift 2
      ;;
    --apk)
      [[ $# -ge 2 ]] || die "--apk requires a value"
      APK_PATH="$2"
      shift 2
      ;;
    --package)
      [[ $# -ge 2 ]] || die "--package requires a value"
      PACKAGE="$2"
      shift 2
      ;;
    --activity)
      [[ $# -ge 2 ]] || die "--activity requires a value"
      ACTIVITY="$2"
      shift 2
      ;;
    --port)
      [[ $# -ge 2 ]] || die "--port requires a value"
      EMU_PORT="$2"
      shift 2
      ;;
    --memory-mb)
      [[ $# -ge 2 ]] || die "--memory-mb requires a value"
      MEMORY_MB="$2"
      shift 2
      ;;
    --cores)
      [[ $# -ge 2 ]] || die "--cores requires a value"
      CORES="$2"
      shift 2
      ;;
    --boot-timeout)
      [[ $# -ge 2 ]] || die "--boot-timeout requires a value"
      BOOT_TIMEOUT="$2"
      shift 2
      ;;
    --min-free-mb)
      [[ $# -ge 2 ]] || die "--min-free-mb requires a value"
      MIN_FREE_MB="$2"
      shift 2
      ;;
    --input-mode)
      [[ $# -ge 2 ]] || die "--input-mode requires a value"
      INPUT_MODE="$2"
      shift 2
      ;;
    --max-emulators)
      [[ $# -ge 2 ]] || die "--max-emulators requires a value"
      MAX_EMULATORS="$2"
      shift 2
      ;;
    --create-avd)
      CREATE_AVD="1"
      shift
      ;;
    --keep-running)
      KEEP_RUNNING="1"
      shift
      ;;
    --require-native-hub)
      REQUIRE_NATIVE_HUB="1"
      shift
      ;;
    --dry-run)
      DRY_RUN="1"
      shift
      ;;
    --help|-h)
      usage
      exit 0
      ;;
    *)
      die "unknown option: $1 (use --help)"
      ;;
  esac
done

# Strict allowlist validation for dry-run and live runs
[[ -x "$BOARD_SMOKE" ]] || die "board_smoke.sh not found or not executable: $BOARD_SMOKE"
[[ "$AVD_NAME" =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]] || die "invalid --avd name: $AVD_NAME"
[[ "$SYSTEM_IMAGE" =~ ^system-images\;[A-Za-z0-9._-]+\;[A-Za-z0-9._-]+\;[A-Za-z0-9._-]+$ ]] || \
  die "invalid --system-image package: $SYSTEM_IMAGE"
[[ "$PACKAGE" =~ ^[A-Za-z0-9._]+$ ]] || die "invalid --package format: $PACKAGE"
[[ "$ACTIVITY" =~ ^[A-Za-z0-9._]+$ ]] || die "invalid --activity format: $ACTIVITY"
case "$INPUT_MODE" in
  auto|evdev|keyevent) ;;
  *) die "invalid --input-mode (expected auto, evdev, or keyevent): $INPUT_MODE" ;;
esac
is_uint "$EMU_PORT" || die "--port must be an even integer in 5554..5584 (got: $EMU_PORT)"
if (( EMU_PORT < 5554 || EMU_PORT > 5584 || (EMU_PORT % 2) != 0 )); then
  die "--port must be an even integer in 5554..5584 (got: $EMU_PORT)"
fi
is_uint "$MEMORY_MB" || die "--memory-mb must be an integer >= 512 (got: $MEMORY_MB)"
(( MEMORY_MB >= 512 )) || die "--memory-mb must be >= 512 (got: $MEMORY_MB)"
is_uint "$CORES" || die "--cores must be an integer in 1..8 (got: $CORES)"
(( CORES >= 1 && CORES <= 8 )) || die "--cores must be in 1..8 (got: $CORES)"
is_uint "$BOOT_TIMEOUT" || die "--boot-timeout must be an integer >= 10 (got: $BOOT_TIMEOUT)"
(( BOOT_TIMEOUT >= 10 )) || die "--boot-timeout must be >= 10 (got: $BOOT_TIMEOUT)"
is_uint "$MIN_FREE_MB" || die "--min-free-mb must be >= 1 (got: $MIN_FREE_MB)"
(( MIN_FREE_MB >= 1 )) || die "--min-free-mb must be >= 1 (got: $MIN_FREE_MB)"
is_uint "$MAX_EMULATORS" || die "--max-emulators must be in 1..4 (got: $MAX_EMULATORS)"
(( MAX_EMULATORS >= 1 && MAX_EMULATORS <= 4 )) || die "--max-emulators must be in 1..4 (got: $MAX_EMULATORS)"
if [[ -n "$APK_PATH" ]]; then
  [[ -f "$APK_PATH" && -r "$APK_PATH" ]] || die "APK file not readable: $APK_PATH"
fi
[[ "$REQUIRE_NATIVE_HUB" == "0" || -n "$APK_PATH" ]] || die "--require-native-hub needs --apk"

SERIAL="emulator-${EMU_PORT}"

if [[ "$DRY_RUN" == "1" ]]; then
  SDK_PLAN="${SDK_DIR:-<ANDROID_HOME>}"
  AVD_PLAN="${AVD_HOME:-<ANDROID_AVD_HOME>}"
  printf '[emu_smoke] DRY-RUN plan for avd=%s serial=%s sdk=%s avd_home=%s\n' \
    "$AVD_NAME" "$SERIAL" "$SDK_PLAN" "$AVD_PLAN"
  if [[ "$CREATE_AVD" == "1" ]]; then
    printf '[dry-run] avdmanager create avd --force --name %s --package %q --device %s (1280x720/240 swiftshader_indirect)\n' \
      "$AVD_NAME" "$SYSTEM_IMAGE" "$DEVICE_PROFILE"
  fi
  printf '[dry-run] env -u DISPLAY %s/emulator/emulator -avd %s -port %s -no-window -gpu swiftshader_indirect -no-boot-anim -no-snapshot -no-metrics -memory %s -cores %s\n' \
    "$SDK_PLAN" "$AVD_NAME" "$EMU_PORT" "$MEMORY_MB" "$CORES"
  printf '[dry-run] wait for adb -s %s shell getprop sys.boot_completed == 1 (timeout %ss)\n' "$SERIAL" "$BOOT_TIMEOUT"
  printf '[dry-run] adb -s %s shell wm dismiss-keyguard && adb -s %s shell input keyevent KEYCODE_WAKEUP\n' "$SERIAL" "$SERIAL"
  SMOKE_ARGS=(--dry-run --emulator --serial "$SERIAL" --package "$PACKAGE" --activity "$ACTIVITY" --input-mode "$INPUT_MODE" --min-free-mb "$MIN_FREE_MB")
  if [[ -n "$APK_PATH" ]]; then
    SMOKE_ARGS+=(--apk "$APK_PATH")
  fi
  "$BOARD_SMOKE" "${SMOKE_ARGS[@]}"
  if [[ "$REQUIRE_NATIVE_HUB" == "1" ]]; then
    printf '[dry-run] verify native x86_64 Hub child on %s after board smoke\n' "$SERIAL"
  fi
  if [[ "$KEEP_RUNNING" == "0" ]]; then
    printf '[dry-run] adb -s %s emu kill && reap emulator pid\n' "$SERIAL"
  fi
  printf '[emu_smoke] DRY-RUN summary: {"avd":"%s","dry_run":true,"gpu":"swiftshader_indirect","input_mode":"%s","port":%s,"serial":"%s"}\n' \
    "$AVD_NAME" "$INPUT_MODE" "$EMU_PORT" "$SERIAL"
  exit 0
fi

# Live execution prerequisites
[[ -n "$SDK_DIR" && -d "$SDK_DIR" ]] || die "Android SDK directory not found; pass --sdk or set ANDROID_HOME"
[[ -n "$AVD_HOME" ]] || die "AVD home directory not set; pass --avd-home or set ANDROID_AVD_HOME (keep multi-GB AVDs off system/SSD disk)"
EMU_BIN="${SDK_DIR}/emulator/emulator"
ADB_BIN="${SDK_DIR}/platform-tools/adb"
AVDMANAGER_BIN="${SDK_DIR}/cmdline-tools/latest/bin/avdmanager"
[[ -x "$EMU_BIN" ]] || die "emulator binary not executable: $EMU_BIN"
if [[ ! -x "$ADB_BIN" ]]; then
  ADB_BIN="$(command -v adb || true)"
fi
[[ -n "$ADB_BIN" && -x "$ADB_BIN" ]] || die "adb binary not found"
command -v python3 >/dev/null 2>&1 || die "python3 is required"

# Verify KVM hardware acceleration on Linux hosts (software-only GPU, KVM CPU)
if [[ "$(uname -s)" == "Linux" ]]; then
  [[ -r /dev/kvm && -w /dev/kvm ]] || die "/dev/kvm is not readable/writable by current user"
fi

# Respect concurrency limit to protect host CPU/RAM
"$ADB_BIN" start-server >/dev/null
RUNNING_EMUS="$("$ADB_BIN" devices | awk '$1 ~ /^emulator-[0-9]+$/ && $2 != "offline" { c++ } END { print c+0 }')"
if (( RUNNING_EMUS >= MAX_EMULATORS )); then
  die "refusing to boot: ${RUNNING_EMUS} emulator(s) already running (limit --max-emulators ${MAX_EMULATORS})"
fi
if "$ADB_BIN" devices | awk '{print $1}' | grep -qx "$SERIAL"; then
  die "target serial ${SERIAL} is already active; choose a different --port"
fi

export ANDROID_HOME="$SDK_DIR"
export ANDROID_SDK_ROOT="$SDK_DIR"
export ANDROID_AVD_HOME="$AVD_HOME"
export PATH="${SDK_DIR}/platform-tools:${PATH}"
mkdir -p -- "$AVD_HOME"

if [[ ! -d "${AVD_HOME}/${AVD_NAME}.avd" ]]; then
  if [[ "$CREATE_AVD" != "1" ]]; then
    die "AVD ${AVD_NAME} not found under ${AVD_HOME}; pass --create-avd to create it"
  fi
  [[ -x "$AVDMANAGER_BIN" ]] || die "avdmanager not executable: $AVDMANAGER_BIN"
  printf '[emu_smoke] Creating AVD %s (%s) under %s...\n' "$AVD_NAME" "$SYSTEM_IMAGE" "$AVD_HOME"
  printf 'no\n' | "$AVDMANAGER_BIN" create avd \
    --force \
    --name "$AVD_NAME" \
    --package "$SYSTEM_IMAGE" \
    --device "$DEVICE_PROFILE"
  python3 - "${AVD_HOME}/${AVD_NAME}.avd/config.ini" "$MEMORY_MB" <<'PY'
import sys
from pathlib import Path

cfg = Path(sys.argv[1])
mem = sys.argv[2]
drop = (
    "hw.lcd.width=",
    "hw.lcd.height=",
    "hw.lcd.density=",
    "skin.name=",
    "skin.path=",
    "hw.keyboard=",
    "hw.dPad=",
    "hw.ramSize=",
    "disk.dataPartition.size=",
    "hw.gpu.enabled=",
    "hw.gpu.mode=",
)
lines = [line for line in cfg.read_text(encoding="utf-8").splitlines() if not line.startswith(drop)]
lines.extend([
    "hw.lcd.width=1280",
    "hw.lcd.height=720",
    "hw.lcd.density=240",
    "skin.name=1280x720",
    "hw.keyboard=yes",
    "hw.dPad=yes",
    f"hw.ramSize={mem}",
    "disk.dataPartition.size=4096M",
    "hw.gpu.enabled=yes",
    "hw.gpu.mode=swiftshader_indirect",
])
cfg.write_text("\n".join(lines) + "\n", encoding="utf-8")
PY
fi

RUN_TMP="$(mktemp -d)"
EMU_LOG="${RUN_TMP}/emulator-${EMU_PORT}.log"
EMU_PID=""

cleanup() {
  local rc=$?
  if [[ "$KEEP_RUNNING" == "0" ]]; then
    if [[ -n "$EMU_PID" ]]; then
      printf '[emu_smoke] Tearing down %s (pid=%s)...\n' "$SERIAL" "$EMU_PID" >&2
      "$ADB_BIN" -s "$SERIAL" emu kill >/dev/null 2>&1 || true
      for _ in 1 2 3 4 5 6 7 8 9 10; do
        kill -0 "$EMU_PID" 2>/dev/null || break
        sleep 1
      done
      if kill -0 "$EMU_PID" 2>/dev/null; then
        kill "$EMU_PID" >/dev/null 2>&1 || true
        sleep 1
        kill -9 "$EMU_PID" >/dev/null 2>&1 || true
      fi
      wait "$EMU_PID" >/dev/null 2>&1 || true
    fi
  else
    printf '[emu_smoke] --keep-running set; leaving %s (pid=%s) running.\n' "$SERIAL" "$EMU_PID" >&2
  fi
  rm -rf "$RUN_TMP"
  exit "$rc"
}
trap cleanup EXIT INT TERM

printf '[emu_smoke] Booting headless AVD %s on %s (-no-window -gpu swiftshader_indirect)...\n' "$AVD_NAME" "$SERIAL"
env -u DISPLAY "$EMU_BIN" \
  -avd "$AVD_NAME" \
  -port "$EMU_PORT" \
  -no-window \
  -gpu swiftshader_indirect \
  -no-boot-anim \
  -no-snapshot \
  -no-metrics \
  -memory "$MEMORY_MB" \
  -cores "$CORES" \
  >"$EMU_LOG" 2>&1 &
EMU_PID=$!

BOOTED="0"
BOOT_ELAPSED="0"
for (( i = 1; i <= BOOT_TIMEOUT; i++ )); do
  if ! kill -0 "$EMU_PID" 2>/dev/null; then
    printf '[emu_smoke] ERROR: emulator exited prematurely; log tail:\n' >&2
    tail -n 40 "$EMU_LOG" >&2 || true
    exit 1
  fi
  STATE="$("$ADB_BIN" -s "$SERIAL" shell getprop sys.boot_completed 2>/dev/null | tr -d '\r[:space:]' || true)"
  if [[ "$STATE" == "1" ]]; then
    BOOTED="1"
    BOOT_ELAPSED="$i"
    break
  fi
  sleep 1
done

if [[ "$BOOTED" != "1" ]]; then
  printf '[emu_smoke] ERROR: timed out waiting for %s after %ss; log tail:\n' "$SERIAL" "$BOOT_TIMEOUT" >&2
  tail -n 40 "$EMU_LOG" >&2 || true
  exit 1
fi
printf '[emu_smoke] %s booted in %ss.\n' "$SERIAL" "$BOOT_ELAPSED"

# Wake and dismiss lockscreen so MainActivity renders immediately into screencap
"$ADB_BIN" -s "$SERIAL" shell wm dismiss-keyguard >/dev/null 2>&1 || true
"$ADB_BIN" -s "$SERIAL" shell input keyevent KEYCODE_WAKEUP >/dev/null 2>&1 || true

SMOKE_ARGS=(
  --emulator
  --serial "$SERIAL"
  --package "$PACKAGE"
  --activity "$ACTIVITY"
  --input-mode "$INPUT_MODE"
  --min-free-mb "$MIN_FREE_MB"
)
if [[ -n "$APK_PATH" ]]; then
  SMOKE_ARGS+=(--apk "$APK_PATH")
fi

"$BOARD_SMOKE" "${SMOKE_ARGS[@]}"
if [[ "$REQUIRE_NATIVE_HUB" == "1" ]]; then
  python3 "$SCRIPT_DIR/verify_emu_hub.py" --adb "$ADB_BIN" --serial "$SERIAL" --package "$PACKAGE"
fi
printf '[emu_smoke] PASS: {"avd":"%s","boot_sec":%s,"gpu":"swiftshader_indirect","serial":"%s","status":"PASS"}\n' \
  "$AVD_NAME" "$BOOT_ELAPSED" "$SERIAL"
