#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Zero-touch RK3566 Android box HIL smoke harness:
#   /data free space check -> APK deploy -> Activity launch -> Hub child process alive ->
#   first-frame non-green & non-black PNG check -> AAudio latency/timestamp check ->
#   raw evdev sendevent key sequence (nav, zoom, select, menu, back long-press) ->
#   app and Hub still the same PIDs + no crash/ANR of the package in logcat since launch.
# The Hub checks are skipped, with a WARNING, only on an x86 / x86_64 emulator (see HUB_PROCESS).

set -euo pipefail

SERIAL=""
APK_PATH=""
PACKAGE="org.lumeworkspace.box"
ACTIVITY=".MainActivity"
# The app execs the Hub (liblumehub.so) as a child process (HubSession.kt). Nothing in the
# UI flow checked here depends on it, so a Hub that refuses to start goes unnoticed otherwise.
# Matched with `pgrep -f` against the full command line, which holds the Hub path whether
# the kernel runs it directly or through a binfmt interpreter (ARM translation on x86_64
# emulator images). The [l] keeps the pattern from matching the adb shell that carries it.
#
# One case is exempt, and says so: an emulator whose ABI is x86 or x86_64. The APK ships an
# arm64 Hub, which such an image runs under its ARM translation, and there it dies with
# SIGSEGV on every start while the app relaunches it in a loop. Its liveness then says
# nothing about the product, so the run prints a WARNING and reports
# hub_check=not_checked_translated_abi instead. Wherever the Hub runs natively (a board, an
# arm64 emulator), and whenever the ABI cannot be read, the Hub checks are mandatory.
HUB_PROCESS="liblumehub.so"
HUB_PGREP='/[l]iblumehub\.so'
HUB_CHECK="checked"
EVDEV=""
INPUT_MODE=""
AUDIO_MODE="platform"
EMULATOR_MODE="0"
SHIPPING_CHECK="0"
SHIPPING_STATUS="skipped"
SETTLE_SEC=""
MIN_FREE_MB="512"
REPORT_PATH=""
DRY_RUN="0"
SELF_TEST="0"

# Linux evdev input constants & RK3566 hardware scan codes (Contract 3 / BoxInputStateMachine.kt).
EV_SYN=0
EV_KEY=1
SYN_REPORT=0
KEY_UP=103
KEY_RIGHT=106
KEY_DOWN=108
KEY_MENU=139
KEY_BACK=158
KEY_SELECT=353

usage() {
  cat <<'EOF'
Usage: board_smoke.sh --serial <adb-serial> [options]
       board_smoke.sh --self-test

Options:
  --serial <id>         Target ADB device serial (required unless --self-test)
  --apk <path>          Optional APK path to deploy via adb install -r
  --package <name>      Android package name (default: org.lumeworkspace.box)
  --activity <name>     Launch activity name (default: .MainActivity)
  --evdev <device>      Explicit RK3566 evdev node (default: auto-detect adc-key*)
  --input-mode <mode>   Input injection mode: evdev | keyevent | auto (default: evdev; auto with --emulator)
  --audio-mode <mode>   AudioFlinger check mode: platform | strict (default: platform; strict requires AAudio/app client)
  --shipping-check      Fail-closed shipping gate: verify network ADB (5555) is disabled, ro.adb.secure=1,
                        and no lab lume_adb_persist.rc remains (requires USB ADB serial; incompatible with --emulator)
  --emulator            Enable Android emulator adjustments (AudioFlinger standby check, auto input fallback;
                        on an x86 / x86_64 image the Hub liveness check is skipped with a WARNING)
  --settle-sec <sec>    Seconds to wait after am start before screencap (default: 1.5; 4 with --emulator)
  --min-free-mb <mb>    Minimum free space on /data in MiB (default: 512)
  --report <file.json>  Optional path to write the final JSON summary report
  --dry-run             Validate inputs and print planned HIL steps without touching a device
  --self-test           Run offline synthetic PNG frame-classifier self-tests (pure-green/all-black/valid)
  --help                Show this help text and exit
EOF
}

die() {
  printf '[board_smoke] ERROR: %s\n' "$*" >&2
  exit 1
}

is_uint() {
  [[ "$1" =~ ^[0-9]+$ ]]
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --serial)
      [[ $# -ge 2 ]] || die "--serial requires a value"
      SERIAL="$2"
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
    --evdev)
      [[ $# -ge 2 ]] || die "--evdev requires a value"
      EVDEV="$2"
      shift 2
      ;;
    --input-mode)
      [[ $# -ge 2 ]] || die "--input-mode requires a value"
      INPUT_MODE="$2"
      shift 2
      ;;
    --audio-mode)
      [[ $# -ge 2 ]] || die "--audio-mode requires a value"
      AUDIO_MODE="$2"
      shift 2
      ;;
    --emulator)
      EMULATOR_MODE="1"
      shift
      ;;
    --shipping-check)
      SHIPPING_CHECK="1"
      shift
      ;;
    --settle-sec)
      [[ $# -ge 2 ]] || die "--settle-sec requires a value"
      SETTLE_SEC="$2"
      shift 2
      ;;
    --min-free-mb)
      [[ $# -ge 2 ]] || die "--min-free-mb requires a value"
      MIN_FREE_MB="$2"
      shift 2
      ;;
    --report)
      [[ $# -ge 2 && -n "$2" ]] || die "--report requires a non-empty path"
      REPORT_PATH="$2"
      shift 2
      ;;
    --dry-run)
      DRY_RUN="1"
      shift
      ;;
    --self-test)
      SELF_TEST="1"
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

# Embedded pure-stdlib Python 3 PNG frame analyzer (no Pillow/numpy dependency).
run_frame_analyzer() {
  local mode="$1"
  local target="${2:-}"
  python3 - "$mode" "$target" <<'PY'
import json
import struct
import sys
import zlib
from pathlib import Path

PNG_SIG = b"\x89PNG\r\n\x1a\n"


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def decode_png_rgb(data: bytes):
    if len(data) < 8 or data[:8] != PNG_SIG:
        raise ValueError("not a PNG file")
    pos = 8
    width = height = bit_depth = color_type = 0
    idat_parts = []
    while pos + 8 <= len(data):
        length, ctype = struct.unpack(">I4s", data[pos : pos + 8])
        pos += 8
        if pos + length + 4 > len(data):
            raise ValueError(f"truncated PNG chunk {ctype!r}: length={length}")
        chunk = data[pos : pos + length]
        pos += length + 4  # skip CRC
        if ctype == b"IHDR":
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(">IIBBBBB", chunk)
            if bit_depth != 8 or comp != 0 or filt != 0 or interlace != 0:
                raise ValueError(f"unsupported PNG format: depth={bit_depth} interlace={interlace}")
            if color_type not in (2, 6):
                raise ValueError(f"unsupported PNG color_type={color_type} (need RGB=2 or RGBA=6)")
        elif ctype == b"IDAT":
            idat_parts.append(chunk)
        elif ctype == b"IEND":
            break
    if width <= 0 or height <= 0 or not idat_parts:
        raise ValueError("incomplete PNG image")
    bpp = 3 if color_type == 2 else 4
    stride = width * bpp
    raw = zlib.decompress(b"".join(idat_parts))
    expected = (stride + 1) * height
    if len(raw) < expected:
        raise ValueError(f"truncated PNG scanlines: got {len(raw)}, expected {expected}")

    prev = bytearray(stride)
    pixels = []
    # Sample up to ~20k pixels evenly on large frames for speed while keeping full accuracy on small frames.
    step_y = max(1, height // 140)
    step_x = max(1, width // 140)
    idx = 0
    for y in range(height):
        ftype = raw[idx]
        idx += 1
        row = bytearray(raw[idx : idx + stride])
        idx += stride
        if ftype == 0:
            pass
        elif ftype == 1:
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                up = prev[i]
                up_left = prev[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + _paeth(left, up, up_left)) & 0xFF
        else:
            raise ValueError(f"invalid PNG filter type {ftype}")
        prev = row
        if y % step_y == 0:
            for x in range(0, width, step_x):
                off = x * bpp
                pixels.append((row[off], row[off + 1], row[off + 2]))
    return width, height, pixels


def encode_png(width: int, height: int, row_fn, color_type: int = 2, filter_type: int = 0) -> bytes:
    def chunk(ctype: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(ctype + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + ctype + payload + struct.pack(">I", crc)

    bpp = 3 if color_type == 2 else 4
    stride = width * bpp
    ihdr = struct.pack(">IIBBBBB", width, height, 8, color_type, 0, 0, 0)
    raw = bytearray()
    prev = bytearray(stride)
    for y in range(height):
        curr = bytearray(stride)
        for x in range(width):
            r, g, b = row_fn(x, y)
            off = x * bpp
            curr[off] = r & 0xFF
            curr[off + 1] = g & 0xFF
            curr[off + 2] = b & 0xFF
            if bpp == 4:
                curr[off + 3] = 255
        raw.append(filter_type)
        if filter_type == 0:
            raw.extend(curr)
        elif filter_type == 1:
            for i in range(stride):
                left = curr[i - bpp] if i >= bpp else 0
                raw.append((curr[i] - left) & 0xFF)
        elif filter_type == 2:
            for i in range(stride):
                raw.append((curr[i] - prev[i]) & 0xFF)
        elif filter_type == 3:
            for i in range(stride):
                left = curr[i - bpp] if i >= bpp else 0
                raw.append((curr[i] - ((left + prev[i]) >> 1)) & 0xFF)
        elif filter_type == 4:
            for i in range(stride):
                left = curr[i - bpp] if i >= bpp else 0
                up = prev[i]
                up_left = prev[i - bpp] if i >= bpp else 0
                raw.append((curr[i] - _paeth(left, up, up_left)) & 0xFF)
        else:
            raise ValueError(f"unsupported filter_type {filter_type}")
        prev = curr
    idat = zlib.compress(bytes(raw), level=6)
    return PNG_SIG + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def classify_frame_bytes(data: bytes) -> dict:
    w, h, pixels = decode_png_rgb(data)
    total = len(pixels)
    if total == 0:
        raise ValueError("empty pixel sample")
    sum_r = sum_g = sum_b = 0
    black_cnt = 0
    green_cnt = 0
    for r, g, b in pixels:
        sum_r += r
        sum_g += g
        sum_b += b
        if r <= 12 and g <= 12 and b <= 12:
            black_cnt += 1
        if g >= 80 and g > r + 40 and g > b + 40:
            green_cnt += 1
    mean_r = sum_r / total
    mean_g = sum_g / total
    mean_b = sum_b / total
    mean_luma = 0.299 * mean_r + 0.587 * mean_g + 0.114 * mean_b
    black_ratio = black_cnt / total
    green_ratio = green_cnt / total

    if black_ratio >= 0.98 or mean_luma < 8.0:
        verdict = "all_black"
        ok = False
    elif green_ratio >= 0.85:
        verdict = "pure_green"
        ok = False
    else:
        verdict = "valid_frame"
        ok = True

    return {
        "ok": ok,
        "verdict": verdict,
        "width": w,
        "height": h,
        "sampled_pixels": total,
        "mean_rgb": [round(mean_r, 2), round(mean_g, 2), round(mean_b, 2)],
        "mean_luma": round(mean_luma, 2),
        "black_ratio": round(black_ratio, 4),
        "green_ratio": round(green_ratio, 4),
    }


mode = sys.argv[1]
if mode == "self-test":
    # 1. Pure-green synthetic frames (RGB filter=0 & RGBA filter=1 Sub, matching Android screencap RGBA)
    green_yuv_zero = encode_png(32, 24, lambda x, y: (0, 135, 0), color_type=2, filter_type=0)
    green_bright = encode_png(32, 24, lambda x, y: (4, 240, 8), color_type=6, filter_type=1)
    # 2. All-black synthetic frame (RGBA filter=2 Up)
    all_black = encode_png(32, 24, lambda x, y: (0, 0, 0), color_type=6, filter_type=2)
    # 3. Normal rendered spatial UI frames (RGBA filter=3 Average and filter=4 Paeth)
    def ui_frame(x: int, y: int):
        if 4 <= x <= 27 and 4 <= y <= 19:
            return (60 + x * 4, 110 + y * 3, 200)
        return (24, 28, 36)
    normal_ui_avg = encode_png(32, 24, ui_frame, color_type=6, filter_type=3)
    normal_ui_paeth = encode_png(32, 24, ui_frame, color_type=6, filter_type=4)

    r_g1 = classify_frame_bytes(green_yuv_zero)
    r_g2 = classify_frame_bytes(green_bright)
    r_blk = classify_frame_bytes(all_black)
    r_ok_avg = classify_frame_bytes(normal_ui_avg)
    r_ok_paeth = classify_frame_bytes(normal_ui_paeth)

    assert not r_g1["ok"] and r_g1["verdict"] == "pure_green", f"expected pure_green: {r_g1}"
    assert not r_g2["ok"] and r_g2["verdict"] == "pure_green", f"expected pure_green: {r_g2}"
    assert not r_blk["ok"] and r_blk["verdict"] == "all_black", f"expected all_black: {r_blk}"
    assert r_ok_avg["ok"] and r_ok_avg["verdict"] == "valid_frame", f"expected valid_frame (avg): {r_ok_avg}"
    assert r_ok_paeth["ok"] and r_ok_paeth["verdict"] == "valid_frame", f"expected valid_frame (paeth): {r_ok_paeth}"
    assert r_ok_avg["mean_rgb"] == r_ok_paeth["mean_rgb"], "filter 3 and filter 4 decoded differently"

    # 4. Negative control: truncated PNG chunk length must raise ValueError cleanly
    truncated_rejected = False
    try:
        decode_png_rgb(PNG_SIG + struct.pack(">I4s", 999999, b"IHDR") + b"\x00\x00")
    except ValueError:
        truncated_rejected = True
    assert truncated_rejected, "truncated PNG chunk length was not rejected"

    print(json.dumps({
        "self_test": "PASS",
        "truncated_chunk_rejected": truncated_rejected,
        "cases": {
            "pure_green_yuv_zero": r_g1,
            "pure_green_bright": r_g2,
            "all_black": r_blk,
            "normal_ui": r_ok_paeth,
            "normal_ui_avg": r_ok_avg,
        },
    }, sort_keys=True))
    sys.exit(0)
elif mode == "analyze":
    path = Path(sys.argv[2])
    res = classify_frame_bytes(path.read_bytes())
    print(json.dumps(res, sort_keys=True))
    sys.exit(0 if res["ok"] else 1)
else:
    raise SystemExit(f"unknown analyzer mode: {mode}")
PY
}

if [[ "$SELF_TEST" == "1" ]]; then
  command -v python3 >/dev/null 2>&1 || die "python3 is required for --self-test"
  printf '[board_smoke] Running offline PNG frame-classifier self-test...\n'
  run_frame_analyzer self-test
  printf '[board_smoke] SELF-TEST PASSED.\n'
  exit 0
fi

# Parameter validation for dry-run and live runs
[[ -n "$SERIAL" ]] || die "--serial is required (or pass --self-test)"
[[ "$SERIAL" =~ ^[A-Za-z0-9][A-Za-z0-9._:@-]*$ ]] || die "invalid --serial format: $SERIAL"
[[ "$PACKAGE" =~ ^[A-Za-z0-9._]+$ ]] || die "invalid --package format: $PACKAGE"
[[ "$ACTIVITY" =~ ^[A-Za-z0-9._]+$ ]] || die "invalid --activity format: $ACTIVITY"
if [[ -n "$EVDEV" && ! "$EVDEV" =~ ^/dev/input/event[0-9]+$ ]]; then
  die "invalid --evdev path (expected /dev/input/eventN): $EVDEV"
fi
if [[ -z "$INPUT_MODE" ]]; then
  if [[ "$EMULATOR_MODE" == "1" ]]; then
    INPUT_MODE="auto"
  else
    INPUT_MODE="evdev"
  fi
fi
case "$INPUT_MODE" in
  evdev|keyevent|auto) ;;
  *) die "invalid --input-mode (expected evdev, keyevent, or auto): $INPUT_MODE" ;;
esac
case "$AUDIO_MODE" in
  platform|strict) ;;
  *) die "invalid --audio-mode (expected platform or strict): $AUDIO_MODE" ;;
esac
if [[ "$SHIPPING_CHECK" == "1" ]]; then
  [[ "$EMULATOR_MODE" != "1" ]] || die "--shipping-check cannot be combined with --emulator"
  [[ "$SERIAL" != *:* && "$SERIAL" != *._adb-tls-* && "$SERIAL" != *._adb._tcp* ]] || die "--shipping-check requires a USB ADB serial (network/wireless ADB serial refused: $SERIAL)"
fi
if [[ -z "$SETTLE_SEC" ]]; then
  if [[ "$EMULATOR_MODE" == "1" ]]; then
    SETTLE_SEC="4"
  else
    SETTLE_SEC="1.5"
  fi
fi
[[ "$SETTLE_SEC" =~ ^[0-9]+(\.[0-9]+)?$ ]] || die "invalid --settle-sec (expected non-negative number): $SETTLE_SEC"
if [[ -n "$APK_PATH" ]]; then
  [[ -f "$APK_PATH" && -r "$APK_PATH" ]] || die "APK file not readable: $APK_PATH"
fi
is_uint "$MIN_FREE_MB" || die "--min-free-mb must be a positive integer (got: $MIN_FREE_MB)"
if (( MIN_FREE_MB < 1 )); then
  die "--min-free-mb must be >= 1 (got: $MIN_FREE_MB)"
fi
if [[ -n "$REPORT_PATH" ]]; then
  [[ ! -d "$REPORT_PATH" ]] || die "--report path must be a file, not a directory: $REPORT_PATH"
  REPORT_DIR="$(dirname "$REPORT_PATH")"
  [[ -d "$REPORT_DIR" && -w "$REPORT_DIR" ]] || die "--report parent directory does not exist or is not writable: $REPORT_DIR"
fi

# pgrep prints one PID per line; several Hubs at once come back as "pid,pid".
hub_pid() {
  adb -s "$SERIAL" shell "pgrep -f '${HUB_PGREP}' || true" | tr -d '\r' | awk 'NF { printf "%s%s", sep, $1; sep = "," }'
}

# Best effort, for the log of a failed run only: what the device shows about a Hub that is
# not there (its processes, and any Hub or fatal lines logged since launch).
dump_hub_diagnostics() {
  {
    printf '[board_smoke] Processes matching "lume" on the device:\n'
    adb -s "$SERIAL" shell "ps -A -o PID,PPID,ARGS" 2>/dev/null | tr -d '\r' | grep -i 'lume' || printf '  (none)\n'
    printf '[board_smoke] Hub and fatal log lines since launch (last 40):\n'
    adb -s "$SERIAL" logcat -d -v threadtime -t "$RUN_START" 2>/dev/null | tr -d '\r' \
      | grep -iE 'lumehub|AndroidRuntime|FATAL' | tail -n 40 || printf '  (none)\n'
  } >&2 || true
}

send_key_tap() {
  local dev="$1"
  local code="$2"
  local label="$3"
  if [[ "$DRY_RUN" == "1" ]]; then
    printf '[dry-run] adb -s %s shell "sendevent %s %d %d 1 && sendevent %s %d %d 0 && sleep 0.08 && sendevent %s %d %d 0 && sendevent %s %d %d 0"  # %s\n' \
      "$SERIAL" "$dev" "$EV_KEY" "$code" "$dev" "$EV_SYN" "$SYN_REPORT" \
      "$dev" "$EV_KEY" "$code" "$dev" "$EV_SYN" "$SYN_REPORT" "$label"
    return 0
  fi
  adb -s "$SERIAL" shell \
    "sendevent ${dev} ${EV_KEY} ${code} 1 && sendevent ${dev} ${EV_SYN} ${SYN_REPORT} 0 && sleep 0.08 && sendevent ${dev} ${EV_KEY} ${code} 0 && sendevent ${dev} ${EV_SYN} ${SYN_REPORT} 0"
}

send_key_long_press() {
  local dev="$1"
  local code="$2"
  local hold_sec="$3"
  local label="$4"
  if [[ "$DRY_RUN" == "1" ]]; then
    printf '[dry-run] adb -s %s shell "sendevent %s %d %d 1 && sendevent %s %d %d 0 && sleep %s && sendevent %s %d %d 0 && sendevent %s %d %d 0"  # %s\n' \
      "$SERIAL" "$dev" "$EV_KEY" "$code" "$dev" "$EV_SYN" "$SYN_REPORT" "$hold_sec" \
      "$dev" "$EV_KEY" "$code" "$dev" "$EV_SYN" "$SYN_REPORT" "$label"
    return 0
  fi
  adb -s "$SERIAL" shell \
    "sendevent ${dev} ${EV_KEY} ${code} 1 && sendevent ${dev} ${EV_SYN} ${SYN_REPORT} 0 && sleep ${hold_sec} && sendevent ${dev} ${EV_KEY} ${code} 0 && sendevent ${dev} ${EV_SYN} ${SYN_REPORT} 0"
}

send_keyevent_tap() {
  local keycode="$1"
  local label="$2"
  if [[ "$DRY_RUN" == "1" ]]; then
    printf '[dry-run] adb -s %s shell input keyevent %s  # %s\n' "$SERIAL" "$keycode" "$label"
    return 0
  fi
  adb -s "$SERIAL" shell input keyevent "$keycode"
}

send_keyevent_long_press() {
  local keycode="$1"
  local label="$2"
  if [[ "$DRY_RUN" == "1" ]]; then
    printf '[dry-run] adb -s %s shell input keyevent --longpress %s  # %s\n' "$SERIAL" "$keycode" "$label"
    return 0
  fi
  adb -s "$SERIAL" shell input keyevent --longpress "$keycode"
}

if [[ "$DRY_RUN" == "1" ]]; then
  DEV_PLAN="${EVDEV:-/dev/input/event_auto_adc_keys}"
  PLAN_INPUT="$INPUT_MODE"
  if [[ "$PLAN_INPUT" == "auto" ]]; then
    if [[ -n "$EVDEV" ]]; then
      PLAN_INPUT="evdev"
    else
      PLAN_INPUT="keyevent"
    fi
  fi
  printf '[board_smoke] DRY-RUN plan for serial=%s package=%s activity=%s evdev=%s input_mode=%s audio_mode=%s emulator=%s shipping_check=%s min_free_mb=%s\n' \
    "$SERIAL" "$PACKAGE" "$ACTIVITY" "$DEV_PLAN" "$PLAN_INPUT" "$AUDIO_MODE" "$EMULATOR_MODE" "$SHIPPING_CHECK" "$MIN_FREE_MB"
  printf '[dry-run] adb -s %s wait-for-device\n' "$SERIAL"
  if [[ "$SHIPPING_CHECK" == "1" ]]; then
    printf '[dry-run] adb devices -l  # fail-closed: require %s to be an online usb: transport\n' "$SERIAL"
    printf '[dry-run] adb -s %s shell "getprop persist.internet_adb_enable / persist.adb.tcp.port / service.adb.tcp.port / persist.adb.tls_server.enable / service.adb.tls.port / ro.adb.secure && settings get global adb_wifi_enabled"  # fail-closed shipping network+TLS ADB off + ro.adb.secure=1\n' "$SERIAL"
    printf '[dry-run] adb -s %s shell "ss -ltn || netstat -ltn || /proc/net/tcp*"  # parse local-address column, assert no TCP :5555 listener\n' "$SERIAL"
    printf '[dry-run] adb -s %s shell "test ! -e /vendor/etc/init/lume_adb_persist.rc && test ! -e /data/local/tmp/lume_adb_persist.rc"\n' "$SERIAL"
  fi
  printf '[dry-run] adb -s %s shell "df -h /data && (df -P -k /data 2>/dev/null || df -k /data)"  # assert >= %s MiB\n' "$SERIAL" "$MIN_FREE_MB"
  if [[ -n "$APK_PATH" ]]; then
    printf '[dry-run] adb -s %s install -r %q\n' "$SERIAL" "$APK_PATH"
  fi
  printf '[dry-run] adb -s %s shell "am start -W -n %s/%s" && check no Error + pidof %s + pgrep -f %s (Hub child)\n' "$SERIAL" "$PACKAGE" "$ACTIVITY" "$PACKAGE" "$HUB_PGREP"
  if [[ "$EMULATOR_MODE" == "1" ]]; then
    printf '[dry-run] adb -s %s shell getprop ro.product.cpu.abi  # x86_64 or x86: the arm64 Hub runs under ARM translation and cannot stay up, so Hub liveness is NOT checked (WARNING + hub_check=not_checked_translated_abi); any other answer keeps both Hub checks\n' "$SERIAL"
  fi
  printf '[dry-run] adb -s %s exec-out screencap -p > frame.png && frame_analyzer(non-green, non-black)\n' "$SERIAL"
  if [[ "$AUDIO_MODE" == "strict" ]]; then
    printf '[dry-run] adb -s %s shell dumpsys media.audio_flinger > audio_flinger.txt && require target app/PID audio client + non-zero timestamp/latency on same AudioFlinger thread/stream (strict, no platform fallback)\n' "$SERIAL"
  elif [[ "$EMULATOR_MODE" == "1" ]]; then
    printf '[dry-run] adb -s %s shell dumpsys media.audio_flinger > audio_flinger.txt && check target app audio client or emulator AudioOut output thread (sample rate + HAL frame count)\n' "$SERIAL"
  else
    printf '[dry-run] adb -s %s shell dumpsys media.audio_flinger > audio_flinger.txt && check target app audio client or platform AudioFlinger output thread (sample rate + HAL frame count)\n' "$SERIAL"
  fi
  if [[ "$PLAN_INPUT" == "keyevent" ]]; then
    send_keyevent_tap "KEYCODE_DPAD_RIGHT" "KEYCODE_DPAD_RIGHT (22): switch tile focus"
    send_keyevent_tap "KEYCODE_DPAD_UP" "KEYCODE_DPAD_UP (19): focus zoom in"
    send_keyevent_tap "KEYCODE_DPAD_DOWN" "KEYCODE_DPAD_DOWN (20): focus zoom out"
    send_keyevent_tap "KEYCODE_DPAD_CENTER" "KEYCODE_DPAD_CENTER (23): enter TileControl"
    send_keyevent_long_press "KEYCODE_BACK" "KEYCODE_BACK (4) long-press: reclaim TileControl -> BoxNav + release_all"
    send_keyevent_tap "KEYCODE_MENU" "KEYCODE_MENU (82): open HUD menu"
    send_keyevent_tap "KEYCODE_MENU" "KEYCODE_MENU (82): close HUD menu"
  else
    send_key_tap "$DEV_PLAN" "$KEY_RIGHT" "KEY_RIGHT (106): switch tile focus"
    send_key_tap "$DEV_PLAN" "$KEY_UP" "KEY_UP (103): focus zoom in"
    send_key_tap "$DEV_PLAN" "$KEY_DOWN" "KEY_DOWN (108): focus zoom out"
    send_key_tap "$DEV_PLAN" "$KEY_SELECT" "KEY_SELECT (353): enter TileControl"
    send_key_long_press "$DEV_PLAN" "$KEY_BACK" "1.2" "KEY_BACK (158) >=1s long-press: reclaim TileControl -> BoxNav + release_all"
    send_key_tap "$DEV_PLAN" "$KEY_MENU" "KEY_MENU (139): open HUD menu"
    send_key_tap "$DEV_PLAN" "$KEY_MENU" "KEY_MENU (139): close HUD menu"
  fi
  printf '[dry-run] adb -s %s shell "pidof %s; pgrep -f %s"  # assert both PIDs unchanged since launch\n' "$SERIAL" "$PACKAGE" "$HUB_PGREP"
  printf '[dry-run] adb -s %s logcat -d -t <launch time>  # assert no FATAL EXCEPTION / native crash / ANR of %s\n' "$SERIAL" "$PACKAGE"
  if [[ -n "$REPORT_PATH" ]]; then
    printf '[dry-run] write summary JSON report -> %s\n' "$REPORT_PATH"
  fi
  EMU_JSON_BOOL="false"
  if [[ "$EMULATOR_MODE" == "1" ]]; then
    EMU_JSON_BOOL="true"
  fi
  SHIPPING_JSON_BOOL="false"
  if [[ "$SHIPPING_CHECK" == "1" ]]; then
    SHIPPING_JSON_BOOL="true"
  fi
  printf '[board_smoke] DRY-RUN summary: {"audio_mode":"%s","dry_run":true,"emulator":%s,"input_mode":"%s","package":"%s","activity":"%s","serial":"%s","shipping_check":%s,"steps":7}\n' \
    "$AUDIO_MODE" "$EMU_JSON_BOOL" "$PLAN_INPUT" "$PACKAGE" "$ACTIVITY" "$SERIAL" "$SHIPPING_JSON_BOOL"
  exit 0
fi

# Fail-closed shipping gate: verify USB transport, ensure network/TLS ADB is disabled, and verify no lab persistence rc remains.
run_shipping_adb_check() {
  local devices_out
  devices_out="$(adb devices -l 2>/dev/null | tr -d '\r')" \
    || die "shipping_check: failed to query 'adb devices -l' to verify USB transport"
  python3 -c '
import sys
serial = sys.argv[1]
matched = False
for line in sys.stdin.read().splitlines():
    parts = line.split()
    if len(parts) < 2 or parts[0] != serial:
        continue
    if parts[1] != "device":
        print(f"[board_smoke] shipping_check: serial {serial} is not in online device state (got {parts[1]})", file=sys.stderr)
        sys.exit(1)
    has_usb = any(tok.startswith("usb:") and len(tok) > 4 for tok in parts[2:])
    if not has_usb:
        print(f"[board_smoke] shipping_check: serial {serial} lacks a usb: transport token in adb devices -l: {line}", file=sys.stderr)
        sys.exit(1)
    matched = True
    break
if not matched:
    print(f"[board_smoke] shipping_check: serial {serial} not found in adb devices -l", file=sys.stderr)
    sys.exit(1)
' "$SERIAL" <<<"$devices_out" || die "shipping_check: unable to confirm USB ADB transport for serial '${SERIAL}'"

  local prop_internet prop_persist_port prop_service_port prop_tls_enable prop_tls_port prop_wifi_adb prop_secure
  prop_internet="$(adb -s "$SERIAL" shell "getprop persist.internet_adb_enable" | tr -d '\r[:space:]')" \
    || die "shipping_check: failed to read persist.internet_adb_enable"
  prop_persist_port="$(adb -s "$SERIAL" shell "getprop persist.adb.tcp.port" | tr -d '\r[:space:]')" \
    || die "shipping_check: failed to read persist.adb.tcp.port"
  prop_service_port="$(adb -s "$SERIAL" shell "getprop service.adb.tcp.port" | tr -d '\r[:space:]')" \
    || die "shipping_check: failed to read service.adb.tcp.port"
  prop_tls_enable="$(adb -s "$SERIAL" shell "getprop persist.adb.tls_server.enable" | tr -d '\r[:space:]')" \
    || die "shipping_check: failed to read persist.adb.tls_server.enable"
  prop_tls_port="$(adb -s "$SERIAL" shell "getprop service.adb.tls.port" | tr -d '\r[:space:]')" \
    || die "shipping_check: failed to read service.adb.tls.port"
  prop_wifi_adb="$(adb -s "$SERIAL" shell "settings get global adb_wifi_enabled" | tr -d '\r[:space:]')" \
    || die "shipping_check: failed to read settings global adb_wifi_enabled"
  prop_secure="$(adb -s "$SERIAL" shell "getprop ro.adb.secure" | tr -d '\r[:space:]')" \
    || die "shipping_check: failed to read ro.adb.secure"

  case "$prop_internet" in
    ""|0) ;;
    *) die "shipping_check: persist.internet_adb_enable must be 0 or unset (got '${prop_internet}')" ;;
  esac
  case "$prop_persist_port" in
    ""|0|-1) ;;
    *) die "shipping_check: persist.adb.tcp.port must be unset/0/-1 (got '${prop_persist_port}')" ;;
  esac
  case "$prop_service_port" in
    ""|0|-1) ;;
    *) die "shipping_check: service.adb.tcp.port must be unset/0/-1 (got '${prop_service_port}')" ;;
  esac
  case "$prop_tls_enable" in
    ""|0|false) ;;
    *) die "shipping_check: persist.adb.tls_server.enable must be 0/false/unset (got '${prop_tls_enable}')" ;;
  esac
  case "$prop_tls_port" in
    ""|0|-1) ;;
    *) die "shipping_check: service.adb.tls.port must be unset/0/-1 (got '${prop_tls_port}')" ;;
  esac
  case "$prop_wifi_adb" in
    ""|0|null) ;;
    *) die "shipping_check: settings global adb_wifi_enabled must be 0/null/unset (got '${prop_wifi_adb}')" ;;
  esac
  [[ "$prop_secure" == "1" ]] || die "shipping_check: ro.adb.secure must be 1 (got '${prop_secure}')"

  local listen_src="" listen_out=""
  if listen_out="$(adb -s "$SERIAL" shell "ss -ltn" 2>/dev/null | tr -d '\r')" && [[ -n "$listen_out" ]] && printf '%s\n' "$listen_out" | grep -qiE '(^State|LISTEN|Local Address)'; then
    listen_src="ss"
  elif listen_out="$(adb -s "$SERIAL" shell "netstat -ltn" 2>/dev/null | tr -d '\r')" && [[ -n "$listen_out" ]] && printf '%s\n' "$listen_out" | grep -qiE '(^Proto|LISTEN|Local Address)'; then
    listen_src="netstat"
  elif listen_out="$(adb -s "$SERIAL" shell "cat /proc/net/tcp /proc/net/tcp6 2>/dev/null" | tr -d '\r')" && [[ -n "$listen_out" ]] && printf '%s\n' "$listen_out" | grep -q 'local_address'; then
    listen_src="proc"
  else
    die "shipping_check: unable to inspect listening TCP sockets via ss, netstat, or /proc/net/tcp*"
  fi

  python3 -c '
import sys
src = sys.argv[1]
text = sys.stdin.read()
if src == "ss":
    for line in text.splitlines():
        parts = line.split()
        if len(parts) < 4:
            continue
        if parts[0].upper() == "LISTEN":
            local_addr = parts[3]
        elif len(parts) >= 5 and parts[1].upper() == "LISTEN":
            local_addr = parts[4]
        else:
            continue
        if ":" in local_addr and local_addr.rsplit(":", 1)[1] == "5555":
            print(f"[board_smoke] shipping_check detected :5555 listener ({src}): {line}", file=sys.stderr)
            sys.exit(1)
elif src == "netstat":
    for line in text.splitlines():
        parts = line.split()
        if len(parts) < 4 or not parts[0].lower().startswith("tcp"):
            continue
        if len(parts) >= 6 and parts[5].upper() != "LISTEN":
            continue
        local_addr = parts[3]
        if ":" in local_addr and local_addr.rsplit(":", 1)[1] == "5555":
            print(f"[board_smoke] shipping_check detected :5555 listener ({src}): {line}", file=sys.stderr)
            sys.exit(1)
elif src == "proc":
    for line in text.splitlines():
        parts = line.split()
        if len(parts) >= 4 and parts[3].upper() == "0A" and ":" in parts[1]:
            port_hex = parts[1].rsplit(":", 1)[1].upper()
            if port_hex == "15B3":
                print(f"[board_smoke] shipping_check detected :5555 listener (proc): {line}", file=sys.stderr)
                sys.exit(1)
else:
    sys.exit(1)
' "$listen_src" <<<"$listen_out" || die "shipping_check: TCP port 5555 (network ADB) is listening on shipping device"

  local rc_state
  rc_state="$(adb -s "$SERIAL" shell 'if [ -e /vendor/etc/init/lume_adb_persist.rc ] || [ -e /data/local/tmp/lume_adb_persist.rc ]; then echo FOUND; else echo CLEAN; fi' | tr -d '\r[:space:]')" \
    || die "shipping_check: failed to inspect lab ADB persistence init scripts"
  [[ "$rc_state" == "CLEAN" ]] || die "shipping_check: lab ADB persistence rc file is present on shipping device (got '${rc_state}')"

  SHIPPING_STATUS="passed"
  printf '[board_smoke] Shipping network-ADB gate PASS (persist.internet_adb_enable=%s, ro.adb.secure=%s, listener_source=%s)\n' \
    "${prop_internet:-unset}" "$prop_secure" "$listen_src"
}

# Live RK3566 board smoke execution
command -v adb >/dev/null 2>&1 || die "adb binary not found in PATH"
command -v python3 >/dev/null 2>&1 || die "python3 is required for frame analysis"

adb -s "$SERIAL" wait-for-device

if [[ "$SHIPPING_CHECK" == "1" ]]; then
  run_shipping_adb_check
fi

# Step 1: Check /data free space (handles both Toybox 6-col and BusyBox wrapped 5-col df)
DF_HUMAN="$(adb -s "$SERIAL" shell df -h /data | tr -d '\r')"
printf '[board_smoke] /data disk usage:\n%s\n' "$DF_HUMAN"
AVAIL_KB="$(adb -s "$SERIAL" shell "df -P -k /data 2>/dev/null || df -k /data" | tr -d '\r' | awk 'NR > 1 && NF >= 5 && $(NF-1) ~ /^[0-9]+%$/ { avail = $(NF-2) } END { print avail }')"
is_uint "$AVAIL_KB" || die "failed to parse /data free KB: '$AVAIL_KB'"
AVAIL_MB="$(( AVAIL_KB / 1024 ))"
if (( AVAIL_MB < MIN_FREE_MB )); then
  die "insufficient /data space: ${AVAIL_MB} MiB < ${MIN_FREE_MB} MiB"
fi

# Step 2: Optional APK install
if [[ -n "$APK_PATH" ]]; then
  printf '[board_smoke] Installing APK %s...\n' "$APK_PATH"
  adb -s "$SERIAL" install -r "$APK_PATH"
fi

# Step 3: Launch Activity and assert launch succeeded + app process and Hub child alive
# Device-clock mark so the crash scan after the key sequence only reads this run's log lines.
RUN_START="$(adb -s "$SERIAL" shell "date '+%m-%d %H:%M:%S.000'" | tr -d '\r')"
[[ "$RUN_START" =~ ^[0-9]{2}-[0-9]{2}\ [0-9]{2}:[0-9]{2}:[0-9]{2}\.000$ ]] || die "failed to read the device clock: '$RUN_START'"
printf '[board_smoke] Launching %s/%s...\n' "$PACKAGE" "$ACTIVITY"
AM_OUT="$(adb -s "$SERIAL" shell "am start -W -n ${PACKAGE}/${ACTIVITY}" | tr -d '\r')"
printf '%s\n' "$AM_OUT"
if printf '%s\n' "$AM_OUT" | grep -Eq '(^Error:|Exception)'; then
  die "am start reported launch failure"
fi
sleep "$SETTLE_SEC"
APP_PID="$(adb -s "$SERIAL" shell "pidof ${PACKAGE} || true" | tr -d '\r[:space:]')"
[[ -n "$APP_PID" ]] || die "application process ${PACKAGE} is not running after am start"
# The one exemption from the Hub checks (see HUB_PROCESS). Only these two ABI answers
# qualify; no answer, or any other one, keeps the checks.
DEVICE_ABI=""
if [[ "$EMULATOR_MODE" == "1" ]]; then
  DEVICE_ABI="$(adb -s "$SERIAL" shell "getprop ro.product.cpu.abi" 2>/dev/null | tr -d '\r[:space:]' || true)"
  case "$DEVICE_ABI" in
    x86_64|x86) HUB_CHECK="not_checked_translated_abi" ;;
  esac
fi
HUB_PID=""
if [[ "$HUB_CHECK" == "checked" ]]; then
  # Up to 10 s: a cold board can take a few seconds to exec the Hub after the activity is up.
  for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    HUB_PID="$(hub_pid)"
    [[ -z "$HUB_PID" ]] || break
    sleep 0.5
  done
  [[ -n "$HUB_PID" ]] || dump_hub_diagnostics
  [[ -n "$HUB_PID" ]] || die "Hub process ${HUB_PROCESS} is not running after app start (pairing and the tile bus are dead; check the Hub state directory and trust store)"
  [[ "$HUB_PID" != *,* ]] || die "more than one Hub process ${HUB_PROCESS} is running after app start (pids ${HUB_PID}); expected exactly one"
  printf '[board_smoke] App pid=%s, Hub pid=%s\n' "$APP_PID" "$HUB_PID"
else
  HUB_WARNING="Hub liveness was NOT checked: this emulator's ABI is ${DEVICE_ABI}, so the arm64 Hub (${HUB_PROCESS}) runs under ARM translation, where it crashes on every start. Only a run on an arm64 device or emulator shows that the Hub starts and stays up."
  printf '[board_smoke] WARNING: %s\n' "$HUB_WARNING"
  if [[ "${GITHUB_ACTIONS:-}" == "true" ]]; then
    printf '::warning title=board_smoke::%s\n' "$HUB_WARNING"
  fi
  printf '[board_smoke] App pid=%s\n' "$APP_PID"
fi

# Step 4: Capture first frame and assert non-green & non-black
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT
TMP_FRAME="${TMP_DIR}/frame.png"
MAX_FRAME_ATTEMPTS=1
if [[ "$EMULATOR_MODE" == "1" ]]; then
  MAX_FRAME_ATTEMPTS=3
fi
FRAME_JSON=""
for (( attempt = 1; attempt <= MAX_FRAME_ATTEMPTS; attempt++ )); do
  adb -s "$SERIAL" exec-out screencap -p > "$TMP_FRAME"
  [[ -s "$TMP_FRAME" ]] || die "screencap produced an empty frame"
  if FRAME_JSON="$(run_frame_analyzer analyze "$TMP_FRAME")"; then
    break
  fi
  if (( attempt < MAX_FRAME_ATTEMPTS )) && printf '%s' "$FRAME_JSON" | grep -q '"all_black"'; then
    printf '[board_smoke] Frame attempt %d/%d still black during cold emulator start; retrying...\n' "$attempt" "$MAX_FRAME_ATTEMPTS" >&2
    sleep 2
    continue
  fi
  die "first-frame check FAILED: ${FRAME_JSON:-invalid png}"
done
printf '[board_smoke] First-frame check PASS: %s\n' "$FRAME_JSON"

# Step 5: Inspect AAudio output stream & latency/timestamp baseline via temp files (avoids E2BIG)
AF_FILE="${TMP_DIR}/audio_flinger.txt"
AAUDIO_FILE="${TMP_DIR}/media_aaudio.txt"
LOG_FILE="${TMP_DIR}/logcat.txt"
adb -s "$SERIAL" shell dumpsys media.audio_flinger | tr -d '\r' > "$AF_FILE" || true
adb -s "$SERIAL" shell dumpsys media.aaudio 2>/dev/null | tr -d '\r' > "$AAUDIO_FILE" || true
adb -s "$SERIAL" logcat -d -t 200 2>/dev/null | tr -d '\r' > "$LOG_FILE" || true
AUDIO_JSON="$(python3 - "$AF_FILE" "$AAUDIO_FILE" "$LOG_FILE" "$APP_PID" "$PACKAGE" "$EMULATOR_MODE" "$AUDIO_MODE" <<'PY'
import json
import re
import sys
from pathlib import Path

af = Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
aaudio = Path(sys.argv[2]).read_text(encoding="utf-8", errors="replace")
log = Path(sys.argv[3]).read_text(encoding="utf-8", errors="replace")
app_pid = sys.argv[4].strip()
package = sys.argv[5].strip()
emulator_mode = sys.argv[6].strip() == "1"
requested_mode = sys.argv[7].strip() or "platform"

# Split AudioFlinger dump by thread/stream sections so strict mode requires an
# ACTIVE playback track/stream owned by the target PID with its own non-zero
# progress/timebase (never accepting active=no tracks or borrowing a shared
# mixer thread global HAL latency while another process is playing).
sections = re.split(
    r"(?m)^(?=(?:Output thread\s+0x|Input thread\s+0x|Mmap(?:Playback|Capture)?Thread|PlaybackThread|RecordThread|DirectOutputThread|OffloadThread|AAudio\b))",
    af,
)
lat_re = re.compile(
    r"(?:HAL latency|Output latency|latency)[^\n0-9]*([1-9][0-9]*(?:\.[0-9]+)?|0\.[0-9]*[1-9][0-9]*)\s*ms",
    re.IGNORECASE,
)
ts_re = re.compile(r"(?:timestamp|framePosition|framesWritten|Presentation)[^\n0-9]*([1-9][0-9]*)", re.IGNORECASE)
# Android 11 AudioFlinger Tracks.cpp#708 row:
#   [FastIdx] [Type] <Id> <Active:yes|no> <ClientPID> ... <Server:8hex> <FrmCnt[r]> <FrmRdy[r]> [F] <Underruns[*|<]> <Flushed> [Bit] [Smpl]
# Examples: "F1 S 52 yes 4242 ... 0004A200 960r 960 A 0* 0", "F1 S 52 yes 4242 ... 0004A200 960r 960r A 0< 0"
track_row_re = re.compile(r"^\s*(?:[A-Za-z][A-Za-z0-9]*\s+){0,2}(\d+)\s+(yes|no)\s+(\d+)\b(.*)$", re.IGNORECASE)
track_progress_re = re.compile(
    r"\b(?:0x)?([0-9a-fA-F]{8})\s+\d+[A-Za-z]?\s+(\d+)[A-Za-z]?\s+(?:[A-Za-z]\s+)?\d+[*<]?\s+\d+(?:\s+\S+){0,2}\s*$"
)
# Android 11 AudioFlinger MmapThread::dumpInternals_l (Threads.cpp#9428):
#   Session: 105 port Id: 41
mmap_thread_port_re = re.compile(
    r"^\s*Session:\s*\d+\s+port\s+Id:\s*(\d+)\b",
    re.IGNORECASE | re.MULTILINE,
)
# Android 11 AudioFlinger MmapTrack::appendDump (Tracks.cpp#2790):
#   Client Session Port Id  Format Chn mask  SRate Flags Usg CT
#     4242     105      52 00000001 00000003  48000 0x000   1  2
mmap_track_row_re = re.compile(
    r"^\s*(\d+)\s+\d+\s+(\d+)\s+[0-9A-Fa-f]{8}\s+[0-9A-Fa-f]{8}\s+[1-9]\d*\s+0x[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s*$"
)
# Android 11 AAudioService dump (dumpsys media.aaudio):
# - Shared MMAP stream (AAudioServiceStreamShared::dump, 13 columns with Write#/Read#):
#     0x00000001 10132     52 yes     4      1    96    2      384     48000     47904      96       0
# - Exclusive MMAP stream (AAudioServiceStreamBase::dump under AAudioServiceEndpoint::dump
#   Registered Streams, 9 columns ending at Capacity with no Write#/Read#):
#     0x00000001 10132     52 yes     4      1    96    2      384
# - Exclusive MMAP endpoint (AAudioServiceEndpointMMAP::dump):
#     MMAP: framesTransferred = 48000, HW nanos = ..., port handle = 41, audio data FD = 15
aaudio_shared_re = re.compile(
    r"^\s*(?:[A-Za-z]\s+)?0x[0-9a-fA-F]+\s+\d+\s+(\d+)\s+(yes|no)\s+\S+\s+\S+\s+\d+\s+\d+\s+\d+\s+(\d+)\s+(\d+)\b",
    re.IGNORECASE,
)
aaudio_excl_running_re = re.compile(
    r"^\s*(?:[A-Za-z]\s+)?0x[0-9a-fA-F]+\s+\d+\s+(\d+)\s+yes\s+\S+\s+\S+\s+\d+\s+\d+\s+\d+\s*$",
    re.IGNORECASE,
)
aaudio_mmap_ep_re = re.compile(
    r"MMAP:\s*framesTransferred\s*=\s*(\d+)\b[^\n]*\bport handle\s*=\s*(\d+)\b",
    re.IGNORECASE,
)
aaudio_section_break_re = re.compile(
    r"^\s*(?:---+|\w*Endpoint\b|SHARED\b|LEGACY\b|EXCLUSIVE\b)",
    re.IGNORECASE,
)
aaudio_shared_active_ports = set()
aaudio_mmap_ep_running_excl_streams = set()
cur_ep_port = None
cur_ep_active = False
in_registered_streams = False
for aln in aaudio.splitlines():
    m_ep = aaudio_mmap_ep_re.search(aln)
    if m_ep:
        frames_xfer, ep_port = m_ep.groups()
        cur_ep_port = ep_port
        cur_ep_active = int(frames_xfer) > 0
        in_registered_streams = False
        continue
    if aaudio_section_break_re.match(aln):
        cur_ep_port = None
        cur_ep_active = False
        in_registered_streams = False
        continue
    if re.search(r"\bRegistered Streams\s*:", aln, re.IGNORECASE):
        in_registered_streams = True
        continue
    m_sh = aaudio_shared_re.match(aln)
    if m_sh:
        port_id, running, write_cnt, read_cnt = m_sh.groups()
        if running.lower() == "yes" and (int(write_cnt) > 0 or int(read_cnt) > 0):
            aaudio_shared_active_ports.add(port_id)
        continue
    if cur_ep_port is not None and cur_ep_active and in_registered_streams:
        m_ex = aaudio_excl_running_re.match(aln)
        if m_ex:
            aaudio_mmap_ep_running_excl_streams.add((cur_ep_port, m_ex.group(1)))
inactive_re = re.compile(
    r"\b(?:active\s*[:=]\s*(?:no|false|0)|inactive|paused|stopped|disconnected|closed|idle)\b",
    re.IGNORECASE,
)
pid_line_re = (
    re.compile(
        rf"(?:\b(?:pid|client)[=:\s]+{re.escape(app_pid)}\b"
        rf"|\b{re.escape(app_pid)}\b[^\n]*(?:track|client|stream|audio|mmap|aaudio))",
        re.IGNORECASE,
    )
    if app_pid
    else None
)

def track_row_has_own_timebase(rest: str) -> bool:
    if ts_re.search(rest) or lat_re.search(rest):
        return True
    m_prog = track_progress_re.search(rest)
    if m_prog:
        return int(m_prog.group(1), 16) > 0 or int(m_prog.group(2)) > 0
    return False

has_app_audio_client = False
app_valid_sections = []
app_latencies = []
for sec in sections:
    if not sec.strip():
        continue
    header_line = sec.splitlines()[0]
    if re.match(r"^(?:Input thread\s+0x|RecordThread|MmapCaptureThread)", header_line, re.IGNORECASE):
        continue
    sec_is_mmap = bool(re.search(r"(?:\(\s*MMAP\s*\)|\bMmapPlaybackThread\b)", header_line, re.IGNORECASE))
    m_ep_port = mmap_thread_port_re.search(sec) if sec_is_mmap else None
    sec_mmap_endpoint_port = m_ep_port.group(1) if m_ep_port else None
    sec_has_zero_active_clients = bool(re.search(r"(?:Active clients:\s*0\b|\bNo active clients\b)", sec, re.IGNORECASE))
    sec_in_standby = bool(re.search(r"\bStandby:\s*yes\b", sec, re.IGNORECASE))
    sec_lats = lat_re.findall(sec)
    sec_valid = False
    sec_line_lats = []

    for ln in sec.splitlines():
        m_track = track_row_re.match(ln)
        if m_track:
            _tid, active_flag, client_pid, rest = m_track.groups()
            if app_pid and client_pid == app_pid:
                has_app_audio_client = True
                if active_flag.lower() == "yes" and track_row_has_own_timebase(rest):
                    sec_valid = True
                    row_lats = lat_re.findall(rest)
                    if row_lats:
                        sec_line_lats.append(float(row_lats[0]))
            continue

        if sec_is_mmap:
            m_mmap = mmap_track_row_re.match(ln)
            if m_mmap:
                client_pid, port_id = m_mmap.groups()
                if app_pid and client_pid == app_pid:
                    has_app_audio_client = True
                    if not sec_has_zero_active_clients and not sec_in_standby:
                        # Require explicit per-stream evidence in dumpsys media.aaudio:
                        # either a running shared MMAP stream with non-zero FIFO progress,
                        # or an explicit running exclusive stream registered under this
                        # MmapPlaybackThread endpoint port Id with framesTransferred > 0.
                        if port_id in aaudio_shared_active_ports:
                            sec_valid = True
                        elif (
                            sec_mmap_endpoint_port is not None
                            and (sec_mmap_endpoint_port, port_id) in aaudio_mmap_ep_running_excl_streams
                        ):
                            sec_valid = True
                continue

        owns_line = (bool(package) and package in ln) or (pid_line_re is not None and bool(pid_line_re.search(ln)))
        if not owns_line:
            continue
        has_app_audio_client = True
        if inactive_re.search(ln) or sec_has_zero_active_clients:
            continue
        line_lats = lat_re.findall(ln)
        line_tss = ts_re.findall(ln)
        if line_lats or line_tss:
            sec_valid = True
            if line_lats:
                sec_line_lats.append(float(line_lats[0]))

    if sec_valid:
        app_valid_sections.append(sec)
        if sec_line_lats:
            app_latencies.append(sec_line_lats[0])
        elif sec_lats:
            app_latencies.append(float(sec_lats[0]))

has_aaudio_mmap = any(bool(re.search(r"\b(AAudio|MMAP)\b", sec, re.IGNORECASE)) for sec in app_valid_sections) or (
    bool(app_valid_sections) and bool(re.search(r"\b(AAudio|lume_audio)\b", log, re.IGNORECASE))
)
global_lat_matches = lat_re.findall(af)
global_ts_matches = ts_re.findall(af)
if app_latencies:
    latency_ms = app_latencies[0]
elif requested_mode == "strict":
    latency_ms = 0.0
else:
    latency_ms = float(global_lat_matches[0]) if global_lat_matches else 0.0

if requested_mode == "strict":
    has_nonzero_ts = bool(app_valid_sections)
else:
    has_nonzero_ts = bool(app_valid_sections) or bool(global_ts_matches) or latency_ms > 0.0

strict_ok = bool(app_valid_sections)

# Headless ranchu emulator and v0.6.0 box (no in-app audio client yet) verify that
# AudioFlinger owns a healthy output thread with sample rate + HAL frame count.
out_thread_matches = re.findall(r"Output thread\s+0x[0-9a-fA-F]+,\s*name\s+(\S+).*?type\s+\d+\s*\((MIXER|DIRECT|OFFLOAD|MMAP)\)", af)
sr_matches = re.findall(r"Sample rate:\s*([1-9][0-9]*)\s*Hz", af)
hal_fc_matches = re.findall(r"HAL frame count:\s*([1-9][0-9]*)", af)
platform_output_ok = bool(out_thread_matches) and bool(sr_matches) and bool(hal_fc_matches)

if strict_ok:
    ok = True
    audio_mode = "strict_aaudio"
elif requested_mode == "platform" and emulator_mode and platform_output_ok:
    ok = True
    audio_mode = "emulator_audioflinger"
elif requested_mode == "platform" and platform_output_ok:
    ok = True
    audio_mode = "platform_audioflinger"
else:
    ok = False
    if requested_mode == "strict":
        audio_mode = "strict_aaudio"
    elif emulator_mode:
        audio_mode = "emulator_audioflinger"
    else:
        audio_mode = "platform_audioflinger"

res = {
    "ok": ok,
    "audio_mode": audio_mode,
    "aaudio_or_mmap_detected": has_aaudio_mmap,
    "app_audio_client_detected": has_app_audio_client,
    "latency_ms": latency_ms,
    "nonzero_timebase_detected": has_nonzero_ts,
}
if requested_mode == "platform":
    res["output_thread_detected"] = bool(out_thread_matches)
    res["sample_rate_hz"] = int(sr_matches[0]) if sr_matches else 0
    res["hal_frame_count"] = int(hal_fc_matches[0]) if hal_fc_matches else 0
print(json.dumps(res, sort_keys=True))
sys.exit(0 if ok else 1)
PY
)" || die "AAudio / AudioFlinger verification FAILED: ${AUDIO_JSON:-no output}"
printf '[board_smoke] AAudio/AudioFlinger check PASS: %s\n' "$AUDIO_JSON"

# Step 6: Detect RK3566 evdev keypad node(s) or use input keyevent fallback when configured.
# RK3566 boards can split buttons across multiple nodes (e.g., adc-keys for MENU/BACK and
# adc-key2s for DPAD/SELECT); route each scancode to the node whose KEY capabilities match.
RESOLVED_INPUT_MODE="$INPUT_MODE"
DEV_RIGHT="$EVDEV"
DEV_UP="$EVDEV"
DEV_DOWN="$EVDEV"
DEV_SELECT="$EVDEV"
DEV_BACK="$EVDEV"
DEV_MENU="$EVDEV"
if [[ "$RESOLVED_INPUT_MODE" == "evdev" || "$RESOLVED_INPUT_MODE" == "auto" ]]; then
  if [[ -z "$EVDEV" ]]; then
    PROC_EVDEV="$(adb -s "$SERIAL" shell "cat /proc/bus/input/devices 2>/dev/null || true" | tr -d '\r' | awk '
      /^N: Name=/ { match_dev = (tolower($0) ~ /adc-key|rk.*key|keypad|gpio-key/) }
      /^H: Handlers=/ && match_dev {
        sub(/^H: Handlers=/, "")
        for (i = 1; i <= NF; i++) {
          if ($i ~ /^event[0-9]+$/) { print "/dev/input/" $i; exit }
        }
      }
    ')"
    GETEVENT_CAPS="${TMP_DIR}/getevent_caps.txt"
    adb -s "$SERIAL" shell "getevent -p 2>/dev/null || true" | tr -d '\r' > "$GETEVENT_CAPS" || true
    SPLIT_MAP="$(python3 - "$GETEVENT_CAPS" "$KEY_RIGHT" "$KEY_UP" "$KEY_DOWN" "$KEY_SELECT" "$KEY_BACK" "$KEY_MENU" <<'PY'
import re
import sys
from pathlib import Path

caps_text = Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
codes = [int(c) for c in sys.argv[2:]]
name_re = re.compile(r"adc-key|rk.*key|keypad|gpio-key", re.IGNORECASE)

devices = []
cur_dev = None
cur_name = ""
in_key = False
cur_keys = set()
for line in caps_text.splitlines():
    m_dev = re.match(r"^\s*add device \d+:\s*(/dev/input/event\d+)\s*$", line)
    if m_dev:
        if cur_dev:
            devices.append((cur_dev, cur_name, cur_keys))
        cur_dev = m_dev.group(1)
        cur_name = ""
        in_key = False
        cur_keys = set()
        continue
    m_name = re.match(r'^\s*name:\s*"(.*)"\s*$', line)
    if m_name and cur_dev:
        cur_name = m_name.group(1)
        continue
    m_key = re.match(r"^\s*KEY\s*\(0001\):\s*(.*)$", line)
    if m_key and cur_dev:
        in_key = True
        for raw_tok in m_key.group(1).split():
            # Android getevent -p appends '*' to keys currently held down (e.g. 0161*).
            tok = raw_tok.rstrip("*")
            if re.fullmatch(r"[0-9a-fA-F]+", tok):
                cur_keys.add(int(tok, 16))
        continue
    if in_key:
        if re.match(r"^\s{6,}[0-9a-fA-F]", line):
            for raw_tok in line.split():
                tok = raw_tok.rstrip("*")
                if re.fullmatch(r"[0-9a-fA-F]+", tok):
                    cur_keys.add(int(tok, 16))
        else:
            in_key = False
if cur_dev:
    devices.append((cur_dev, cur_name, cur_keys))

keypads = [(d, k) for d, n, k in devices if name_re.search(n)]
resolved = []
missing = []
# Never route scan codes blindly when getevent -p yields no capability data;
# treat absent capability data as unverified so evdev fails loudly and auto falls back.
for code in codes:
    dev = next((d for d, k in keypads if code in k), "")
    if not dev:
        missing.append(str(code))
    resolved.append(dev)
unique = []
for d in resolved:
    if d and d not in unique:
        unique.append(d)
print("|".join([",".join(unique), ",".join(missing)] + resolved))
PY
)"
    IFS='|' read -r EVDEV MISSING_KEYS DEV_RIGHT DEV_UP DEV_DOWN DEV_SELECT DEV_BACK DEV_MENU <<< "$SPLIT_MAP"
    if [[ -n "$MISSING_KEYS" ]]; then
      if [[ "$RESOLVED_INPUT_MODE" == "auto" ]]; then
        printf '[board_smoke] Auto-detected evdev keypad node(s) missing/unverified scan code(s) (%s); falling back to input keyevent.\n' "$MISSING_KEYS"
        EVDEV="input:keyevent"
        RESOLVED_INPUT_MODE="keyevent"
      else
        die "auto-detected evdev keypad node(s) missing/unverified scan code(s): ${MISSING_KEYS} (pass --evdev ${PROC_EVDEV:-/dev/input/eventN} or --input-mode keyevent)"
      fi
    fi
  else
    DEV_RIGHT="$EVDEV"
    DEV_UP="$EVDEV"
    DEV_DOWN="$EVDEV"
    DEV_SELECT="$EVDEV"
    DEV_BACK="$EVDEV"
    DEV_MENU="$EVDEV"
  fi
  if [[ "$RESOLVED_INPUT_MODE" == "keyevent" ]]; then
    :
  elif [[ -n "$EVDEV" ]]; then
    UNWRITABLE_DEV=""
    IFS=',' read -r -a EVDEV_LIST <<< "$EVDEV"
    for node in "${EVDEV_LIST[@]}"; do
      NODE_WRITABLE="$(adb -s "$SERIAL" shell "test -w ${node} && echo yes || echo no" | tr -d '\r[:space:]')"
      if [[ "$NODE_WRITABLE" != "yes" ]]; then
        UNWRITABLE_DEV="$node"
        break
      fi
    done
    if [[ -z "$UNWRITABLE_DEV" ]]; then
      RESOLVED_INPUT_MODE="evdev"
    elif [[ "$RESOLVED_INPUT_MODE" == "auto" ]]; then
      printf '[board_smoke] evdev node %s not writable by adb shell; falling back to input keyevent.\n' "$UNWRITABLE_DEV"
      EVDEV="input:keyevent"
      RESOLVED_INPUT_MODE="keyevent"
    else
      die "evdev node ${UNWRITABLE_DEV} is not writable by adb shell (run adb root or use --input-mode keyevent)"
    fi
  else
    if [[ "$RESOLVED_INPUT_MODE" == "auto" ]]; then
      printf '[board_smoke] No RK3566 evdev keypad node found; falling back to input keyevent.\n'
      EVDEV="input:keyevent"
      RESOLVED_INPUT_MODE="keyevent"
    else
      die "could not auto-detect RK3566 evdev node; pass --evdev /dev/input/eventN or --input-mode keyevent"
    fi
  fi
else
  EVDEV="input:keyevent"
fi

if [[ "$RESOLVED_INPUT_MODE" == "keyevent" ]]; then
  printf '[board_smoke] Injecting BoxNav/TileControl keyevent sequence via Android input keyevent...\n'
  send_keyevent_tap "KEYCODE_DPAD_RIGHT" "KEYCODE_DPAD_RIGHT"
  sleep 0.25
  send_keyevent_tap "KEYCODE_DPAD_UP" "KEYCODE_DPAD_UP (focus zoom)"
  sleep 0.35
  send_keyevent_tap "KEYCODE_DPAD_DOWN" "KEYCODE_DPAD_DOWN (zoom out)"
  sleep 0.35
  send_keyevent_tap "KEYCODE_DPAD_CENTER" "KEYCODE_DPAD_CENTER (enter TileControl)"
  sleep 0.25
  send_keyevent_long_press "KEYCODE_BACK" "KEYCODE_BACK long-press (reclaim BoxNav + release_all)"
  sleep 0.25
  send_keyevent_tap "KEYCODE_MENU" "KEYCODE_MENU (open HUD)"
  sleep 0.25
  send_keyevent_tap "KEYCODE_MENU" "KEYCODE_MENU (close HUD)"
  sleep 0.25
else
  printf '[board_smoke] Injecting RK3566 evdev sequence on %s...\n' "$EVDEV"
  send_key_tap "$DEV_RIGHT" "$KEY_RIGHT" "KEY_RIGHT"
  sleep 0.25
  send_key_tap "$DEV_UP" "$KEY_UP" "KEY_UP (focus zoom)"
  sleep 0.35
  send_key_tap "$DEV_DOWN" "$KEY_DOWN" "KEY_DOWN (zoom out)"
  sleep 0.35
  send_key_tap "$DEV_SELECT" "$KEY_SELECT" "KEY_SELECT (enter TileControl)"
  sleep 0.25
  send_key_long_press "$DEV_BACK" "$KEY_BACK" "1.2" "KEY_BACK long-press (>=1s: reclaim BoxNav + release_all)"
  sleep 0.25
  send_key_tap "$DEV_MENU" "$KEY_MENU" "KEY_MENU (open HUD)"
  sleep 0.25
  send_key_tap "$DEV_MENU" "$KEY_MENU" "KEY_MENU (close HUD)"
  sleep 0.25
fi

# Step 7: The app and the Hub must still be the processes that were started. A crash that
# Android or the app's own Hub relaunch papered over leaves a process running, but under a new PID.
PID_AFTER="$(adb -s "$SERIAL" shell "pidof ${PACKAGE} || true" | tr -d '\r[:space:]')"
[[ -n "$PID_AFTER" ]] || die "application process ${PACKAGE} is not running after key smoke sequence"
[[ "$PID_AFTER" == "$APP_PID" ]] || die "application process ${PACKAGE} restarted during the smoke run (pid ${APP_PID} -> ${PID_AFTER})"
HUB_PID_AFTER=""
if [[ "$HUB_CHECK" == "checked" ]]; then
  HUB_PID_AFTER="$(hub_pid)"
  [[ -n "$HUB_PID_AFTER" ]] || dump_hub_diagnostics
  [[ -n "$HUB_PID_AFTER" ]] || die "Hub process ${HUB_PROCESS} exited during the smoke run (was pid ${HUB_PID})"
  [[ "$HUB_PID_AFTER" == "$HUB_PID" ]] || die "Hub process ${HUB_PROCESS} restarted during the smoke run (pid ${HUB_PID} -> ${HUB_PID_AFTER})"
fi

# Java crash, native crash, or ANR of the package since launch. An unreadable or empty log is
# a failure too: it cannot rule a crash out. The three patterns name the app process, so a
# native crash of the Hub child (its tombstone names the Hub binary or, under ARM translation,
# the translation runner) is not counted here: the Hub PID checks above are what catch it.
RUN_LOG="${TMP_DIR}/logcat_run.txt"
adb -s "$SERIAL" logcat -d -v threadtime -t "$RUN_START" | tr -d '\r' > "$RUN_LOG" || die "could not read logcat for the crash scan"
[[ -s "$RUN_LOG" ]] || die "logcat returned no lines since launch (${RUN_START}); cannot rule out a crash"
GREP_RC=0
CRASH_HITS="$(grep -F -e "AndroidRuntime: Process: ${PACKAGE}" -e ">>> ${PACKAGE} <<<" -e "ANR in ${PACKAGE}" "$RUN_LOG")" || GREP_RC=$?
(( GREP_RC <= 1 )) || die "crash scan of logcat could not run (grep exit ${GREP_RC})"
if [[ -n "$CRASH_HITS" ]]; then
  printf '%s\n' "$CRASH_HITS" >&2
  die "logcat shows a crash or ANR of ${PACKAGE} during the smoke run"
fi

SUMMARY="$(python3 - "$SERIAL" "$PACKAGE" "$ACTIVITY" "$EVDEV" "$AVAIL_MB" "$PID_AFTER" "$FRAME_JSON" "$AUDIO_JSON" "$RESOLVED_INPUT_MODE" "$EMULATOR_MODE" "$HUB_PID_AFTER" "$HUB_CHECK" "$SHIPPING_STATUS" <<'PY'
import json
import sys

input_mode = sys.argv[9]
emulator_mode = sys.argv[10] == "1"
seq = (
    [
        "KEYCODE_DPAD_RIGHT(22)",
        "KEYCODE_DPAD_UP(19)",
        "KEYCODE_DPAD_DOWN(20)",
        "KEYCODE_DPAD_CENTER(23)",
        "KEYCODE_BACK_LONG(4,--longpress)",
        "KEYCODE_MENU(82,open)",
        "KEYCODE_MENU(82,close)",
    ]
    if input_mode == "keyevent"
    else [
        "KEY_RIGHT(106)",
        "KEY_UP(103)",
        "KEY_DOWN(108)",
        "KEY_SELECT(353)",
        "KEY_BACK_LONG(158,>=1s)",
        "KEY_MENU(139,open)",
        "KEY_MENU(139,close)",
    ]
)

print(json.dumps({
    "status": "PASS",
    "serial": sys.argv[1],
    "package": sys.argv[2],
    "activity": sys.argv[3],
    "evdev": sys.argv[4],
    "input_mode": input_mode,
    "emulator": emulator_mode,
    "data_free_mb": int(sys.argv[5]),
    "app_pid": sys.argv[6],
    "hub_pid": sys.argv[11],
    "hub_check": sys.argv[12],
    "shipping_check": sys.argv[13],
    "first_frame": json.loads(sys.argv[7]),
    "audio": json.loads(sys.argv[8]),
    "evdev_sequence": seq,
}, sort_keys=True))
PY
)"
printf '[board_smoke] SUMMARY: %s\n' "$SUMMARY"
if [[ -n "$REPORT_PATH" ]]; then
  printf '%s\n' "$SUMMARY" > "$REPORT_PATH"
  printf '[board_smoke] Wrote summary report: %s\n' "$REPORT_PATH"
fi
