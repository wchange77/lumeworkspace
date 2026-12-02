#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Builds the macOS ScreenCaptureKit -> IOSurfaceRef zero-copy direct-plug bridge
# against liblume_direct_capture.a and runs its headless self-test.
set -euo pipefail

if [[ "$(uname -s)" != "Darwin" ]]; then
  echo "SKIP: direct/macos requires macOS (Darwin)" >&2
  exit 0
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DIRECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$DIRECT_DIR/.." && pwd)"
OUT_DIR="${1:-$DIRECT_DIR/.build-macos-sck}"

mkdir -p "$OUT_DIR"
cmake -S "$DIRECT_DIR" -B "$OUT_DIR/cbuild" -DCMAKE_C_STANDARD=11 -DBUILD_TESTING=OFF
cmake --build "$OUT_DIR/cbuild" --target lume_direct_capture

swiftc \
  -O \
  -parse-as-library \
  -warnings-as-errors \
  -import-objc-header "$SCRIPT_DIR/Sources/LumeDirectBridge.h" \
  -I "$DIRECT_DIR/include" \
  -I "$REPO_ROOT/rtc/include" \
  "$SCRIPT_DIR/Sources/LumeDirectCapture.swift" \
  "$SCRIPT_DIR/Sources/LumeDirectCLI.swift" \
  "$OUT_DIR/cbuild/liblume_direct_capture.a" \
  -framework ScreenCaptureKit \
  -framework CoreMedia \
  -framework CoreVideo \
  -framework IOSurface \
  -framework CoreFoundation \
  -o "$OUT_DIR/lume-direct-macos"

"$OUT_DIR/lume-direct-macos" --self-test
