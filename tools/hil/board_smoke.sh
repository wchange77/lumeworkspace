#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Zero-touch RK3566 Android box HIL smoke harness:
#   /data free space check -> APK deploy -> Activity launch -> first-frame
#   non-green & non-black PNG check -> AAudio latency/timestamp check ->
#   raw evdev sendevent key sequence (nav, zoom, select, menu, back long-press).

set -euo pipefail

SERIAL=""
APK_PATH=""
PACKAGE="org.lumeworkspace.box"
ACTIVITY=".MainActivity"
EVDEV=""
MIN_FREE_MB="512"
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
  --min-free-mb <mb>    Minimum free space on /data in MiB (default: 512)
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
    --min-free-mb)
      [[ $# -ge 2 ]] || die "--min-free-mb requires a value"
      MIN_FREE_MB="$2"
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


def encode_png_rgb(width: int, height: int, row_fn) -> bytes:
    def chunk(ctype: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(ctype + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + ctype + payload + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    raw = bytearray()
    for y in range(height):
        raw.append(0)  # filter type 0
        for x in range(width):
            r, g, b = row_fn(x, y)
            raw.extend((r & 0xFF, g & 0xFF, b & 0xFF))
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
    # 1. Pure-green synthetic frame (classic YUV zero-buffer / DRM modifier failure)
    green_yuv_zero = encode_png_rgb(32, 24, lambda x, y: (0, 135, 0))
    green_bright = encode_png_rgb(32, 24, lambda x, y: (4, 240, 8))
    # 2. All-black synthetic frame (render pass not submitted / blank swapchain)
    all_black = encode_png_rgb(32, 24, lambda x, y: (0, 0, 0))
    # 3. Normal rendered spatial UI frame (dark backdrop + bright slate/cyan/amber tile surfaces)
    def ui_frame(x: int, y: int):
        if 4 <= x <= 27 and 4 <= y <= 19:
            return (60 + x * 4, 110 + y * 3, 200)
        return (24, 28, 36)
    normal_ui = encode_png_rgb(32, 24, ui_frame)

    r_g1 = classify_frame_bytes(green_yuv_zero)
    r_g2 = classify_frame_bytes(green_bright)
    r_blk = classify_frame_bytes(all_black)
    r_ok = classify_frame_bytes(normal_ui)

    assert not r_g1["ok"] and r_g1["verdict"] == "pure_green", f"expected pure_green: {r_g1}"
    assert not r_g2["ok"] and r_g2["verdict"] == "pure_green", f"expected pure_green: {r_g2}"
    assert not r_blk["ok"] and r_blk["verdict"] == "all_black", f"expected all_black: {r_blk}"
    assert r_ok["ok"] and r_ok["verdict"] == "valid_frame", f"expected valid_frame: {r_ok}"

    print(json.dumps({
        "self_test": "PASS",
        "cases": {
            "pure_green_yuv_zero": r_g1,
            "pure_green_bright": r_g2,
            "all_black": r_blk,
            "normal_ui": r_ok,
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
[[ "$SERIAL" =~ ^[A-Za-z0-9._:@-]+$ ]] || die "invalid --serial format: $SERIAL"
[[ "$PACKAGE" =~ ^[A-Za-z0-9._]+$ ]] || die "invalid --package format: $PACKAGE"
[[ "$ACTIVITY" =~ ^[A-Za-z0-9._]+$ ]] || die "invalid --activity format: $ACTIVITY"
if [[ -n "$EVDEV" && ! "$EVDEV" =~ ^/dev/input/event[0-9]+$ ]]; then
  die "invalid --evdev path (expected /dev/input/eventN): $EVDEV"
fi
if [[ -n "$APK_PATH" ]]; then
  [[ -f "$APK_PATH" && -r "$APK_PATH" ]] || die "APK file not readable: $APK_PATH"
fi
is_uint "$MIN_FREE_MB" || die "--min-free-mb must be a positive integer (got: $MIN_FREE_MB)"
if (( MIN_FREE_MB < 1 )); then
  die "--min-free-mb must be >= 1 (got: $MIN_FREE_MB)"
fi

send_key_tap() {
  local dev="$1"
  local code="$2"
  local label="$3"
  if [[ "$DRY_RUN" == "1" ]]; then
    printf '[dry-run] adb -s %q shell "sendevent %s %d %d 1 && sendevent %s %d %d 0 && sendevent %s %d %d 0 && sendevent %s %d %d 0"  # %s\n' \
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
    printf '[dry-run] adb -s %q shell "sendevent %s %d %d 1 && sendevent %s %d %d 0 && sleep %s && sendevent %s %d %d 0 && sendevent %s %d %d 0"  # %s\n' \
      "$SERIAL" "$dev" "$EV_KEY" "$code" "$dev" "$EV_SYN" "$SYN_REPORT" "$hold_sec" \
      "$dev" "$EV_KEY" "$code" "$dev" "$EV_SYN" "$SYN_REPORT" "$label"
    return 0
  fi
  adb -s "$SERIAL" shell \
    "sendevent ${dev} ${EV_KEY} ${code} 1 && sendevent ${dev} ${EV_SYN} ${SYN_REPORT} 0 && sleep ${hold_sec} && sendevent ${dev} ${EV_KEY} ${code} 0 && sendevent ${dev} ${EV_SYN} ${SYN_REPORT} 0"
}

if [[ "$DRY_RUN" == "1" ]]; then
  DEV_PLAN="${EVDEV:-/dev/input/event_auto_adc_keys}"
  printf '[board_smoke] DRY-RUN plan for serial=%s package=%s activity=%s evdev=%s min_free_mb=%s\n' \
    "$SERIAL" "$PACKAGE" "$ACTIVITY" "$DEV_PLAN" "$MIN_FREE_MB"
  printf '[dry-run] adb -s %q wait-for-device\n' "$SERIAL"
  printf '[dry-run] adb -s %q shell "df -h /data && df -k /data"  # assert >= %s MiB\n' "$SERIAL" "$MIN_FREE_MB"
  if [[ -n "$APK_PATH" ]]; then
    printf '[dry-run] adb -s %q install -r %q\n' "$SERIAL" "$APK_PATH"
  fi
  printf '[dry-run] adb -s %q shell "am start -W -n %s/%s"\n' "$SERIAL" "$PACKAGE" "$ACTIVITY"
  printf '[dry-run] adb -s %q exec-out screencap -p > frame.png && frame_analyzer(non-green, non-black)\n' "$SERIAL"
  printf '[dry-run] adb -s %q shell "dumpsys media.audio_flinger" && check AAudio stream + non-zero timestamp/latency\n' "$SERIAL"
  send_key_tap "$DEV_PLAN" "$KEY_RIGHT" "KEY_RIGHT (106): switch tile focus"
  send_key_tap "$DEV_PLAN" "$KEY_UP" "KEY_UP (103): focus zoom in"
  send_key_tap "$DEV_PLAN" "$KEY_DOWN" "KEY_DOWN (108): focus zoom out"
  send_key_tap "$DEV_PLAN" "$KEY_SELECT" "KEY_SELECT (353): enter TileControl"
  send_key_tap "$DEV_PLAN" "$KEY_MENU" "KEY_MENU (139): HUD menu toggle"
  send_key_long_press "$DEV_PLAN" "$KEY_BACK" "1.2" "KEY_BACK (158) >=1s long-press: reclaim BoxNav + release_all"
  printf '[board_smoke] DRY-RUN summary: {"dry_run":true,"serial":"%s","package":"%s","activity":"%s","steps":6}\n' \
    "$SERIAL" "$PACKAGE" "$ACTIVITY"
  exit 0
fi

# Live RK3566 board smoke execution
command -v adb >/dev/null 2>&1 || die "adb binary not found in PATH"
command -v python3 >/dev/null 2>&1 || die "python3 is required for frame analysis"

adb -s "$SERIAL" wait-for-device

# Step 1: Check /data free space
DF_HUMAN="$(adb -s "$SERIAL" shell df -h /data | tr -d '\r')"
printf '[board_smoke] /data disk usage:\n%s\n' "$DF_HUMAN"
AVAIL_KB="$(adb -s "$SERIAL" shell df -k /data | tr -d '\r' | awk 'NR==2 {print $4}')"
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

# Step 3: Launch Activity and wait for render readiness
printf '[board_smoke] Launching %s/%s...\n' "$PACKAGE" "$ACTIVITY"
adb -s "$SERIAL" shell "am start -W -n ${PACKAGE}/${ACTIVITY}"
sleep 1.5

# Step 4: Capture first frame and assert non-green & non-black
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT
TMP_FRAME="${TMP_DIR}/frame.png"
adb -s "$SERIAL" exec-out screencap -p > "$TMP_FRAME"
[[ -s "$TMP_FRAME" ]] || die "screencap produced an empty frame"
FRAME_JSON="$(run_frame_analyzer analyze "$TMP_FRAME")" || die "first-frame check FAILED: ${FRAME_JSON:-invalid png}"
printf '[board_smoke] First-frame check PASS: %s\n' "$FRAME_JSON"

# Step 5: Inspect AAudio output stream & latency/timestamp baseline
AF_DUMP="$(adb -s "$SERIAL" shell dumpsys media.audio_flinger | tr -d '\r' || true)"
LOG_DUMP="$(adb -s "$SERIAL" logcat -d -t 200 2>/dev/null | tr -d '\r' || true)"
AUDIO_JSON="$(python3 - "$AF_DUMP" "$LOG_DUMP" <<'PY'
import json
import re
import sys

af = sys.argv[1]
log = sys.argv[2]

has_aaudio = bool(re.search(r"(AAudio|MMAP|FAST|MIXER)", af, re.IGNORECASE)) or bool(
    re.search(r"AAudio|lume_audio", log, re.IGNORECASE)
)
lat_matches = re.findall(r"(?:HAL latency|latency|Output latency)[^0-9]*([0-9]+(?:\.[0-9]+)?)\s*ms", af, re.IGNORECASE)
ts_matches = re.findall(r"(?:timestamp|framePosition|framesWritten|Presentation)[^0-9]*([1-9][0-9]*)", af, re.IGNORECASE)
latency_ms = float(lat_matches[0]) if lat_matches else 0.0
has_nonzero_ts = bool(ts_matches) or latency_ms > 0.0
ok = has_aaudio and has_nonzero_ts
print(json.dumps({
    "ok": ok,
    "aaudio_or_mixer_detected": has_aaudio,
    "latency_ms": latency_ms,
    "nonzero_timebase_detected": has_nonzero_ts,
}, sort_keys=True))
sys.exit(0 if ok else 1)
PY
)" || die "AAudio / AudioFlinger verification FAILED: ${AUDIO_JSON:-no output}"
printf '[board_smoke] AAudio/AudioFlinger check PASS: %s\n' "$AUDIO_JSON"

# Step 6: Detect RK3566 evdev keypad node if not provided and inject zero-touch scan code sequence
if [[ -z "$EVDEV" ]]; then
  EVDEV="$(adb -s "$SERIAL" shell cat /proc/bus/input/devices | tr -d '\r' | awk '
    /^N: Name=/ { match_dev = (tolower($0) ~ /adc-key|rk.*key|keypad|gpio-key/) }
    /^H: Handlers=/ && match_dev {
      for (i = 1; i <= NF; i++) {
        if ($i ~ /^event[0-9]+$/) { print "/dev/input/" $i; exit }
      }
    }
  ')"
  [[ -n "$EVDEV" ]] || die "could not auto-detect RK3566 evdev node; pass --evdev /dev/input/eventN"
fi
printf '[board_smoke] Injecting RK3566 evdev sequence on %s...\n' "$EVDEV"
send_key_tap "$EVDEV" "$KEY_RIGHT" "KEY_RIGHT"
sleep 0.25
send_key_tap "$EVDEV" "$KEY_UP" "KEY_UP (focus zoom)"
sleep 0.35
send_key_tap "$EVDEV" "$KEY_DOWN" "KEY_DOWN (zoom out)"
sleep 0.35
send_key_tap "$EVDEV" "$KEY_SELECT" "KEY_SELECT"
sleep 0.25
send_key_tap "$EVDEV" "$KEY_MENU" "KEY_MENU"
sleep 0.25
send_key_long_press "$EVDEV" "$KEY_BACK" "1.2" "KEY_BACK long-press (>=1s)"
sleep 0.25

# Verify target process survived entire evdev smoke loop without crash
PID_AFTER="$(adb -s "$SERIAL" shell "pidof ${PACKAGE} || true" | tr -d '\r[:space:]')"
[[ -n "$PID_AFTER" ]] || die "application process ${PACKAGE} is not running after evdev smoke sequence"

SUMMARY="$(python3 - "$SERIAL" "$PACKAGE" "$ACTIVITY" "$EVDEV" "$AVAIL_MB" "$PID_AFTER" "$FRAME_JSON" "$AUDIO_JSON" <<'PY'
import json
import sys

print(json.dumps({
    "status": "PASS",
    "serial": sys.argv[1],
    "package": sys.argv[2],
    "activity": sys.argv[3],
    "evdev": sys.argv[4],
    "data_free_mb": int(sys.argv[5]),
    "app_pid": sys.argv[6],
    "first_frame": json.loads(sys.argv[7]),
    "audio": json.loads(sys.argv[8]),
    "evdev_sequence": ["KEY_RIGHT(106)", "KEY_UP(103)", "KEY_DOWN(108)", "KEY_SELECT(353)", "KEY_MENU(139)", "KEY_BACK_LONG(158,>=1s)"],
}, sort_keys=True))
PY
)"
printf '[board_smoke] SUMMARY: %s\n' "$SUMMARY"
