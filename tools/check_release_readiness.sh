#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# LumeWorkspace full-stack release readiness & bringup verification gate.
# Runs every host-available test suite across governance, Python, C11 (ASan/UBSan),
# Go (-race), and Rust (--all-features), printing a clear PASS/SKIP/FAIL summary.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

PASS=0
SKIP=0
FAIL=0
SUMMARY=""

record() {
  local status="$1" name="$2" detail="$3"
  SUMMARY="${SUMMARY}\n  [${status}] ${name}${detail:+ — ${detail}}"
  case "$status" in
    PASS) PASS=$((PASS + 1)) ;;
    SKIP) SKIP=$((SKIP + 1)) ;;
    FAIL) FAIL=$((FAIL + 1)) ;;
  esac
}

run_step() {
  local name="$1"; shift
  echo "==> ${name}"
  if "$@"; then
    record PASS "$name" ""
  else
    record FAIL "$name" "command failed"
  fi
}

# 1. Public hygiene, license & cross-subsystem contract verifier
run_step "Public hygiene & contract conformance" bash ./tools/audit-public.sh
run_step "Contract verifier negative-control tests" python3 -m unittest discover -s tools -p 'test_*.py' -v

# 2. Desktop branding & extension layer Python tests
run_step "Desktop branding & extension tests" python3 -m unittest discover -s desktop/scripts -v

# 3. C11 suites (ASan/UBSan when supported by host toolchain)
run_cmake_c11() {
  local dir="$1"
  local bdir="$ROOT/$dir/.build-release-check"
  rm -rf "$bdir"
  local rc=0
  cmake -S "$ROOT/$dir" -B "$bdir" -DCMAKE_C_STANDARD=11 \
    -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
    -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" && \
    cmake --build "$bdir" && \
    ctest --test-dir "$bdir" --output-on-failure || rc=$?
  rm -rf "$bdir"
  return $rc
}

if command -v cmake >/dev/null 2>&1; then
  run_step "RTC C11 ABI & MediaCodec/QoS suite" run_cmake_c11 "rtc"
  run_step "HW Physical HID C11 bridge" run_cmake_c11 "hw/esp-hid"
  run_step "Direct-Plug C11 capture bridge" run_cmake_c11 "direct"
  run_step "Mobile Cast & Touch C11 bridge" run_cmake_c11 "mobile/bridge"
  run_cmake_interop() {
    local bdir="$ROOT/tools/interop/.build-release-check"
    rm -rf "$bdir"
    local rc=0
    cmake -S "$ROOT/tools/interop" -B "$bdir" \
      -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
      -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" && \
      cmake --build "$bdir" && \
      ctest --test-dir "$bdir" --output-on-failure || rc=$?
    rm -rf "$bdir"
    return $rc
  }
  run_step "Cross-subsystem C11/C++17 ABI interop" run_cmake_interop
else
  record SKIP "C11 suites (rtc, hw/esp-hid, direct, mobile/bridge, interop)" "cmake not installed"
fi

# 3b. macOS ScreenCaptureKit -> IOSurfaceRef zero-copy Swift bridge (Darwin only)
if [[ "$(uname -s)" == "Darwin" ]]; then
  if command -v swiftc >/dev/null 2>&1 && command -v cmake >/dev/null 2>&1; then
    run_macos_sck() {
      local bdir="$ROOT/direct/.build-macos-release-check"
      rm -rf "$bdir"
      local rc=0
      bash "$ROOT/direct/macos/build_and_test.sh" "$bdir" || rc=$?
      rm -rf "$bdir"
      return $rc
    }
    run_step "Direct-Plug macOS ScreenCaptureKit bridge" run_macos_sck
  else
    record SKIP "Direct-Plug macOS ScreenCaptureKit bridge" "swiftc or cmake not installed"
  fi
fi

# 3c. iOS LumeCast Swift Core unit tests (Darwin only, when ios/LumeCast is present)
if [[ "$(uname -s)" == "Darwin" ]]; then
  if [[ -f "$ROOT/ios/LumeCast/scripts/build_ios.sh" ]]; then
    if command -v swiftc >/dev/null 2>&1; then
      run_step "iOS LumeCast Swift Core unit tests" bash "$ROOT/ios/LumeCast/scripts/build_ios.sh" --test
    else
      record SKIP "iOS LumeCast Swift Core unit tests" "swiftc not installed"
    fi
  else
    record SKIP "iOS LumeCast Swift Core unit tests" "ios/LumeCast/scripts/build_ios.sh not present"
  fi
fi

# 4. Go suites (-race, uncached)
if command -v go >/dev/null 2>&1; then
  run_step "Hub Go race tests" bash -c "cd '$ROOT/hub' && go test -race -count=1 ./..."
  run_step "Desktop HubBridge Go race tests" bash -c "cd '$ROOT/desktop/hubbridge' && go test -race -count=1 ./..."
else
  record SKIP "Go suites (hub, desktop/hubbridge)" "go not installed"
fi

# 5. Rust workspace (--all-features)
if command -v cargo >/dev/null 2>&1; then
  run_step "Box Rust workspace (--all-features)" bash -c "cd '$ROOT/box' && RUSTFLAGS='-D warnings' cargo test --workspace --all-features"
else
  record SKIP "Box Rust workspace (--all-features)" "cargo not installed on this host"
fi

echo ""
echo "================ Release Readiness Summary ================"
printf "%b\n" "$SUMMARY"
echo "-----------------------------------------------------------"
echo "Totals: PASS=${PASS}  SKIP=${SKIP}  FAIL=${FAIL}"

if [[ "$FAIL" -ne 0 ]]; then
  exit 1
fi
