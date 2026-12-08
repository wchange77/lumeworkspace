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
audio_cflags=()
if [[ "$os_name" == "Darwin" ]]; then
    jdk_md="$jdk/include/darwin"
    asan_opts="halt_on_error=1"
else
    jdk_md="$jdk/include/linux"
    extra_cflags+=(-fno-pie -no-pie)
    audio_cflags=(-D_POSIX_C_SOURCE=200809L)
    asan_opts="detect_leaks=1:halt_on_error=1"
fi

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Wpedantic -g -fno-omit-frame-pointer \
    -fsanitize=address,undefined ${extra_cflags[@]+"${extra_cflags[@]}"} -pthread \
    -I"$tests/include" -I"$jdk/include" -I"$jdk_md" \
    -I"$repo/box/include" -I"$repo/rtc/include" "$tests/test_jni.c" \
    -L"$CARGO_TARGET_DIR/debug" -Wl,-rpath,"$CARGO_TARGET_DIR/debug" -llume_box -o "$out/test-jni"
ASAN_OPTIONS="$asan_opts" UBSAN_OPTIONS=halt_on_error=1 "$out/test-jni"

# Box audio output: box_audio_jni.c and all of box/audio against the fake AAudio harness.
audio="$repo/box/audio"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Wpedantic -g -fno-omit-frame-pointer \
    -fsanitize=address,undefined ${extra_cflags[@]+"${extra_cflags[@]}"} \
    ${audio_cflags[@]+"${audio_cflags[@]}"} -pthread -DLUME_AUDIO_FAKE_AAUDIO=1 \
    -I"$audio/tests/fake_aaudio/include" -I"$audio/tests/fake_aaudio" -I"$audio/include" -I"$audio/src" \
    -I"$jdk/include" -I"$jdk_md" "$tests/test_box_audio.c" "$audio"/src/*.c \
    "$audio/tests/fake_aaudio/fake_aaudio.c" -lm -ldl -o "$out/test-box-audio"
ASAN_OPTIONS="$asan_opts" UBSAN_OPTIONS=halt_on_error=1 "$out/test-box-audio"
# The on-device probe (run_device_audio.sh) needs a device; here it only has to compile.
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Wpedantic -fsyntax-only ${audio_cflags[@]+"${audio_cflags[@]}"} \
    -I"$audio/tests/fake_aaudio/include" -I"$audio/include" -I"$audio/src" -I"$repo/box/airplay" \
    -I"$jdk/include" -I"$jdk_md" "$tests/device_audio_probe.c"
