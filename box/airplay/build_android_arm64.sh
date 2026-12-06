#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Reproducible Android ARM64 PIE build of liblumeairplay.so (wrapping pinned FDH2/UxPlay + libplist + OpenSSL libcrypto).
set -euo pipefail
export LC_ALL=C

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ndk=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}
work=${LUME_AIRPLAY_WORK:-"$script_dir/build-android-arm64"}
out=${LUME_AIRPLAY_OUT:-"$work/liblumeairplay.so"}

UXPLAY_REPO="https://github.com/FDH2/UxPlay.git"
UXPLAY_COMMIT="dcbeb072d537521037d9a3f99e9ce00cf0a93b71"
LIBPLIST_REPO="https://github.com/libimobiledevice/libplist.git"
LIBPLIST_COMMIT="2117b8fdb6b4096455bd2041a63e59a028120136"
OPENSSL_REPO="https://github.com/openssl/openssl.git"
OPENSSL_COMMIT="938b2b47eb2a7c2d12fd0f23aa14b560249883ca" # openssl-3.5.10 LTS

usage() {
    echo 'Usage: build_android_arm64.sh [--ndk DIR] [--work DIR] [--out FILE]'
}
die() { echo "build_android_arm64: $*" >&2; exit 1; }

while (( $# )); do
    case $1 in
        --ndk|--work|--out)
            [[ ${2:-} != -* && -n ${2:-} ]] || die "missing value for $1"
            case $1 in
                --ndk) ndk=$2 ;;
                --work) work=$2 ;;
                --out) out=$2 ;;
            esac
            shift 2 ;;
        --help|-h) usage; exit 0 ;;
        *) usage >&2; die "unknown option $1" ;;
    esac
done

[[ -n $ndk ]] || die "set ANDROID_NDK_HOME or pass --ndk"
ndk=$(realpath -- "$ndk")
host=linux-x86_64
toolchain="$ndk/toolchains/llvm/prebuilt/$host"
cc="$toolchain/bin/aarch64-linux-android28-clang"
ar="$toolchain/bin/llvm-ar"
ranlib="$toolchain/bin/llvm-ranlib"
strip_bin="$toolchain/bin/llvm-strip"
[[ -x $cc ]] || die "Linux x86-64 Android NDK with API 28 clang required at $cc"

mkdir -p -- "$work" "$(dirname -- "$out")"
prefix="$work/sysroot"
mkdir -p -- "$prefix/lib" "$prefix/include"

fetch_pinned() {
    local dir=$1 repo=$2 ref=$3
    if [[ -d $dir/.git ]] && [[ "$(git -C "$dir" rev-parse HEAD 2>/dev/null || true)" == "$ref" ]]; then
        return 0
    fi
    rm -rf -- "$dir"
    git init -q "$dir"
    git -C "$dir" remote add origin "$repo"
    git -C "$dir" fetch --depth 1 origin "$ref"
    git -C "$dir" checkout -q FETCH_HEAD
    [[ "$(git -C "$dir" rev-parse HEAD)" == "$ref" ]] || die "expected $ref in $dir"
}

if [[ ! -f $prefix/lib/libcrypto.a || ! -f $prefix/include/openssl/evp.h ]]; then
    fetch_pinned "$work/openssl" "$OPENSSL_REPO" "$OPENSSL_COMMIT"
    (
        cd "$work/openssl"
        export ANDROID_NDK_ROOT="$ndk"
        export PATH="$toolchain/bin:$PATH"
        ./Configure android-arm64 -D__ANDROID_API__=28 no-shared no-tests no-apps no-docs \
            no-ssl no-tls no-dtls no-engine no-legacy --prefix="$prefix" >/dev/null
        make -j"$(nproc)" build_libs >/dev/null
        make install_dev >/dev/null
    )
fi

if [[ ! -f $prefix/lib/libplist-2.0.a || ! -f $prefix/include/plist/plist.h ]]; then
    fetch_pinned "$work/libplist" "$LIBPLIST_REPO" "$LIBPLIST_COMMIT"
    mkdir -p "$work/build-plist"
    objs=()
    for f in "$work/libplist"/src/*.c "$work/libplist/libcnary/node.c" "$work/libplist/libcnary/node_list.c"; do
        base=$(basename "$f")
        [[ $base == main.c || $base == plistutil.c || $base == test* ]] && continue
        [[ -f $f ]] || continue
        obj="$work/build-plist/${base%.c}.o"
        "$cc" -O2 -fPIC -ffile-prefix-map="$work/libplist=/libplist" -DPACKAGE_VERSION=\"2.6.0\" \
            -DHAVE_STRNDUP=1 -DHAVE_STRDUP=1 -DHAVE_ASPRINTF=1 -DHAVE_VASPRINTF=1 -DHAVE_ENDIAN_H=1 \
            -I"$work/libplist/include" -I"$work/libplist/src" -I"$work/libplist/libcnary/include" \
            -c "$f" -o "$obj"
        objs+=("$obj")
    done
    "$ar" rcs "$prefix/lib/libplist-2.0.a" "${objs[@]}"
    "$ranlib" "$prefix/lib/libplist-2.0.a"
    rm -rf -- "$prefix/include/plist"
    cp -r "$work/libplist/include/plist" "$prefix/include/"
fi

ux_patches=(
    "$script_dir/patches/0001-uxplay-enforce-pair-verify-finished.patch"
    "$script_dir/patches/0002-uxplay-preauth-hardening.patch"
)
for ux_patch in "${ux_patches[@]}"; do
    [[ -f $ux_patch ]] || die "missing required UxPlay security patch: $ux_patch"
done
# build_host.sh (the regression-test build) applies patches/*.patch: both must build the same code.
[[ "${ux_patches[*]}" == "$(echo "$script_dir"/patches/*.patch)" ]] || die "patches/ and ux_patches differ"
if command -v sha256sum >/dev/null 2>&1; then
    ux_patch_sha=$(cat "${ux_patches[@]}" | sha256sum | awk '{print $1}')
else
    ux_patch_sha=$(cat "${ux_patches[@]}" | shasum -a 256 | awk '{print $1}')
fi
ux_patch_stamp="$prefix/lib/libuxplay_airplay.patch.sha256"

if [[ ! -f $prefix/lib/libuxplay_airplay.a || ! -f $prefix/include/uxplay/raop.h || "$(cat "$ux_patch_stamp" 2>/dev/null || true)" != "$ux_patch_sha" ]]; then
    fetch_pinned "$work/UxPlay" "$UXPLAY_REPO" "$UXPLAY_COMMIT"
    git -C "$work/UxPlay" reset --hard "$UXPLAY_COMMIT" >/dev/null
    git -C "$work/UxPlay" clean -fdx >/dev/null
    for ux_patch in "${ux_patches[@]}"; do
        git -C "$work/UxPlay" apply --check "$ux_patch"
        git -C "$work/UxPlay" apply "$ux_patch"
    done
    rm -rf -- "$work/build-uxplay"
    mkdir -p "$work/build-uxplay" "$prefix/include/uxplay"
    ux_flags=(
        -O2 -fPIC -ffile-prefix-map="$work/UxPlay=/uxplay" -DSTANDALONE -D__STDC_CONSTANT_MACROS -D__STDC_LIMIT_MACROS
        -DTARGET_POSIX -D_LINUX -D_REENTRANT -DNOHOLD -DPLIST_210 -DPLIST_230
        -I"$work/UxPlay/lib" -I"$work/UxPlay/lib/playfair" -I"$work/UxPlay/lib/fairplay_v2"
        -I"$work/UxPlay/lib/llhttp" -I"$work/UxPlay/lib/mdnsd" -I"$prefix/include"
    )
    ux_objs=()
    for dir in lib lib/playfair lib/fairplay_v2 lib/llhttp lib/mdnsd; do
        for f in "$work/UxPlay/$dir"/*.c; do
            [[ -f $f ]] || continue
            obj="$work/build-uxplay/$(printf '%s' "$dir/$(basename "$f")" | tr '/.' '__').o"
            "$cc" "${ux_flags[@]}" -c "$f" -o "$obj"
            ux_objs+=("$obj")
        done
    done
    "$ar" rcs "$prefix/lib/libuxplay_airplay.a" "${ux_objs[@]}"
    "$ranlib" "$prefix/lib/libuxplay_airplay.a"
    cp "$work/UxPlay/lib/"*.h "$prefix/include/uxplay/"
    printf '%s\n' "$ux_patch_sha" > "$ux_patch_stamp"
fi

"$cc" -std=c11 -O2 -fPIE -pie -Wl,-z,max-page-size=16384 -Wall -Wextra -Werror -ffile-prefix-map="$script_dir=/lume-airplay" \
    -I"$script_dir" -I"$prefix/include/uxplay" -I"$prefix/include" \
    "$script_dir/lume_airplay.c" \
    "$script_dir/airplay_trusted_clients.c" \
    "$script_dir/airplay_video_url.c" \
    "$script_dir/airplay_audio.c" \
    "$script_dir/airplay_local_transport.c" \
    "$prefix/lib/libuxplay_airplay.a" \
    "$prefix/lib/libplist-2.0.a" \
    "$prefix/lib/libcrypto.a" \
    -lm -ldl \
    -o "$out"
"$strip_bin" "$out"
echo "build_android_arm64: built $out ($(du -h "$out" | awk '{print $1}'))"
