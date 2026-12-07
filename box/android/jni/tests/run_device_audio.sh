#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Builds device_audio_probe.c for ARM64 Android and runs it on a device over adb:
# the app's audio engine (box_audio_jni.c + box/audio) on the real AAudio output,
# fed through the AirPlay receiver's audio module. It plays a quiet 440 Hz tone
# for about 15 s on the device's media output. Only its own mktemp directory on
# the device is used, and only the file it pushed there is removed afterwards.
#
# Usage: run_device_audio.sh [--ndk DIR] [--serial SERIAL]
set -euo pipefail

repo=$(cd "$(dirname "$0")/../../../.." && pwd)
ndk=${ANDROID_NDK_HOME:-}
serial=${ANDROID_SERIAL:-}
while [[ $# -gt 0 ]]; do
    case $1 in
        --ndk) ndk=$2; shift 2 ;;
        --serial) serial=$2; shift 2 ;;
        *) echo "usage: $0 [--ndk DIR] [--serial SERIAL]" >&2; exit 2 ;;
    esac
done
[[ -n $ndk ]] || { echo "set --ndk or ANDROID_NDK_HOME" >&2; exit 2; }
adb=(adb)
[[ -n $serial ]] && adb+=(-s "$serial")

host=$(uname -s | tr '[:upper:]' '[:lower:]')-x86_64
cc="$ndk/toolchains/llvm/prebuilt/$host/bin/aarch64-linux-android28-clang"
[[ -x $cc ]] || { echo "no Android ARM64 clang at $cc" >&2; exit 2; }

out=$(mktemp -d)
trap 'rm -f "$out/device_audio_probe"; rmdir "$out"' EXIT
audio="$repo/box/audio"
"$cc" -std=c11 -O2 -g -Wall -Wextra -Werror -Wpedantic -fPIE -pie -pthread \
    -I"$audio/include" -I"$audio/src" -I"$repo/box/airplay" \
    "$repo/box/android/jni/tests/device_audio_probe.c" "$repo/box/airplay/airplay_audio.c" \
    "$audio/src/ring_buffer.c" "$audio/src/audio_bus.c" "$audio/src/audio_route_json.c" \
    "$audio/src/laf1_ingress.c" "$audio/src/backend_aaudio.c" "$audio/src/backend_pipewire.c" \
    "$audio/src/backend_alsa.c" "$audio/src/backend_null.c" "$audio/src/backend_select.c" \
    -laaudio -lm -ldl -o "$out/device_audio_probe"

dir=$("${adb[@]}" shell mktemp -d -p /data/local/tmp lume-audio.XXXXXX | tr -d '\r')
[[ $dir == /data/local/tmp/lume-audio.* ]] || { echo "device mktemp failed: $dir" >&2; exit 1; }
"${adb[@]}" push "$out/device_audio_probe" "$dir/" >/dev/null
status=0
"${adb[@]}" shell "cd '$dir' && ./device_audio_probe '$dir'" || status=$?
"${adb[@]}" shell "rm -f '$dir/device_audio_probe' && rmdir '$dir'" || echo "left behind on device: $dir" >&2
exit "$status"
