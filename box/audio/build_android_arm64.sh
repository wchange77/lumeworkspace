#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Reproducible Android ARM64 (API 28+) build of liblumeaudio.a with real <aaudio/AAudio.h>.
set -euo pipefail
export LC_ALL=C

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ndk=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}
work=${LUME_AUDIO_WORK:-"$script_dir/build-android-arm64"}
out=${LUME_AUDIO_OUT:-""}
api=${LUME_AUDIO_ANDROID_API:-28}
target=${LUME_AUDIO_ANDROID_TARGET:-aarch64-linux-android}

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
[[ -d $ndk ]] || die "NDK directory does not exist: $ndk"
ndk=$(cd -- "$ndk" && pwd)
[[ $api =~ ^[0-9]+$ && $api -ge 28 ]] || die "--api must be an integer >= 28 (got: $api)"
[[ $target == "aarch64-linux-android" || $target == "x86_64-linux-android" ]] || die "unsupported --target: $target"

detect_host_prebuilt() {
    local prebuilt_root="$1/toolchains/llvm/prebuilt"
    [[ -d $prebuilt_root ]] || return 1
    local os_name arch_name
    os_name=$(uname -s)
    arch_name=$(uname -m)
    local candidates=()
    case "$os_name" in
        Darwin)
            if [[ "$arch_name" == "arm64" ]]; then
                candidates=(darwin-arm64 darwin-x86_64)
            else
                candidates=(darwin-x86_64 darwin-arm64)
            fi
            ;;
        Linux)
            if [[ "$arch_name" == "aarch64" || "$arch_name" == "arm64" ]]; then
                candidates=(linux-aarch64 linux-x86_64)
            else
                candidates=(linux-x86_64 linux-aarch64)
            fi
            ;;
        *)
            candidates=(linux-x86_64 darwin-x86_64)
            ;;
    esac

    local c
    for c in "${candidates[@]}"; do
        if [[ -d "$prebuilt_root/$c/bin" ]]; then
            printf '%s\n' "$prebuilt_root/$c"
            return 0
        fi
    done
    return 1
}

toolchain=$(detect_host_prebuilt "$ndk") || die "no llvm prebuilt toolchain found under $ndk/toolchains/llvm/prebuilt"
cc="$toolchain/bin/${target}${api}-clang"
ar="$toolchain/bin/llvm-ar"
ranlib="$toolchain/bin/llvm-ranlib"

[[ -x $cc ]] || die "Android ${target} API ${api} clang not found at $cc"
[[ -x $ar ]] || die "llvm-ar not found at $ar"
[[ -x $ranlib ]] || die "llvm-ranlib not found at $ranlib"

mkdir -p -- "$work/obj"
if [[ -z $out ]]; then
    out="$work/liblumeaudio.a"
fi
mkdir -p -- "$(dirname -- "$out")"

sources=(
    src/ring_buffer.c
    src/audio_bus.c
    src/audio_route_json.c
    src/laf1_ingress.c
    src/backend_aaudio.c
    src/backend_pipewire.c
    src/backend_alsa.c
    src/backend_null.c
    src/backend_select.c
)

cflags=(
    -std=c11
    -O2
    -fPIC
    -Wall
    -Wextra
    -Werror
    -Wpedantic
    -ffile-prefix-map="$script_dir=/lume-audio"
    -I"$script_dir/include"
    -I"$script_dir/src"
)

objs=()
for rel in "${sources[@]}"; do
    src_path="$script_dir/$rel"
    base=$(basename -- "$rel" .c)
    obj="$work/obj/${base}.o"
    "$cc" "${cflags[@]}" -c "$src_path" -o "$obj"
    objs+=("$obj")
done

rm -f -- "$out"
"$ar" rcs "$out" "${objs[@]}"
"$ranlib" "$out"

# Smoke-link a shared probe against NDK libaaudio.so with --no-undefined and 16 KB
# page alignment to prove every AAudio API 28 symbol resolves cleanly and PT_LOAD is aligned.
probe_so="$work/liblumeaudio_link_probe.so"
"$cc" -shared -Wl,--no-undefined -Wl,-z,max-page-size=16384 \
    -Wl,--whole-archive "$out" -Wl,--no-whole-archive \
    -laaudio -lm -o "$probe_so"
verifier="$script_dir/../android/scripts/verify_16kb_alignment.py"
[[ -f $verifier ]] || die "missing 16 KB alignment verifier: $verifier"
python3 "$verifier" --elf "$probe_so"

echo "build_android_arm64: built $out (API ${api}, $(du -h "$out" | awk '{print $1}')) and verified libaaudio link"
