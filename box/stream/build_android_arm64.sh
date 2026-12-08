#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Reproducible Android ARM64 PIE build of liblumestream.so and liblumedlnadmr.so.
# Packaged under jniLibs/arm64-v8a/ as PIE executables so Android 10+ W^X permits execution.
set -euo pipefail
export LC_ALL=C

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo_root=$(cd -- "$script_dir/../.." && pwd)
ndk=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}
work=${LUME_STREAM_WORK:-"$script_dir/build-android-arm64"}
out_dir=${LUME_STREAM_OUT_DIR:-}
api=${LUME_STREAM_ANDROID_API:-28}

usage() {
    echo 'Usage: build_android_arm64.sh [--ndk DIR] [--work DIR] [--out-dir DIR] [--api LEVEL]'
}

die() {
    echo "build_android_arm64: $*" >&2
    exit 1
}

while (( $# )); do
    case "$1" in
        --ndk|--work|--out-dir|--api)
            [[ ${2:-} != -* && -n ${2:-} ]] || die "missing value for $1"
            case "$1" in
                --ndk) ndk="$2" ;;
                --work) work="$2" ;;
                --out-dir) out_dir="$2" ;;
                --api) api="$2" ;;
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
if [[ -z "$out_dir" ]]; then
    out_dir="$work"
fi
ndk=$(cd -- "$ndk" && pwd)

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

mkdir -p -- "$work" "$out_dir"

common_srcs=(
    "$script_dir/src/json_util.c"
    "$script_dir/src/url_validate.c"
    "$script_dir/src/lifecycle.c"
    "$script_dir/src/mediamtx_mgr.c"
    "$script_dir/src/ffmpeg_pull.c"
    "$script_dir/src/video_egress.c"
    "$script_dir/src/audio_egress.c"
    "$script_dir/src/airplay_handoff.c"
    "$script_dir/src/dlna_ssdp.c"
    "$script_dir/src/dlna_soap.c"
    "$script_dir/src/dlna_dmr.c"
    "$script_dir/src/discovery.c"
    "$repo_root/rtc/src/local_media_transport.c"
    "$repo_root/rtc/src/annexb.c"
    "$repo_root/rtc/src/tile_qos.c"
    "$repo_root/box/audio/src/ring_buffer.c"
    "$repo_root/box/audio/src/audio_bus.c"
    "$repo_root/box/audio/src/audio_route_json.c"
)

compile_obj() {
    local src="$1"
    local name="$2"
    local obj="$work/${name}.o"
    "$cc" -std=c11 -O2 -fPIE -Wall -Wextra -Werror -Wpedantic \
        -ffile-prefix-map="$repo_root=/lume" \
        -I"$script_dir/include" \
        -I"$script_dir/src" \
        -I"$repo_root/rtc/include" \
        -I"$repo_root/rtc/src" \
        -I"$repo_root/box/audio/include" \
        -I"$repo_root/box/audio/src" \
        -c "$src" -o "$obj"
    printf '%s' "$obj"
}

common_objs=()
idx=0
for src in "${common_srcs[@]}"; do
    base=$(basename -- "$src" .c)
    common_objs+=("$(compile_obj "$src" "${idx}_${base}")")
    idx=$((idx + 1))
done

stream_main_obj=$(compile_obj "$script_dir/src/main.c" "stream_main")
dlna_main_obj=$(compile_obj "$script_dir/src/dlna_main.c" "dlna_main")

stream_out="$out_dir/liblumestream.so"
dlna_out="$out_dir/liblumedlnadmr.so"

"$cc" -fPIE -pie -Wl,-z,max-page-size=16384 \
    "${common_objs[@]}" "$stream_main_obj" \
    -lm -o "$stream_out"
"$strip_bin" "$stream_out"

"$cc" -fPIE -pie -Wl,-z,max-page-size=16384 \
    "${common_objs[@]}" "$dlna_main_obj" \
    -lm -o "$dlna_out"
"$strip_bin" "$dlna_out"

echo "build_android_arm64: built $stream_out and $dlna_out"
