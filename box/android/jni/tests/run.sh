#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../../.." && pwd)
tests="$repo/box/android/jni/tests"
out="$repo/box/android/build/host-tests"
os_name=$(uname -s)

if [[ -n "${JAVA_HOME:-}" ]]; then
    jdk="$JAVA_HOME"
elif [[ "$os_name" == "Darwin" ]] && command -v /usr/libexec/java_home >/dev/null 2>&1; then
    jdk=$(/usr/libexec/java_home)
else
    jdk=$(dirname "$(dirname "$(realpath "$(command -v javac)")")")
fi

mkdir -p -- "$out/tmp"
export TMPDIR="$out/tmp"
raw_target_dir=${CARGO_TARGET_DIR:-"$out/cargo-target"}
mkdir -p -- "$raw_target_dir"
CARGO_TARGET_DIR=$(cd -- "$raw_target_dir" && pwd)
export CARGO_TARGET_DIR

cargo build --locked --manifest-path "$repo/box/Cargo.toml" -p lume-box --features native-vulkan

extra_cflags=()
if [[ "$os_name" == "Darwin" ]]; then
    jdk_md="$jdk/include/darwin"
    asan_opts="halt_on_error=1"
else
    jdk_md="$jdk/include/linux"
    extra_cflags+=(-fno-pie -no-pie)
    asan_opts="detect_leaks=1:halt_on_error=1"
fi

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Wpedantic -g -fno-omit-frame-pointer \
    -fsanitize=address,undefined ${extra_cflags[@]+"${extra_cflags[@]}"} -pthread \
    -I"$tests/include" -I"$jdk/include" -I"$jdk_md" \
    -I"$repo/box/include" -I"$repo/rtc/include" "$tests/test_jni.c" \
    -L"$CARGO_TARGET_DIR/debug" -Wl,-rpath,"$CARGO_TARGET_DIR/debug" -llume_box -o "$out/test-jni"
ASAN_OPTIONS="$asan_opts" UBSAN_OPTIONS=halt_on_error=1 "$out/test-jni"
