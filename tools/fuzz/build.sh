#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
#
# Build all LumeWorkspace untrusted-network C parser libFuzzer harnesses with
# AddressSanitizer + UndefinedBehaviorSanitizer.
#
# Usage:
#   tools/fuzz/build.sh [--out DIR] [--cc CLANG] [--only NAME]
#
# Environment overrides:
#   FUZZ_CC           Clang compiler that ships libFuzzer (auto-detected if unset)
#   FUZZ_EXTRA_FLAGS  Extra compiler/linker flags (e.g. --target / -resource-dir)
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/../.." && pwd)

OUT_DIR="$REPO_ROOT/build/fuzz"
CLANG="${FUZZ_CC:-}"
ONLY=""

while (( $# )); do
  case "$1" in
    --out)
      OUT_DIR="${2:?missing value for --out}"
      shift 2
      ;;
    --cc)
      CLANG="${2:?missing value for --cc}"
      shift 2
      ;;
    --only)
      ONLY="${2:?missing value for --only}"
      shift 2
      ;;
    -h|--help)
      sed -n '2,12p' "$0"
      exit 0
      ;;
    *)
      echo "build.sh: unknown option: $1" >&2
      exit 2
      ;;
  esac
done

probe_fuzzer_clang() {
  local cc="$1"
  shift || true
  local tmp_out="$OUT_DIR/.probe_fuzzer_$$"
  if "$cc" "$@" -x c -fsanitize=fuzzer,address,undefined - -o "$tmp_out" >/dev/null 2>&1 <<'EOF'
#include <stddef.h>
#include <stdint.h>
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t s) { (void)d; (void)s; return 0; }
EOF
  then
    rm -f "$tmp_out"
    return 0
  fi
  rm -f "$tmp_out"
  return 1
}

mkdir -p "$OUT_DIR"

EXTRA_FLAGS=()
if [[ -n "${FUZZ_EXTRA_FLAGS:-}" ]]; then
  # shellcheck disable=SC2206
  EXTRA_FLAGS=(${FUZZ_EXTRA_FLAGS})
fi

if [[ -z "$CLANG" ]]; then
  for cand in \
    /opt/homebrew/opt/llvm/bin/clang \
    "$HOME/.homebrew/opt/llvm/bin/clang" \
    /usr/local/opt/llvm/bin/clang \
    clang clang-19 clang-18 clang-17 clang-16; do
    if command -v "$cand" >/dev/null 2>&1; then
      resolved=$(command -v "$cand")
      if probe_fuzzer_clang "$resolved" "${EXTRA_FLAGS[@]}"; then
        CLANG="$resolved"
        break
      fi
    fi
  done
fi

if [[ -z "$CLANG" ]]; then
  echo "build.sh: no clang with libFuzzer+ASan+UBSan found." >&2
  echo "  macOS: install Homebrew llvm and pass --cc \$(brew --prefix llvm)/bin/clang" >&2
  echo "  Linux: install clang (e.g. apt install clang) or pass FUZZ_CC / FUZZ_EXTRA_FLAGS" >&2
  exit 1
fi

if ! probe_fuzzer_clang "$CLANG" "${EXTRA_FLAGS[@]}"; then
  echo "build.sh: selected compiler cannot link -fsanitize=fuzzer,address,undefined: $CLANG ${EXTRA_FLAGS[*]}" >&2
  exit 1
fi

echo "[fuzz-build] compiler: $CLANG (${EXTRA_FLAGS[*]:-default flags})"
echo "[fuzz-build] output:   $OUT_DIR"

COMMON_CFLAGS=(
  -std=c11
  -O1
  -g
  -fno-omit-frame-pointer
  -Wall
  -Wextra
  -Werror
  "-fsanitize=fuzzer,address,undefined"
  -fno-sanitize-recover=all
)

build_target() {
  local name="$1"
  shift
  if [[ -n "$ONLY" && "$ONLY" != "$name" ]]; then
    return 0
  fi
  echo "[fuzz-build] building $name"
  "$CLANG" "${EXTRA_FLAGS[@]}" "${COMMON_CFLAGS[@]}" "$@" -o "$OUT_DIR/$name"
}

build_target fuzz_lau1_annexb \
  -I"$REPO_ROOT/rtc/include" \
  -I"$REPO_ROOT/rtc/src" \
  -I"$REPO_ROOT/box/airplay" \
  "$SCRIPT_DIR/fuzz_lau1_annexb.c" \
  "$REPO_ROOT/rtc/src/au_wire.c" \
  "$REPO_ROOT/rtc/src/annexb.c"

build_target fuzz_miracast_mice \
  -I"$REPO_ROOT/box/miracast/include" \
  -I"$REPO_ROOT/box/miracast/src" \
  "$SCRIPT_DIR/fuzz_miracast_mice.c" \
  "$REPO_ROOT/box/miracast/src/ms_mice.c" \
  "$REPO_ROOT/box/miracast/src/control_lifecycle.c"

build_target fuzz_miracast_rtsp_wfd \
  -I"$REPO_ROOT/box/miracast/include" \
  -I"$REPO_ROOT/box/miracast/src" \
  "$SCRIPT_DIR/fuzz_miracast_rtsp_wfd.c" \
  "$REPO_ROOT/box/miracast/src/wfd_rtsp.c" \
  "$REPO_ROOT/box/miracast/src/wfd_caps.c"

build_target fuzz_miracast_mpegts \
  -I"$REPO_ROOT/box/miracast/include" \
  -I"$REPO_ROOT/box/miracast/src" \
  -I"$REPO_ROOT/box/audio/include" \
  "$SCRIPT_DIR/fuzz_miracast_mpegts.c" \
  "$REPO_ROOT/box/miracast/src/wfd_mpegts.c"

build_target fuzz_stream_dlna_url \
  -I"$REPO_ROOT/box/stream/include" \
  -I"$REPO_ROOT/box/stream/src" \
  "$SCRIPT_DIR/fuzz_stream_dlna_url.c" \
  "$REPO_ROOT/box/stream/src/dlna_ssdp.c" \
  "$REPO_ROOT/box/stream/src/dlna_soap.c" \
  "$REPO_ROOT/box/stream/src/dlna_dmr.c" \
  "$REPO_ROOT/box/stream/src/url_validate.c" \
  "$REPO_ROOT/box/stream/src/json_util.c" \
  "$REPO_ROOT/box/stream/src/lifecycle.c" \
  "$REPO_ROOT/box/stream/src/mediamtx_mgr.c" \
  -lm

build_target fuzz_airplay_media \
  -I"$REPO_ROOT/box/airplay" \
  -I"$REPO_ROOT/box/audio/include" \
  "$SCRIPT_DIR/fuzz_airplay_media.c" \
  "$REPO_ROOT/box/airplay/airplay_audio.c" \
  "$REPO_ROOT/box/airplay/airplay_video_url.c" \
  -lm -ldl

build_target fuzz_offline_mdns \
  -I"$REPO_ROOT/box/capture/include" \
  -I"$REPO_ROOT/box/capture/src" \
  "$SCRIPT_DIR/fuzz_offline_mdns.c" \
  "$REPO_ROOT/box/capture/offline/ipv4ll_mdns.c" \
  "$REPO_ROOT/box/capture/src/capture_lifecycle.c"

build_target fuzz_control_ndjson \
  -I"$REPO_ROOT/box/audio/include" \
  -I"$REPO_ROOT/box/stream/include" \
  -I"$REPO_ROOT/box/stream/src" \
  -I"$REPO_ROOT/box/miracast/include" \
  -I"$REPO_ROOT/box/miracast/src" \
  -I"$REPO_ROOT/box/moonlight/include" \
  -I"$REPO_ROOT/box/moonlight/src" \
  "$SCRIPT_DIR/fuzz_control_ndjson.c" \
  "$SCRIPT_DIR/fuzz_ndjson_miracast_shim.c" \
  "$REPO_ROOT/box/audio/src/audio_route_json.c" \
  "$REPO_ROOT/box/stream/src/lifecycle.c" \
  "$REPO_ROOT/box/stream/src/airplay_handoff.c" \
  "$REPO_ROOT/box/stream/src/json_util.c" \
  "$REPO_ROOT/box/stream/src/url_validate.c" \
  "$REPO_ROOT/box/miracast/src/control_lifecycle.c" \
  "$REPO_ROOT/box/moonlight/src/lifecycle.c" \
  "$REPO_ROOT/box/moonlight/src/input_control.c" \
  -lm

echo "[fuzz-build] done."
