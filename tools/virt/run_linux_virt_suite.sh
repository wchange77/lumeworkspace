#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Orchestrator for the Linux virtual-hardware verification suite replacing NUC / RK3588
# hardware boxes (Phase 1 + Phase 4 exit gates).
set -euo pipefail

VIRT_DIR="$(cd "$(dirname "$0")" && pwd)"
SUITE="all"
DRY_RUN=0
SELF_TEST=0
STRICT_PRIV=0
WORK_DIR=""

usage() {
  cat <<'EOF'
Usage: run_linux_virt_suite.sh [OPTIONS]

Runs the Linux virtual-hardware verification tracks:
  vulkan  : box/linux Mesa lavapipe Vulkan rendering + button-HUD + live WebRemote
  net     : hub/netmode + isolated unshare -rn veth IPv4LL/mDNS/dnsmasq + mac80211_hwsim
  capture : box/capture synthetic ffmpeg H.264/SOCK_SEQPACKET + live v4l2loopback V4L2

Options:
  --suite <all|vulkan|net|capture>  Select track(s) to run (default: all)
  --work-dir DIR                    Shared scratch/build dir (default: ephemeral mktemp dir)
  --dry-run                         Show planned steps without executing
  --self-test                       Run offline self-tests across all tracks (mktemp only)
  --strict-priv                     Fail instead of SKIP when optional privileged capabilities are absent
  -h, --help                        Show this help text
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --suite)
      [[ $# -ge 2 && -n "$2" ]] || { echo "run_linux_virt_suite: --suite requires a value" >&2; exit 2; }
      SUITE="$2"
      shift 2
      ;;
    --work-dir)
      [[ $# -ge 2 && -n "$2" ]] || { echo "run_linux_virt_suite: --work-dir requires a value" >&2; exit 2; }
      WORK_DIR="$2"
      shift 2
      ;;
    --dry-run) DRY_RUN=1; shift ;;
    --self-test) SELF_TEST=1; shift ;;
    --strict-priv) STRICT_PRIV=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "run_linux_virt_suite: unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

case "$SUITE" in
  all|vulkan|net|capture) ;;
  *) echo "run_linux_virt_suite: invalid --suite '$SUITE' (expected all|vulkan|net|capture)" >&2; exit 2 ;;
esac

EXTRA_ARGS=()
[[ "$DRY_RUN" -eq 1 ]] && EXTRA_ARGS+=(--dry-run)
[[ "$SELF_TEST" -eq 1 ]] && EXTRA_ARGS+=(--self-test)
[[ "$STRICT_PRIV" -eq 1 ]] && EXTRA_ARGS+=(--strict-priv)

OWN_TMP=0
if [[ "$DRY_RUN" -eq 0 && "$SELF_TEST" -eq 0 ]]; then
  if [[ -z "$WORK_DIR" ]]; then
    WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/lume-virt-suite.XXXXXX")"
    OWN_TMP=1
    trap 'rm -rf "$WORK_DIR"' EXIT
  else
    mkdir -p "$WORK_DIR"
  fi
fi

PASS=0
FAIL=0
SUMMARY=""

run_track() {
  local name="$1" script="$2" subdir="$3"
  local args=("${EXTRA_ARGS[@]}")
  if [[ "$DRY_RUN" -eq 0 && "$SELF_TEST" -eq 0 ]]; then
    args+=(--work-dir "$WORK_DIR/$subdir")
  fi
  echo "================================================================"
  echo "==> Track: $name"
  echo "================================================================"
  if bash "$VIRT_DIR/$script" "${args[@]}"; then
    PASS=$((PASS + 1))
    SUMMARY="${SUMMARY}\n  [PASS] $name"
  else
    FAIL=$((FAIL + 1))
    SUMMARY="${SUMMARY}\n  [FAIL] $name"
  fi
}

if [[ "$SUITE" == "all" || "$SUITE" == "vulkan" ]]; then
  run_track "vulkan (box/linux lavapipe + button HUD + WebRemote)" "virt_vulkan_hud.sh" "vulkan"
fi
if [[ "$SUITE" == "all" || "$SUITE" == "net" ]]; then
  run_track "net (hub/netmode + veth IPv4LL/mDNS + mac80211_hwsim)" "virt_netmode_offline.sh" "net"
fi
if [[ "$SUITE" == "all" || "$SUITE" == "capture" ]]; then
  run_track "capture (box/capture synthetic ffmpeg + v4l2loopback)" "virt_capture_pipeline.sh" "capture"
fi

echo "================================================================"
echo "Linux Virtual-Hardware Suite Summary: PASS=$PASS FAIL=$FAIL"
printf '%b\n' "$SUMMARY"
echo "================================================================"

[[ "$FAIL" -eq 0 ]]
