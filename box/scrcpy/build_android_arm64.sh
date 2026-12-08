#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Reproducible Android ARM64 PIE build of liblumescrcpy.so (pure C11 thin scrcpy-server client).
# Packaged under jniLibs/arm64-v8a/liblumescrcpy.so as a PIE executable so Android 10+ W^X permits execution.
set -euo pipefail
export LC_ALL=C

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ndk=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}
work=${LUME_SCRCPY_WORK:-"$script_dir/build-android-arm64"}
out=${LUME_SCRCPY_OUT:-}
api=${LUME_SCRCPY_ANDROID_API:-28}
target=${LUME_SCRCPY_ANDROID_TARGET:-aarch64-linux-android}

usage() {
    echo 'Usage: build_android_arm64.sh [--ndk DIR] [--work DIR] [--out FILE] [--api LEVEL] [--target TRIPLE]'
}
die() { echo "build_android_arm64: $*" >&2; exit 1; }

while (( $# )); do
    case $1 in
        --ndk|--work|--out|--api|--target)
            [[ ${2:-} != -* && -n ${2:-} ]] || die "missing value for $1"
            case $1 in
                --ndk) ndk=$2 ;;
                --work) work=$2 ;;
                --out) out=$2 ;;
                --api) api=$2 ;;
                --target) target=$2 ;;
            esac
            shift 2 ;;
        --help|-h) usage; exit 0 ;;
        *) usage >&2; die "unknown option $1" ;;
    esac
done

[[ -n $ndk ]] || die "set ANDROID_NDK_HOME / ANDROID_NDK_ROOT or pass --ndk"
[[ $api =~ ^[0-9]+$ && $api -ge 28 ]] || die "--api must be an integer >= 28 (got: $api)"
[[ $target == "aarch64-linux-android" || $target == "x86_64-linux-android" ]] || die "unsupported --target: $target"
if [[ -z $out ]]; then
    out="$work/liblumescrcpy.so"
fi
ndk=$(cd -- "$ndk" && pwd)

uname_s=$(uname -s)
host=""
case "$uname_s" in
    Darwin)
        for cand in darwin-arm64 darwin-x86_64; do
            if [[ -d "$ndk/toolchains/llvm/prebuilt/$cand/bin" ]]; then
                host=$cand
                break
            fi
        done
        ;;
    Linux)
        if [[ -d "$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin" ]]; then
            host=linux-x86_64
        fi
        ;;
    *)
        die "unsupported host OS: $uname_s"
        ;;
esac
[[ -n $host ]] || die "Android NDK LLVM prebuilt toolchain not found under $ndk/toolchains/llvm/prebuilt"

toolchain="$ndk/toolchains/llvm/prebuilt/$host"
cc="$toolchain/bin/${target}${api}-clang"
strip_bin="$toolchain/bin/llvm-strip"
[[ -x $cc ]] || die "Android NDK ${target} API ${api} clang required at $cc"
[[ -x $strip_bin ]] || die "Android NDK llvm-strip required at $strip_bin"

mkdir -p -- "$work" "$(dirname -- "$out")"

srcs=(
    "$script_dir/src/adb_client.c"
    "$script_dir/src/scrcpy_stream.c"
    "$script_dir/src/lau1_bridge.c"
    "$script_dir/src/lau1_gop_queue.c"
    "$script_dir/src/uhid_control.c"
    "$script_dir/src/adapter.c"
    "$script_dir/src/main.c"
)

objs=()
for src in "${srcs[@]}"; do
    base=$(basename -- "$src" .c)
    obj="$work/${base}.o"
    "$cc" -std=c11 -O2 -fPIE -Wall -Wextra -Werror -Wpedantic \
        -ffile-prefix-map="$script_dir=/lume-scrcpy" \
        -I"$script_dir/include" -I"$script_dir/src" \
        -c "$src" -o "$obj"
    objs+=("$obj")
done

"$cc" -fPIE -pie -Wl,-z,max-page-size=16384 \
    "${objs[@]}" \
    -lm \
    -o "$out"

"$strip_bin" "$out"
verifier="$script_dir/../android/scripts/verify_16kb_alignment.py"
[[ -f $verifier ]] || die "missing 16 KB alignment verifier: $verifier"
python3 "$verifier" --elf "$out"
echo "build_android_arm64: built $out ($(du -h "$out" | awk '{print $1}'))"
