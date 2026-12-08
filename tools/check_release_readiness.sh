#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# LumeWorkspace full-stack release readiness & bringup verification gate.
# Runs every host-available test suite across governance, Python, C11/C++17 (ASan/UBSan),
# Wave 2/3/4 adapters, Go (-race), and Rust (--all-features), printing a clear PASS/SKIP/FAIL summary.
# All temporary build artifacts are placed strictly in an ephemeral temp directory outside the repo.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

WORK_TMP="$(mktemp -d "${TMPDIR:-/tmp}/lume-release-check.XXXXXX")"
trap 'rm -rf "$WORK_TMP"' EXIT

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

find_cc() {
  local c
  for c in "${CC:-}" cc clang gcc; do
    if [[ -n "$c" ]] && command -v "$c" >/dev/null 2>&1; then
      printf '%s\n' "$c"
      return 0
    fi
  done
  return 1
}

find_cxx() {
  local c
  for c in "${CXX:-}" c++ clang++ g++; do
    if [[ -n "$c" ]] && command -v "$c" >/dev/null 2>&1; then
      printf '%s\n' "$c"
      return 0
    fi
  done
  return 1
}

detect_jdk_home() {
  if [[ -n "${JAVA_HOME:-}" && -f "${JAVA_HOME}/include/jni.h" ]]; then
    printf '%s\n' "$JAVA_HOME"
    return 0
  fi
  if [[ "$(uname -s)" == "Darwin" ]]; then
    local jh
    jh="$(/usr/libexec/java_home 2>/dev/null || true)"
    if [[ -n "$jh" && -f "$jh/include/jni.h" ]]; then
      printf '%s\n' "$jh"
      return 0
    fi
    return 1
  fi
  if command -v javac >/dev/null 2>&1; then
    local jh
    jh="$(dirname "$(dirname "$(realpath "$(command -v javac)")")")"
    if [[ -f "$jh/include/jni.h" ]]; then
      printf '%s\n' "$jh"
      return 0
    fi
  fi
  return 1
}

CC_BIN="$(find_cc || true)"
CXX_BIN="$(find_cxx || true)"
JDK_HOME="$(detect_jdk_home || true)"

# 1. Public hygiene, license & cross-subsystem contract verifier
run_step "Public hygiene & contract conformance" bash ./tools/audit-public.sh
run_step "Contract verifier & audit negative-control tests" python3 -m unittest discover -s tools -p 'test_*.py' -v

# 2. Desktop branding, MIT VDD pin clearance & C++17 host tests
run_step "Desktop branding & extension tests" python3 -m unittest discover -s desktop/scripts -v
run_step "Desktop MIT VDD pin & commercial clearance" python3 desktop/scripts/vdd_mit_config.py --verify-pin --audit-tree

if [[ -n "$CXX_BIN" ]]; then
  run_vdd_mit_cpp() {
    local bin="$WORK_TMP/lume_vdd_mit_test"
    "$CXX_BIN" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer \
      -I"$ROOT/desktop/extensions" "$ROOT/desktop/extensions/vdd_mit_test.cpp" -o "$bin" && \
      "$bin"
  }
  run_step "Desktop MIT VDD C++17 tests (ASan/UBSan)" run_vdd_mit_cpp
else
  record SKIP "Desktop MIT VDD C++17 tests (ASan/UBSan)" "no C++ compiler installed"
fi

# 3. C11 suites (ASan/UBSan when supported by host toolchain)
run_cmake_c11() {
  local dir="$1"
  shift
  local slug="${dir//\//_}"
  local bdir="$WORK_TMP/cmake-${slug}"
  rm -rf "$bdir"
  cmake -S "$ROOT/$dir" -B "$bdir" -DCMAKE_C_STANDARD=11 \
    -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
    -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" "$@" && \
    cmake --build "$bdir" && \
    ctest --test-dir "$bdir" --output-on-failure
}

if command -v cmake >/dev/null 2>&1; then
  run_step "RTC C11 ABI & MediaCodec/QoS suite" run_cmake_c11 "rtc"
  run_step "HW Physical HID C11 bridge" run_cmake_c11 "hw/esp-hid"
  run_step "Direct-Plug C11 capture bridge" run_cmake_c11 "direct"
  run_step "Mobile Cast & Touch C11 bridge" run_cmake_c11 "mobile/bridge"

  run_cmake_interop() {
    local bdir="$WORK_TMP/cmake-tools_interop"
    rm -rf "$bdir"
    cmake -S "$ROOT/tools/interop" -B "$bdir" \
      -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
      -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" && \
      cmake --build "$bdir" && \
      ctest --test-dir "$bdir" --output-on-failure
  }
  run_step "Cross-subsystem C11/C++17 ABI interop" run_cmake_interop

  run_box_scrcpy() {
    local bdir="$WORK_TMP/cmake-box_scrcpy"
    rm -rf "$bdir"
    cmake -S "$ROOT/box/scrcpy" -B "$bdir" -DLUME_SCRCPY_ENABLE_SANITIZERS=ON && \
      cmake --build "$bdir" && \
      ctest --test-dir "$bdir" --output-on-failure && \
      bash -n "$ROOT/box/scrcpy/build_android_arm64.sh"
  }
  run_step "Box Scrcpy adapter (C11 ASan/UBSan)" run_box_scrcpy

  run_box_audio() {
    local bdir="$WORK_TMP/cmake-box_audio"
    rm -rf "$bdir"
    cmake -S "$ROOT/box/audio" -B "$bdir" -DLUME_AUDIO_ENABLE_SANITIZERS=ON && \
      cmake --build "$bdir" && \
      ctest --test-dir "$bdir" --output-on-failure && \
      bash -n "$ROOT/box/audio/build_android_arm64.sh"
  }
  run_step "Box Audio mixer (C11 ASan/UBSan)" run_box_audio

  run_box_stream() {
    local bdir="$WORK_TMP/cmake-box_stream"
    rm -rf "$bdir"
    cmake -S "$ROOT/box/stream" -B "$bdir" -DLUME_STREAM_ENABLE_SANITIZERS=ON && \
      cmake --build "$bdir" && \
      ctest --test-dir "$bdir" --output-on-failure && \
      bash -n "$ROOT/box/stream/fetch_mediamtx.sh" "$ROOT/box/stream/build_android_arm64.sh" && \
      bash "$ROOT/box/stream/fetch_mediamtx.sh" --dry-run --arch amd64 >/dev/null && \
      bash "$ROOT/box/stream/fetch_mediamtx.sh" --dry-run --arch arm64 >/dev/null
  }
  run_step "Box Stream & DLNA adapter (C11 ASan/UBSan)" run_box_stream

  run_box_capture() {
    local bdir="$WORK_TMP/cmake-box_capture"
    rm -rf "$bdir"
    cmake -S "$ROOT/box/capture" -B "$bdir" -DLUME_CAPTURE_ENABLE_SANITIZERS=ON && \
      cmake --build "$bdir" && \
      ctest --test-dir "$bdir" --output-on-failure && \
      "$bdir/lume-capture" --self-test >/dev/null && \
      "$bdir/lume-offline-net" --guide rk3588 --json >/dev/null && \
      "$bdir/lume-offline-net" --guide rk3566_android_nonroot --json >/dev/null
  }
  run_step "Box Capture & Offline Net adapter (C11 ASan/UBSan)" run_box_capture

  run_box_moonlight() {
    local bdir="$WORK_TMP/cmake-box_moonlight"
    rm -rf "$bdir"
    cmake -S "$ROOT/box/moonlight" -B "$bdir" -DLUME_MOONLIGHT_ENABLE_SANITIZERS=ON && \
      cmake --build "$bdir" && \
      ctest --test-dir "$bdir" --output-on-failure && \
      "$bdir/lume-moonlight" --self-test >/dev/null && \
      "$bdir/lume-moonlight" --manifest "$ROOT/box/moonlight/adapter-manifest.json" >/dev/null && \
      bash -n "$ROOT/box/moonlight/fetch_moonlight_common_c.sh" "$ROOT/box/moonlight/build_android_arm64.sh" && \
      bash "$ROOT/box/moonlight/fetch_moonlight_common_c.sh" --dry-run >/dev/null
  }
  run_step "Box Moonlight adapter (C11 ASan/UBSan)" run_box_moonlight

  run_box_miracast() {
    local bdir_off="$WORK_TMP/cmake-box_miracast_off"
    local bdir_on="$WORK_TMP/cmake-box_miracast_on"
    rm -rf "$bdir_off" "$bdir_on"
    cmake -S "$ROOT/box/miracast" -B "$bdir_off" && \
      cmake --build "$bdir_off" && \
      test ! -e "$bdir_off/lume-miracast" && \
      test ! -e "$bdir_off/liblume_miracast.a" && \
      cmake -S "$ROOT/box/miracast" -B "$bdir_on" -DLUME_ENABLE_MIRACAST=ON -DLUME_MIRACAST_ENABLE_SANITIZERS=ON && \
      cmake --build "$bdir_on" && \
      ctest --test-dir "$bdir_on" --output-on-failure && \
      "$bdir_on/lume-miracast" --self-test >/dev/null
  }
  run_step "Box Miracast Tier 2 plugin (OFF zero-target + ON ASan/UBSan)" run_box_miracast

  run_box_remote() {
    local bdir_off="$WORK_TMP/cmake-box_remote_off"
    local bdir_on="$WORK_TMP/cmake-box_remote_on"
    rm -rf "$bdir_off" "$bdir_on"
    cmake -S "$ROOT/box/remote" -B "$bdir_off" && \
      cmake --build "$bdir_off" && \
      test ! -e "$bdir_off/lume-remote-experimental" && \
      test ! -e "$bdir_off/liblume_remote_experimental.a" && \
      cmake -S "$ROOT/box/remote" -B "$bdir_on" -DLUME_ENABLE_EXPERIMENTAL_REMOTE=ON -DLUME_REMOTE_ENABLE_SANITIZERS=ON && \
      cmake --build "$bdir_on" && \
      ctest --test-dir "$bdir_on" --output-on-failure && \
      "$bdir_on/lume-remote-experimental" --self-test >/dev/null
  }
  run_step "Box Remote Tier 2 plugins (OFF zero-target + ON ASan/UBSan)" run_box_remote

  if [[ -n "$JDK_HOME" ]]; then
    run_mobile_host_jni() {
      local bdir="$WORK_TMP/cmake-mobile_host_jni"
      rm -rf "$bdir"
      JAVA_HOME="$JDK_HOME" cmake -S "$ROOT/mobile/android/app/src/main/cpp" -B "$bdir" \
        -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" && \
        cmake --build "$bdir" && \
        ctest --test-dir "$bdir" --output-on-failure
    }
    run_step "Mobile Android host JNI (C11 ASan/UBSan)" run_mobile_host_jni
  else
    record SKIP "Mobile Android host JNI (C11 ASan/UBSan)" "JDK / JNI headers not installed"
  fi
else
  record SKIP "CMake C11 suites (rtc, hw/esp-hid, direct, mobile, interop, box/*)" "cmake not installed"
fi

# 3a. Box AirPlay C11 ASan/UBSan tests & manifest assertion
if [[ -n "$CC_BIN" ]]; then
  run_box_airplay() {
    local out_dir="$WORK_TMP/airplay-tests"
    mkdir -p "$out_dir"
    "$CC_BIN" -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined -fno-omit-frame-pointer \
      -I"$ROOT/box/airplay" "$ROOT/box/airplay/test_lau1_frame.c" -o "$out_dir/test_lau1_frame" && \
      "$out_dir/test_lau1_frame" && \
    "$CC_BIN" -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined -fno-omit-frame-pointer \
      -I"$ROOT/box/airplay" "$ROOT/box/airplay/test_airplay_trusted_clients.c" "$ROOT/box/airplay/airplay_trusted_clients.c" \
      -o "$out_dir/test_airplay_trusted_clients" && \
      "$out_dir/test_airplay_trusted_clients" && \
    "$CC_BIN" -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined -fno-omit-frame-pointer \
      -I"$ROOT/box/airplay" "$ROOT/box/airplay/test_airplay_video_url.c" "$ROOT/box/airplay/airplay_video_url.c" \
      -lm -o "$out_dir/test_airplay_video_url" && \
      "$out_dir/test_airplay_video_url" && \
    "$CC_BIN" -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined -fno-omit-frame-pointer \
      -I"$ROOT/box/airplay" -I"$ROOT/box/audio/include" \
      "$ROOT/box/airplay/test_airplay_audio.c" "$ROOT/box/airplay/airplay_audio.c" \
      "$ROOT/box/audio/src/audio_bus.c" "$ROOT/box/audio/src/ring_buffer.c" "$ROOT/box/audio/src/audio_route_json.c" \
      "$ROOT/box/audio/src/laf1_ingress.c" \
      -lm -ldl -lpthread -o "$out_dir/test_airplay_audio" && \
      "$out_dir/test_airplay_audio" && \
    "$CC_BIN" -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined -fno-omit-frame-pointer \
      -I"$ROOT/box/airplay" -I"$ROOT/rtc/include" \
      "$ROOT/box/airplay/test_airplay_local_transport.c" "$ROOT/box/airplay/airplay_local_transport.c" \
      "$ROOT/rtc/src/local_media_transport.c" "$ROOT/rtc/src/annexb.c" \
      -lpthread -o "$out_dir/test_airplay_local_transport" && \
      "$out_dir/test_airplay_local_transport" && \
    bash -n "$ROOT/box/airplay/build_android_arm64.sh" && \
    python3 -c 'import json; m=json.load(open("box/airplay/adapter-manifest.json")); assert m["adapter"]=="airplay" and m["isolation"]=="separate_process" and m["auth_strength"]=="cryptographic"'
  }
  run_step "Box AirPlay adapter (5 C11 ASan/UBSan suites + manifest)" run_box_airplay
else
  record SKIP "Box AirPlay adapter (5 C11 ASan/UBSan suites + manifest)" "no C compiler installed"
fi

# 3b. macOS ScreenCaptureKit -> IOSurfaceRef zero-copy Swift bridge (Darwin only)
if [[ "$(uname -s)" == "Darwin" ]]; then
  if command -v swiftc >/dev/null 2>&1 && command -v cmake >/dev/null 2>&1; then
    run_macos_sck() {
      local bdir="$WORK_TMP/macos-sck"
      rm -rf "$bdir"
      bash "$ROOT/direct/macos/build_and_test.sh" "$bdir"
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

# 5. Rust workspace (--all-features) & Linux box runtime self-tests
if command -v cargo >/dev/null 2>&1; then
  run_step "Box Rust workspace (--all-features)" bash -c "cd '$ROOT/box' && RUSTFLAGS='-D warnings' cargo test --workspace --all-features"
  run_step "Box Linux NUC self-test" bash -c "cd '$ROOT/box' && cargo run --locked -p lume-box-linux -- --target nuc --self-test"
  run_step "Box Linux RK3588 self-test" bash -c "cd '$ROOT/box' && cargo run --locked -p lume-box-linux -- --target rk3588 --self-test"
else
  record SKIP "Box Rust workspace & box/linux self-tests" "cargo not installed on this host"
fi

# 6. Android Box host JNI C11 ASan/UBSan tests (when cargo, cc, and JDK are available)
if [[ -f "$ROOT/box/android/jni/tests/run.sh" ]]; then
  if command -v cargo >/dev/null 2>&1 && [[ -n "$CC_BIN" ]] && [[ -n "$JDK_HOME" ]]; then
    run_box_android_jni() {
      local had_dir=0
      [[ -d "$ROOT/box/android/build" ]] && had_dir=1
      local rc=0
      JAVA_HOME="$JDK_HOME" CC="$CC_BIN" CARGO_TARGET_DIR="$WORK_TMP/box-android-jni-cargo" \
        bash "$ROOT/box/android/jni/tests/run.sh" || rc=$?
      if [[ "$had_dir" -eq 0 ]]; then
        rm -rf "$ROOT/box/android/build"
      fi
      return $rc
    }
    run_step "Android Box host JNI (C11 ASan/UBSan)" run_box_android_jni
  else
    record SKIP "Android Box host JNI (C11 ASan/UBSan)" "cargo, C compiler, or JDK not installed"
  fi
fi

echo ""
echo "================ Release Readiness Summary ================"
printf "%b\n" "$SUMMARY"
echo "-----------------------------------------------------------"
echo "Totals: PASS=${PASS}  SKIP=${SKIP}  FAIL=${FAIL}"

if [[ "$FAIL" -ne 0 ]]; then
  exit 1
fi
