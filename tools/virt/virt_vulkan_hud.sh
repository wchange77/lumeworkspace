#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Virtual hardware Track 1: box/linux Mesa lavapipe offscreen/headless Vulkan rendering
# + Phase 1 button-only HUD closure (64-bit struct input_event stream + live LAN web remote)
# + auto-detected vkms DRM card & /dev/uinput kernel input probes.
#
# Safety: ALWAYS pins VK_ICD_FILENAMES and VK_DRIVER_FILES strictly to Mesa lavapipe
# (lvp_icd*.json) so host NVIDIA / discrete GPUs are never probed or touched.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DRY_RUN=0
SELF_TEST=0
STRICT_PRIV=0
DETECT_VKMS=0
WORK_DIR=""

usage() {
  cat <<'EOF'
Usage: virt_vulkan_hud.sh [OPTIONS]

Runs box/linux Vulkan rendering through Mesa lavapipe (CPU-only, zero host GPU
touch) with real compiled lume-render shaders, raw 64-bit evdev input_event
injection, live LAN WebRemoteServer HTTP checks, and auto-detected vkms / uinput
probes.

Options:
  --work-dir DIR   Scratch/build directory (default: ephemeral mktemp dir)
  --detect-vkms    Print detected vkms /dev/dri/card* node and exit (0 if found, 1 if absent)
  --dry-run        Print planned commands without executing builds or Vulkan
  --self-test      Run offline self-tests (mktemp only, no Vulkan driver needed)
  --strict-priv    Fail instead of SKIP when optional root capabilities (vkms/uinput) are absent
  -h, --help       Show this help text
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --work-dir)
      [[ $# -ge 2 && -n "$2" ]] || { echo "virt_vulkan_hud: --work-dir requires a value" >&2; exit 2; }
      WORK_DIR="$2"
      shift 2
      ;;
    --detect-vkms) DETECT_VKMS=1; shift ;;
    --dry-run) DRY_RUN=1; shift ;;
    --self-test) SELF_TEST=1; shift ;;
    --strict-priv) STRICT_PRIV=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "virt_vulkan_hud: unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

find_lavapipe_icd() {
  local cand
  for cand in \
    "${LUME_LAVAPIPE_ICD:-}" \
    /usr/share/vulkan/icd.d/lvp_icd.x86_64.json \
    /usr/share/vulkan/icd.d/lvp_icd.aarch64.json \
    /usr/share/vulkan/icd.d/lvp_icd.json; do
    if [[ -n "$cand" && -f "$cand" ]]; then
      printf '%s\n' "$cand"
      return 0
    fi
  done
  return 1
}

detect_vkms_card() {
  local sys_drm="${1:-/sys/class/drm}"
  local dev_root="${2:-/dev/dri}"
  local card_dir card dev_path
  for card_dir in "$sys_drm"/card[0-9]*; do
    [[ -d "$card_dir" ]] || continue
    card="$(basename "$card_dir")"
    [[ "$card" != *-* ]] || continue
    dev_path="$(readlink -f "$card_dir/device" 2>/dev/null || true)"
    if grep -q '^DRIVER=vkms$' "$card_dir/device/uevent" 2>/dev/null || { [[ -n "$dev_path" ]] && [[ "$(basename "$dev_path")" == vkms* ]]; }; then
      printf '%s/%s\n' "$dev_root" "$card"
      return 0
    fi
  done
  return 1
}

if [[ "$DETECT_VKMS" -eq 1 ]]; then
  detect_vkms_card
  exit $?
fi

generate_evdev_stream_file() {
  local out_path="$1"
  python3 - "$out_path" <<'PY'
import struct, sys

out_path = sys.argv[1]
EV_KEY = 1
KEY_ENTER = 28
KEY_UP = 103
KEY_RIGHT = 106
KEY_DOWN = 108
KEY_MENU = 139

# 64-bit Linux struct input_event: (tv_sec: q, tv_usec: q, type: H, code: H, value: i)
events = [
    (100, KEY_RIGHT, 1), (120, KEY_RIGHT, 0),
    (150, KEY_UP, 1), (170, KEY_UP, 0),
    (500, KEY_DOWN, 1), (520, KEY_DOWN, 0),
    (800, KEY_MENU, 1), (820, KEY_MENU, 0),
    (840, KEY_RIGHT, 1), (860, KEY_RIGHT, 1), (880, KEY_RIGHT, 1),
    (900, KEY_DOWN, 1), (920, KEY_DOWN, 1), (940, KEY_ENTER, 1),
    (960, KEY_ENTER, 1), (980, KEY_DOWN, 1), (1000, KEY_ENTER, 1),
    (1020, KEY_DOWN, 1), (1040, KEY_DOWN, 1), (1060, KEY_DOWN, 1), (1080, KEY_DOWN, 1),
    (1120, KEY_RIGHT, 1), (1140, KEY_RIGHT, 1), (1160, KEY_RIGHT, 1),
    (1180, KEY_RIGHT, 1), (1200, KEY_RIGHT, 1), (1220, KEY_RIGHT, 1),
    (1240, KEY_RIGHT, 1), (1260, KEY_RIGHT, 1), (1280, KEY_RIGHT, 1),
    (1320, KEY_ENTER, 1),
]
with open(out_path, "wb") as f:
    for t_ms, code, val in events:
        sec, usec = divmod(t_ms, 1000)
        f.write(struct.pack("<qqHHi", sec, usec * 1000, EV_KEY, code, val))
PY
}

if [[ "$SELF_TEST" -eq 1 ]]; then
  TMP_ST="$(mktemp -d "${TMPDIR:-/tmp}/lume-virt-vk-st.XXXXXX")"
  trap 'rm -rf "$TMP_ST"' EXIT
  generate_evdev_stream_file "$TMP_ST/evdev.bin"

  # 1. Legacy platform_device (DRIVER=vkms in device/uevent)
  mkdir -p "$TMP_ST/drm-legacy/card0/device"
  printf 'DRIVER=vkms\n' >"$TMP_ST/drm-legacy/card0/device/uevent"
  GOT_LEGACY="$(detect_vkms_card "$TMP_ST/drm-legacy" "$TMP_ST/dev")"
  [[ "$GOT_LEGACY" == "$TMP_ST/dev/card0" ]] || { echo "expected legacy card0, got $GOT_LEGACY" >&2; exit 1; }

  # 2. Linux 6.16+/7.0 faux_device (device symlink -> .../faux/vkms, no DRIVER=vkms)
  mkdir -p "$TMP_ST/faux/vkms" "$TMP_ST/drm-faux/card1"
  printf 'SUBSYSTEM=faux\n' >"$TMP_ST/faux/vkms/uevent"
  ln -s "$TMP_ST/faux/vkms" "$TMP_ST/drm-faux/card1/device"
  GOT_FAUX="$(detect_vkms_card "$TMP_ST/drm-faux" "$TMP_ST/dev")"
  [[ "$GOT_FAUX" == "$TMP_ST/dev/card1" ]] || { echo "expected faux card1, got $GOT_FAUX" >&2; exit 1; }

  # 3. Non-vkms hardware card must be rejected
  mkdir -p "$TMP_ST/pci/0000:01:00.0" "$TMP_ST/drm-other/card0"
  printf 'DRIVER=i915\n' >"$TMP_ST/pci/0000:01:00.0/uevent"
  ln -s "$TMP_ST/pci/0000:01:00.0" "$TMP_ST/drm-other/card0/device"
  if detect_vkms_card "$TMP_ST/drm-other" "$TMP_ST/dev" >/dev/null 2>&1; then
    echo "unexpectedly matched non-vkms card" >&2
    exit 1
  fi

  # 4. DRM connector directories (card0-Virtual-1) must be excluded
  mkdir -p "$TMP_ST/drm-conn/card0-Virtual-1/device"
  printf 'DRIVER=vkms\n' >"$TMP_ST/drm-conn/card0-Virtual-1/device/uevent"
  if detect_vkms_card "$TMP_ST/drm-conn" "$TMP_ST/dev" >/dev/null 2>&1; then
    echo "unexpectedly matched connector dir card0-Virtual-1" >&2
    exit 1
  fi

  python3 - "$TMP_ST/evdev.bin" <<'PY'
import json, struct, sys

p = sys.argv[1]
data = open(p, "rb").read()
assert len(data) == 31 * 24, f"unexpected evdev byte len {len(data)}"
sec, usec, etype, code, val = struct.unpack("<qqHHi", data[:24])
assert (sec, usec, etype, code, val) == (0, 100000, 1, 106, 1)
print(json.dumps({"self_test": "PASS", "evdev_events": len(data) // 24, "record_bytes": 24, "vkms_detector_tests": 4}))
PY
  exit 0
fi

if [[ "$DRY_RUN" -eq 1 ]]; then
  cat <<EOF
[dry-run] Track 1: box/linux Mesa lavapipe Vulkan + button-HUD harness
  1. Locate lavapipe ICD (lvp_icd*.json) and export VK_ICD_FILENAMES + VK_DRIVER_FILES
  2. Build tools/virt/lavapipe-box (CARGO_BUILD_JOBS=${CARGO_BUILD_JOBS:-4})
  3. Export box/crates/render/shaders/{tile,warp}.{vert,frag} and compile with glslangValidator -V + spirv-val
  4. Generate 64-bit Linux struct input_event stream (or live /dev/uinput if writable)
  5. Run lume-virt-lavapipe-box --run --spv-dir <tmp>/spv --evdev-input <tmp>/evdev.bin
  6. Auto-detect vkms (/sys/class/drm/card*/device/uevent DRIVER=vkms) and /dev/uinput
EOF
  exit 0
fi

if [[ -z "$WORK_DIR" ]]; then
  WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/lume-virt-vk.XXXXXX")"
  trap 'rm -rf "$WORK_DIR"' EXIT
else
  mkdir -p "$WORK_DIR"
fi

LVP_ICD="$(find_lavapipe_icd || true)"
if [[ -z "$LVP_ICD" ]]; then
  echo "[FAIL] lavapipe ICD (lvp_icd*.json) not found; install mesa-vulkan-drivers" >&2
  exit 1
fi
export VK_ICD_FILENAMES="$LVP_ICD"
export VK_DRIVER_FILES="$LVP_ICD"
export VK_LOADER_LAYERS_DISABLE=all
export CARGO_BUILD_JOBS="${CARGO_BUILD_JOBS:-4}"
export CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-$WORK_DIR/cargo-target}"

echo "[virt-vulkan] Using lavapipe ICD: $LVP_ICD (host discrete GPUs and implicit layers strictly excluded)"

if command -v vulkaninfo >/dev/null 2>&1; then
  VKINFO_OUT="$(vulkaninfo --summary 2>&1)"
  VKINFO_DEVS="$(printf '%s\n' "$VKINFO_OUT" | awk '/^Devices:/,0')"
  if printf '%s\n' "$VKINFO_DEVS" | grep -qi 'nvidia\|PHYSICAL_DEVICE_TYPE_DISCRETE_GPU'; then
    echo "[FAIL] vulkaninfo Devices under lavapipe ICD unexpectedly exposed a hardware GPU!" >&2
    printf '%s\n' "$VKINFO_DEVS" >&2
    exit 1
  fi
  if ! printf '%s\n' "$VKINFO_DEVS" | grep -q 'PHYSICAL_DEVICE_TYPE_CPU'; then
    echo "[FAIL] vulkaninfo --summary did not report PHYSICAL_DEVICE_TYPE_CPU" >&2
    printf '%s\n' "$VKINFO_DEVS" >&2
    exit 1
  fi
  echo "[PASS] vulkaninfo --summary (lavapipe-pinned) confirmed CPU llvmpipe only, zero hardware GPUs"
fi

if ! command -v glslangValidator >/dev/null 2>&1; then
  echo "[FAIL] glslangValidator not found; install glslang-tools" >&2
  exit 1
fi

echo "[virt-vulkan] Building tools/virt/lavapipe-box (CARGO_BUILD_JOBS=$CARGO_BUILD_JOBS)..."
cargo build --locked --manifest-path "$ROOT/tools/virt/lavapipe-box/Cargo.toml" --bin lume-virt-lavapipe-box
BIN="$CARGO_TARGET_DIR/debug/lume-virt-lavapipe-box"

SHADER_DIR="$WORK_DIR/shaders"
SPV_DIR="$WORK_DIR/spv"
mkdir -p "$SHADER_DIR" "$SPV_DIR"
"$BIN" --export-shaders "$SHADER_DIR" >/dev/null

for sh in tile.vert tile.frag warp.vert warp.frag; do
  glslangValidator -V "$SHADER_DIR/$sh" -o "$SPV_DIR/$sh.spv" >/dev/null
  if command -v spirv-val >/dev/null 2>&1; then
    spirv-val "$SPV_DIR/$sh.spv"
  fi
done
echo "[PASS] Compiled and validated 4 lume-render GLSL shaders to SPIR-V"

EVDEV_BIN="$WORK_DIR/evdev_buttons.bin"
generate_evdev_stream_file "$EVDEV_BIN"

echo "[virt-vulkan] Running Mesa lavapipe offscreen/headless render + evdev HUD + live WebRemote..."
REPORT="$WORK_DIR/vulkan_hud_report.json"
"$BIN" --run --spv-dir "$SPV_DIR" --evdev-input "$EVDEV_BIN" >"$REPORT"
cat "$REPORT"
echo "[PASS] Mesa lavapipe Vulkan + button-HUD + live WebRemote verified"

# Optional privileged capability 1: vkms DRM/KMS virtual display card
VKMS_DEV="$(detect_vkms_card || true)"
if [[ -n "$VKMS_DEV" && -r "$VKMS_DEV" ]]; then
  VKMS_CARD="$(basename "$VKMS_DEV")"
  CONN_COUNT="$(find "/sys/class/drm" -maxdepth 1 -name "${VKMS_CARD}-*" 2>/dev/null | wc -l | tr -d ' ')"
  echo "[PASS] vkms DRM virtual display detected: $VKMS_DEV (connectors=$CONN_COUNT)"
else
  echo "[SKIP] vkms DRM/KMS virtual scanout probe — vkms kernel module not loaded or inaccessible (needs root: modprobe vkms)"
  [[ "$STRICT_PRIV" -eq 0 ]] || exit 1
fi

# Optional privileged capability 2: kernel /dev/uinput virtual remote device
if [[ -w /dev/uinput ]]; then
  python3 - <<'PY'
import ctypes, fcntl, os, struct, time

UI_SET_EVBIT = 0x40045564
UI_SET_KEYBIT = 0x40045565
UI_DEV_SETUP = 0x405C5503
UI_DEV_CREATE = 0x5501
UI_DEV_DESTROY = 0x5502
EV_SYN, EV_KEY = 0, 1
KEY_MENU = 139

fd = os.open("/dev/uinput", os.O_WRONLY | os.O_NONBLOCK)
try:
    fcntl.ioctl(fd, UI_SET_EVBIT, EV_KEY)
    fcntl.ioctl(fd, UI_SET_KEYBIT, KEY_MENU)
    # struct uinput_setup { struct input_id id (4xH); char name[80]; __u32 ff_effects_max; }
    setup = struct.pack("<HHHH80sI", 0x06, 0x1234, 0x5678, 1, b"lume-virt-remote", 0)
    fcntl.ioctl(fd, UI_DEV_SETUP, setup)
    fcntl.ioctl(fd, UI_DEV_CREATE)
    time.sleep(0.05)
    os.write(fd, struct.pack("<qqHHi", 0, 0, EV_KEY, KEY_MENU, 1))
    os.write(fd, struct.pack("<qqHHi", 0, 0, EV_SYN, 0, 0))
    os.write(fd, struct.pack("<qqHHi", 0, 0, EV_KEY, KEY_MENU, 0))
    os.write(fd, struct.pack("<qqHHi", 0, 0, EV_SYN, 0, 0))
    fcntl.ioctl(fd, UI_DEV_DESTROY)
finally:
    os.close(fd)
PY
  echo "[PASS] kernel /dev/uinput virtual remote create/inject/destroy verified"
else
  echo "[SKIP] kernel /dev/uinput live device injection — /dev/uinput not writable without root/ACL (raw 64-bit struct input_event stream already verified above)"
  [[ "$STRICT_PRIV" -eq 0 ]] || exit 1
fi
