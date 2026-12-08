#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Virtual hardware Track 3: box/capture synthetic ffmpeg video ingress + Contract 6
# separate-process adapter lifecycle + ESP32-S3 PTY HID binding + auto-detected
# live kernel v4l2loopback (/dev/video*) UVC YUYV->NV12 capture pipeline.
#
# Safety: Strictly uses CPU software encoding (-c:v libx264 / rawvideo), never NVENC.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DRY_RUN=0
SELF_TEST=0
STRICT_PRIV=0
WORK_DIR=""
V4L2_DEV="${LUME_V4L2_LOOPBACK_DEV:-}"

usage() {
  cat <<'EOF'
Usage: virt_capture_pipeline.sh [OPTIONS]

Exercises box/capture end-to-end:
  1. Synthetic ffmpeg libx264 Annex-B video -> virtual capture backend -> AF_UNIX
     SOCK_SEQPACKET + memfd receiver + D2 dual-fence reclamation.
  2. Standalone Contract 6 lume-capture process (--manifest, --self-test, --run with
     Contract 3 NDJSON input + PTY ESP32-S3 TinyUSB HID forwarding + source.evict drain).
  3. Auto-detected live v4l2loopback (/dev/video*) capture fed by ffmpeg YUYV ->
     real kernel V4L2 VIDIOC_STREAMON / DQBUF / YUYV->NV12 / LumeFramePool / dual-fence.

Options:
  --work-dir DIR   Scratch/build directory (default: ephemeral mktemp dir)
  --v4l2-dev DEV   Explicit v4l2loopback device path (default: auto-detect)
  --dry-run        Print planned steps without executing builds or ffmpeg
  --self-test      Run offline self-tests (v4l2loopback detector in mktemp dir)
  --strict-priv    Fail instead of SKIP when v4l2loopback device is absent
  -h, --help       Show this help text
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --work-dir)
      [[ $# -ge 2 && -n "$2" ]] || { echo "virt_capture_pipeline: --work-dir requires a value" >&2; exit 2; }
      WORK_DIR="$2"
      shift 2
      ;;
    --v4l2-dev)
      [[ $# -ge 2 && -n "$2" ]] || { echo "virt_capture_pipeline: --v4l2-dev requires a value" >&2; exit 2; }
      V4L2_DEV="$2"
      shift 2
      ;;
    --dry-run) DRY_RUN=1; shift ;;
    --self-test) SELF_TEST=1; shift ;;
    --strict-priv) STRICT_PRIV=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "virt_capture_pipeline: unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

detect_v4l2loopback_dev() {
  local sys_root="${1:-/sys/class/video4linux}"
  local dev_root="${2:-/dev}"
  local vdir name devpath
  for vdir in "$sys_root"/video*; do
    [[ -d "$vdir" && -f "$vdir/name" ]] || continue
    name="$(tr -d '\r\n' <"$vdir/name" 2>/dev/null || true)"
    devpath="$dev_root/$(basename "$vdir")"
    if [[ "$name" == *lume-virt* || "$name" == *Dummy* || "$name" == *loopback* ]]; then
      if [[ -r "$devpath" && -w "$devpath" ]]; then
        printf '%s\n' "$devpath"
        return 0
      fi
    fi
  done
  return 1
}

if [[ "$SELF_TEST" -eq 1 ]]; then
  TMP_ST="$(mktemp -d "${TMPDIR:-/tmp}/lume-virt-cap-st.XXXXXX")"
  trap 'rm -rf "$TMP_ST"' EXIT
  mkdir -p "$TMP_ST/sys/video42" "$TMP_ST/dev"
  printf 'lume-virt\n' >"$TMP_ST/sys/video42/name"
  : >"$TMP_ST/dev/video42"
  FOUND="$(detect_v4l2loopback_dev "$TMP_ST/sys" "$TMP_ST/dev")"
  if [[ "$FOUND" != "$TMP_ST/dev/video42" ]]; then
    echo "expected $TMP_ST/dev/video42, got $FOUND" >&2
    exit 1
  fi
  echo '{"self_test":"PASS","v4l2loopback_detector":true}'
  exit 0
fi

if [[ "$DRY_RUN" -eq 1 ]]; then
  cat <<'EOF'
[dry-run] Track 3: box/capture synthetic ffmpeg + Contract 6 + live v4l2loopback pipeline
  1. Build box/capture (ASan/UBSan) + virt_capture_feeder
  2. Generate synthetic 640x360 H.264 Annex-B via ffmpeg -c:v libx264 (CPU-only, never NVENC)
  3. Run virt_capture_feeder --synthetic-h264 -> AF_UNIX SOCK_SEQPACKET + memfd + dual-fence
  4. Run standalone lume-capture (--manifest, --self-test, --run --backend virtual with PTY ESP-HID + Contract 3 NDJSON source.evict)
  5. Auto-detect writable v4l2loopback /dev/video* -> stream ffmpeg YUYV -> run lume-capture --list-devices + virt_capture_feeder --v4l2 + standalone lume-capture --backend v4l2
EOF
  exit 0
fi

OWN_TMP=0
if [[ -z "$WORK_DIR" ]]; then
  WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/lume-virt-cap.XXXXXX")"
  OWN_TMP=1
  trap 'rm -rf "$WORK_DIR"' EXIT
else
  mkdir -p "$WORK_DIR"
fi

CAP_BUILD="$WORK_DIR/capture-build"
mkdir -p "$CAP_BUILD"

echo "[virt-capture] Building box/capture and virt_capture_feeder (C11 ASan/UBSan)..."
cmake -S "$ROOT/box/capture" -B "$CAP_BUILD" -DLUME_CAPTURE_ENABLE_SANITIZERS=ON >/dev/null
cmake --build "$CAP_BUILD" -j "${LUME_BUILD_JOBS:-4}" --target lume_capture lume-capture >/dev/null

CC_BIN="${CC:-cc}"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined -fno-omit-frame-pointer \
  -I"$ROOT/box/capture/include" -I"$ROOT/rtc/include" -I"$ROOT/hw/esp-hid/include" \
  "$ROOT/tools/virt/virt_capture_feeder.c" "$CAP_BUILD/liblume_capture.a" -lpthread -lm \
  -o "$CAP_BUILD/virt_capture_feeder"

CAP_BIN="$CAP_BUILD/lume-capture"
FEEDER_BIN="$CAP_BUILD/virt_capture_feeder"

# 1. Synthetic ffmpeg libx264 (CPU-only) -> AF_UNIX SOCK_SEQPACKET + memfd + dual-fence
if ! command -v ffmpeg >/dev/null 2>&1; then
  echo "[FAIL] ffmpeg not found; install ffmpeg" >&2
  exit 1
fi
H264_FILE="$WORK_DIR/synth_testsrc.h264"
ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=640x360:rate=30:duration=1 \
  -c:v libx264 -preset ultrafast -tune zerolatency -g 15 -bf 0 -pix_fmt yuv420p \
  -f h264 "$H264_FILE"

"$FEEDER_BIN" --synthetic-h264 "$H264_FILE" --unix-sock "$WORK_DIR/lume_cap_h264.sock"
echo "[PASS] Synthetic ffmpeg H.264 -> AF_UNIX SOCK_SEQPACKET + memfd + D2 dual-fence verified"

# 2. Standalone Contract 6 lume-capture separate process + PTY ESP32-S3 HID + source.evict drain
MANIFEST_JSON="$("$CAP_BIN" --manifest)"
"$CAP_BIN" --self-test >/dev/null
python3 - "$CAP_BIN" "$FEEDER_BIN" "$MANIFEST_JSON" <<'PY'
import json, os, pty, select, subprocess, sys, time

cap_bin, feeder_bin, manifest_raw = sys.argv[1], sys.argv[2], sys.argv[3]
manifest = json.loads(manifest_raw)
assert manifest["activation"] == "on_demand", manifest
assert manifest["isolation"] == "separate_process", manifest

# 2a. Standalone lume-capture Contract 6 process lifecycle + source.evict clean stop
proc = subprocess.Popen(
    [cap_bin, "--run", "--backend", "virtual", "--tile-id", "3",
     "--esp-hid", "none", "--idle-timeout-ms", "5000"],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
)
try:
    assert proc.stdin is not None
    proc.stdin.write('{"v":1,"type":"source.evict","tile_id":3,"reason":"fifo"}\n')
    proc.stdin.flush()
    out, err = proc.communicate(timeout=5.0)
    assert proc.returncode == 0, f"lume-capture rc={proc.returncode} err={err}"
    states = [json.loads(line)["state"] for line in out.splitlines() if line.strip().startswith("{")]
    assert "starting" in states and "active" in states and "draining" in states and "stopped" in states, states
finally:
    if proc.poll() is None:
        proc.kill()
        proc.wait()

# 2b. ESP32-S3 TinyUSB HID binding over real PTY with allow_pty_paths=true + anti-stuck-key RELEASE_ALL
master_fd, slave_fd = pty.openpty()
slave_path = os.ttyname(slave_fd)
try:
    hid_out = subprocess.check_output([feeder_bin, "--esp-hid-pty", slave_path], text=True)
    hid_rep = json.loads(hid_out)
    assert hid_rep["passed"], hid_rep
    hid_bytes = bytearray()
    deadline = time.monotonic() + 0.5
    while time.monotonic() < deadline:
        r, _, _ = select.select([master_fd], [], [], 0.05)
        if not r:
            break
        chunk = os.read(master_fd, 4096)
        if not chunk:
            break
        hid_bytes.extend(chunk)
    assert len(hid_bytes) >= 12, f"expected ESP32-S3 TinyUSB HID frames on PTY, got {len(hid_bytes)}B"
    print(json.dumps({
        "contract6_process": "PASS",
        "lifecycle_states": states,
        "esp_hid_pty_bytes": len(hid_bytes),
        "esp_hid_frames_sent": hid_rep["frames_sent"],
        "esp_hid_release_all_sent": hid_rep["release_all_sent"],
    }))
finally:
    os.close(master_fd)
    os.close(slave_fd)
PY
echo "[PASS] Standalone lume-capture Contract 6 lifecycle + PTY ESP32-S3 HID verified"

# 3. Auto-detected live kernel v4l2loopback UVC YUYV->NV12 capture
if [[ -z "$V4L2_DEV" ]]; then
  V4L2_DEV="$(detect_v4l2loopback_dev || true)"
fi

if [[ -n "$V4L2_DEV" && -c "$V4L2_DEV" && -r "$V4L2_DEV" && -w "$V4L2_DEV" ]]; then
  V4L2_CAPS_OK="$(python3 - "$V4L2_DEV" <<'PY'
import fcntl, os, struct, sys

VIDIOC_QUERYCAP = 0x80685600
V4L2_CAP_VIDEO_CAPTURE = 0x00000001
V4L2_CAP_VIDEO_OUTPUT = 0x00000002
V4L2_CAP_DEVICE_CAPS = 0x80000000
try:
    fd = os.open(sys.argv[1], os.O_RDWR)
    try:
        buf = bytearray(104)
        fcntl.ioctl(fd, VIDIOC_QUERYCAP, buf)
        _, _, _, _, caps, dcaps = struct.unpack_from("<16s32s32sIII", buf, 0)
        eff = dcaps if (caps & V4L2_CAP_DEVICE_CAPS) else caps
        print("OK" if (eff & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_VIDEO_OUTPUT)) else f"WEDGED:{hex(eff)}")
    finally:
        os.close(fd)
except OSError as exc:
    print(f"ERR:{exc}")
PY
)"
  if [[ "$V4L2_CAPS_OK" != "OK" ]]; then
    echo "[SKIP] live kernel v4l2loopback V4L2 UVC capture — $V4L2_DEV reports $V4L2_CAPS_OK (no OUTPUT/CAPTURE caps; v4l2loopback 0.12 exclusive_caps=1 requires module reload after a prior writer closes)"
    [[ "$STRICT_PRIV" -eq 0 ]] || exit 1
  else
  echo "[virt-capture] Live v4l2loopback device detected: $V4L2_DEV — streaming ffmpeg YUYV..."
  FF_LOG="$WORK_DIR/ffmpeg_v4l2.log"
  ffmpeg -hide_banner -loglevel error -re \
    -f lavfi -i testsrc2=size=640x480:rate=30 -t 15 \
    -pix_fmt yuyv422 -f v4l2 "$V4L2_DEV" >"$FF_LOG" 2>&1 &
  FF_PID=$!
  cleanup_ff() {
    kill "$FF_PID" 2>/dev/null || true
    wait "$FF_PID" 2>/dev/null || true
  }
  cleanup_all() {
    cleanup_ff
    if [[ "$OWN_TMP" -eq 1 && -n "${WORK_DIR:-}" ]]; then
      rm -rf "$WORK_DIR"
    fi
  }
  trap cleanup_all EXIT

  # Wait briefly for exclusive_caps=1 v4l2loopback to expose CAPTURE once ffmpeg opens it.
  DEV_LIST=""
  for _ in $(seq 1 25); do
    DEV_LIST="$("$CAP_BIN" --list-devices --json)"
    if printf '%s' "$DEV_LIST" | grep -q "\"path\":\"$V4L2_DEV\""; then
      break
    fi
    sleep 0.1
  done
  echo "[virt-capture] lume-capture --list-devices: $DEV_LIST"
  if ! printf '%s' "$DEV_LIST" | grep -q "\"path\":\"$V4L2_DEV\""; then
    echo "[FAIL] $V4L2_DEV did not enumerate as V4L2 capture device after ffmpeg producer start" >&2
    cat "$FF_LOG" >&2 || true
    cleanup_ff
    exit 1
  fi

  "$FEEDER_BIN" --v4l2 "$V4L2_DEV" --width 640 --height 480 --frames 4 --cycles 5

  # Also prove standalone lume-capture --run --backend v4l2 starts, streams, and exits cleanly on source.evict.
  python3 - "$CAP_BIN" "$V4L2_DEV" <<'PY'
import json, subprocess, sys, time

cap_bin, dev = sys.argv[1], sys.argv[2]
proc = subprocess.Popen(
    [cap_bin, "--run", "--backend", "v4l2", "--device", dev,
     "--pixfmt", "yuyv", "--width", "640", "--height", "480",
     "--tile-id", "2", "--esp-hid", "none", "--idle-timeout-ms", "5000"],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
)
try:
    assert proc.stdin is not None
    time.sleep(0.35)
    proc.stdin.write('{"v":1,"type":"source.evict","tile_id":2,"reason":"operator_close"}\n')
    proc.stdin.flush()
    out, err = proc.communicate(timeout=5.0)
    assert proc.returncode == 0, f"v4l2 lume-capture rc={proc.returncode} err={err}"
    states = [json.loads(line)["state"] for line in out.splitlines() if line.strip().startswith("{")]
    assert "active" in states and "draining" in states and "stopped" in states, states
    print(json.dumps({"v4l2_standalone_process": "PASS", "device": dev, "lifecycle_states": states}))
finally:
    if proc.poll() is None:
        proc.kill()
        proc.wait()
PY
  cleanup_ff
  echo "[PASS] Live kernel v4l2loopback V4L2 UVC YUYV->NV12 capture verified on $V4L2_DEV"
  fi
else
  echo "[SKIP] live kernel v4l2loopback V4L2 UVC capture — no writable v4l2loopback /dev/video* device found (needs root: modprobe v4l2loopback)"
  [[ "$STRICT_PRIV" -eq 0 ]] || exit 1
fi
