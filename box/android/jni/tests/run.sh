#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../../.." && pwd)
tests="$repo/box/android/jni/tests"
out="$repo/box/android/build/host-tests"
jdk=${JAVA_HOME:-$(dirname "$(dirname "$(realpath "$(command -v javac)")")")}
mkdir -p -- "$out/tmp"
export TMPDIR="$out/tmp"
export CARGO_TARGET_DIR=${CARGO_TARGET_DIR:-"$out/cargo-target"}
CARGO_TARGET_DIR=$(realpath -m -- "$CARGO_TARGET_DIR")
cargo build --locked --manifest-path "$repo/box/Cargo.toml" -p lume-box --features native-vulkan
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Wpedantic -g -fno-omit-frame-pointer \
    -fsanitize=address,undefined -fno-pie -no-pie -pthread \
    -I"$tests/include" -I"$jdk/include" -I"$jdk/include/linux" \
    -I"$repo/box/include" -I"$repo/rtc/include" "$tests/test_jni.c" \
    -L"$CARGO_TARGET_DIR/debug" -Wl,-rpath,"$CARGO_TARGET_DIR/debug" -llume_box -o "$out/test-jni"
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 "$out/test-jni"
