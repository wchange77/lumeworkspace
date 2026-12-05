#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Reproducible Android ARM64 PIE build of liblumemoonlight.so (separate-process Moonlight adapter).
# Packaged under jniLibs/arm64-v8a/liblumemoonlight.so as a PIE executable so Android 10+ W^X permits execution.
set -euo pipefail
export LC_ALL=C

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo_root=$(cd -- "$script_dir/../.." && pwd)
ndk=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}
work=${LUME_MOONLIGHT_WORK:-"$script_dir/build-android-arm64"}
out=${LUME_MOONLIGHT_OUT:-}
api=${LUME_MOONLIGHT_ANDROID_API:-28}
moonlight_dir=${LUME_MOONLIGHT_COMMON_C_DIR:-}
moonlight_lib=${LUME_MOONLIGHT_COMMON_C_LIB:-}

usage() {
    echo 'Usage: build_android_arm64.sh [--ndk DIR] [--work DIR] [--out FILE] [--api LEVEL] [--moonlight-dir DIR] [--moonlight-lib FILE]'
}

die() {
    echo "build_android_arm64: $*" >&2
    exit 1
}

while (( $# )); do
    case "$1" in
        --ndk|--work|--out|--api|--moonlight-dir|--moonlight-lib)
            [[ ${2:-} != -* && -n ${2:-} ]] || die "missing value for $1"
            case "$1" in
                --ndk) ndk="$2" ;;
                --work) work="$2" ;;
                --out) out="$2" ;;
                --api) api="$2" ;;
                --moonlight-dir) moonlight_dir="$2" ;;
                --moonlight-lib) moonlight_lib="$2" ;;
            esac
            shift 2
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        *)
            usage >&2
            die "unknown option $1"
            ;;
    esac
done

[[ -n "$ndk" ]] || die "set ANDROID_NDK_HOME / ANDROID_NDK_ROOT or pass --ndk"
[[ "$api" =~ ^[0-9]+$ && "$api" -ge 28 ]] || die "--api must be an integer >= 28 (got: $api)"
if [[ -z "$out" ]]; then
    out="$work/liblumemoonlight.so"
fi
ndk=$(cd -- "$ndk" && pwd)

extra_cflags=()
extra_ldflags=()
if [[ -n "$moonlight_dir" ]]; then
    moonlight_dir=$(cd -- "$moonlight_dir" && pwd)
    [[ -f "$moonlight_dir/src/Limelight.h" ]] || die "--moonlight-dir missing src/Limelight.h: $moonlight_dir"
    extra_cflags+=(-DLUME_HAVE_MOONLIGHT_COMMON_C=1 "-I$moonlight_dir/src")
    if [[ -n "$moonlight_lib" ]]; then
        [[ -f "$moonlight_lib" ]] || die "--moonlight-lib not found: $moonlight_lib"
        extra_ldflags+=("$moonlight_lib")
    elif [[ -f "$moonlight_dir/build-android-arm64/libmoonlight-common-c.a" ]]; then
        extra_ldflags+=("$moonlight_dir/build-android-arm64/libmoonlight-common-c.a")
    else
        die "--moonlight-dir specified without prebuilt ARM64 static library; pass --moonlight-lib /path/to/libmoonlight-common-c.a"
    fi
fi

uname_s=$(uname -s)
host=""
case "$uname_s" in
    Darwin)
        for cand in darwin-arm64 darwin-x86_64; do
            if [[ -d "$ndk/toolchains/llvm/prebuilt/$cand/bin" ]]; then
                host="$cand"
                break
            fi
        done
        ;;
    Linux)
        if [[ -d "$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin" ]]; then
            host="linux-x86_64"
        fi
        ;;
    *)
        die "unsupported host OS: $uname_s"
        ;;
esac
[[ -n "$host" ]] || die "Android NDK LLVM prebuilt toolchain not found under $ndk/toolchains/llvm/prebuilt"

toolchain="$ndk/toolchains/llvm/prebuilt/$host"
cc="$toolchain/bin/aarch64-linux-android${api}-clang"
strip_bin="$toolchain/bin/llvm-strip"
[[ -x "$cc" ]] || die "Android NDK API ${api} clang required at $cc"
[[ -x "$strip_bin" ]] || die "Android NDK llvm-strip required at $strip_bin"

mkdir -p -- "$work" "$(dirname -- "$out")"

srcs=(
    "$script_dir/src/crypto.c"
    "$script_dir/src/pairing.c"
    "$script_dir/src/backend_limelight.c"
    "$script_dir/src/video_pipeline.c"
    "$script_dir/src/audio_pipeline.c"
    "$script_dir/src/input_control.c"
    "$script_dir/src/lifecycle.c"
    "$script_dir/src/adapter.c"
    "$script_dir/src/main.c"
    "$repo_root/rtc/src/local_media_transport.c"
    "$repo_root/rtc/src/annexb.c"
    "$repo_root/rtc/src/tile_qos.c"
    "$repo_root/rtc/src/tile_fence.c"
    "$repo_root/rtc/src/au_wire.c"
    "$repo_root/box/audio/src/ring_buffer.c"
    "$repo_root/box/audio/src/audio_bus.c"
    "$repo_root/box/audio/src/audio_route_json.c"
)

objs=()
idx=0
for src in "${srcs[@]}"; do
    base=$(basename -- "$src" .c)
    obj="$work/${idx}_${base}.o"
    "$cc" -std=c11 -O2 -fPIE -Wall -Wextra -Werror -Wpedantic \
        -ffile-prefix-map="$repo_root=/lume" \
        -I"$script_dir/include" \
        -I"$script_dir/src" \
        -I"$repo_root/rtc/include" \
        -I"$repo_root/rtc/src" \
        -I"$repo_root/box/audio/include" \
        -I"$repo_root/box/audio/src" \
        ${extra_cflags[@]+"${extra_cflags[@]}"} \
        -c "$src" -o "$obj"
    objs+=("$obj")
    idx=$((idx + 1))
done

"$cc" -fPIE -pie -Wl,-z,max-page-size=16384 \
    "${objs[@]}" \
    ${extra_ldflags[@]+"${extra_ldflags[@]}"} \
    -lm \
    -o "$out"

"$strip_bin" "$out"
echo "build_android_arm64: built $out ($(du -h "$out" | awk '{print $1}'))"
