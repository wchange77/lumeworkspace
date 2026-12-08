#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Reproducible Android ARM64 PIE build of the separate-process Moonlight adapter (lume-moonlight),
# packaged under jniLibs/arm64-v8a/liblumemoonlight.so as a PIE executable so Android 10+ W^X
# permits execution. Uses the same CMakeLists.txt as the host build, the NDK CMake toolchain,
# and OpenSSL 3.5.10 LTS (libssl + libcrypto, same pinned commit as box/airplay) built from source.
#
# With --third-party DIR (from fetch_moonlight_common_c.sh --out DIR) it links the pinned
# moonlight-common-c and libopus: the live adapter that can stream. Without it the binary can
# pair but not stream, and --manifest reports auth_strength "none".
set -euo pipefail
export LC_ALL=C

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo_root=$(cd -- "$script_dir/../.." && pwd)
ndk=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}
work=${LUME_MOONLIGHT_WORK:-"$script_dir/build-android-arm64"}
out=${LUME_MOONLIGHT_OUT:-}
api=${LUME_MOONLIGHT_ANDROID_API:-28}
third_party=${LUME_MOONLIGHT_THIRD_PARTY:-}

OPENSSL_REPO="https://github.com/openssl/openssl.git"
OPENSSL_COMMIT="938b2b47eb2a7c2d12fd0f23aa14b560249883ca" # openssl-3.5.10 LTS, same as box/airplay

usage() {
    echo 'Usage: build_android_arm64.sh [--ndk DIR] [--work DIR] [--out FILE] [--api LEVEL] [--third-party DIR]'
}

die() {
    echo "build_android_arm64: $*" >&2
    exit 1
}

while (( $# )); do
    case "$1" in
        --ndk|--work|--out|--api|--third-party)
            [[ ${2:-} != -* && -n ${2:-} ]] || die "missing value for $1"
            case "$1" in
                --ndk) ndk="$2" ;;
                --work) work="$2" ;;
                --out) out="$2" ;;
                --api) api="$2" ;;
                --third-party) third_party="$2" ;;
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
ndk=$(cd -- "$ndk" && pwd)
mkdir -p -- "$work"
work=$(cd -- "$work" && pwd)
[[ -n "$out" ]] || out="$work/liblumemoonlight.so"
mkdir -p -- "$(dirname -- "$out")"

live_args=()
if [[ -n "$third_party" ]]; then
    third_party=$(cd -- "$third_party" && pwd)
    [[ -f "$third_party/moonlight-common-c/src/Limelight.h" ]] ||
        die "--third-party $third_party has no moonlight-common-c/ (run fetch_moonlight_common_c.sh --out DIR)"
    [[ -f "$third_party/opus/include/opus_multistream.h" ]] || die "--third-party $third_party has no opus/"
    live_args=(-DLUME_MOONLIGHT_COMMON_C_DIR="$third_party/moonlight-common-c" -DLUME_MOONLIGHT_OPUS_DIR="$third_party/opus")
fi

case "$(uname -s)" in
    Darwin) host_tags=(darwin-x86_64 darwin-arm64); jobs=$(sysctl -n hw.ncpu) ;;
    Linux) host_tags=(linux-x86_64); jobs=$(nproc) ;;
    *) die "unsupported host OS: $(uname -s)" ;;
esac
toolchain=""
for tag in "${host_tags[@]}"; do
    if [[ -d "$ndk/toolchains/llvm/prebuilt/$tag/bin" ]]; then
        toolchain="$ndk/toolchains/llvm/prebuilt/$tag"
        break
    fi
done
[[ -n "$toolchain" ]] || die "Android NDK LLVM prebuilt toolchain not found under $ndk/toolchains/llvm/prebuilt"
cmake_toolchain="$ndk/build/cmake/android.toolchain.cmake"
[[ -f "$cmake_toolchain" ]] || die "NDK CMake toolchain file not found: $cmake_toolchain"
[[ -x "$toolchain/bin/aarch64-linux-android${api}-clang" ]] || die "NDK has no API ${api} aarch64 clang"
readelf_bin="$toolchain/bin/llvm-readelf"
strip_bin="$toolchain/bin/llvm-strip"
command -v cmake >/dev/null 2>&1 || die "cmake is required"
generator=(-G "Unix Makefiles")
command -v ninja >/dev/null 2>&1 && generator=(-G Ninja)

# ---- OpenSSL 3.5.10 (static libssl + libcrypto for arm64, API $api) ----
prefix="$work/sysroot"
stamp="$prefix/lib/openssl.commit"
if [[ ! -f "$prefix/lib/libssl.a" || ! -f "$prefix/lib/libcrypto.a" ||
      "$(cat "$stamp" 2>/dev/null || true)" != "$OPENSSL_COMMIT-api$api" ]]; then
    src="$work/openssl"
    if [[ ! -d "$src/.git" || "$(git -C "$src" rev-parse HEAD 2>/dev/null || true)" != "$OPENSSL_COMMIT" ]]; then
        rm -rf -- "$src"
        git init -q "$src"
        git -C "$src" remote add origin "$OPENSSL_REPO"
        git -C "$src" fetch -q --depth 1 origin "$OPENSSL_COMMIT"
        git -C "$src" checkout -q FETCH_HEAD
    fi
    [[ "$(git -C "$src" rev-parse HEAD)" == "$OPENSSL_COMMIT" ]] || die "expected OpenSSL $OPENSSL_COMMIT"
    git -C "$src" clean -qfdx
    rm -rf -- "$prefix"
    (
        cd "$src"
        export ANDROID_NDK_ROOT="$ndk"
        export PATH="$toolchain/bin:$PATH"
        ./Configure android-arm64 -D__ANDROID_API__="$api" no-shared no-tests no-apps no-docs \
            no-engine no-legacy no-dtls no-comp --prefix="$prefix" --libdir=lib >/dev/null
        make -j"$jobs" build_libs >/dev/null
        make install_dev >/dev/null
    )
    printf '%s' "$OPENSSL_COMMIT-api$api" > "$stamp"
fi

# ---- lume-moonlight via the NDK CMake toolchain ----
build="$work/cmake"
cmake -S "$script_dir" -B "$build" "${generator[@]}" \
    -DCMAKE_TOOLCHAIN_FILE="$cmake_toolchain" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM="android-$api" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_FLAGS="-ffile-prefix-map=$repo_root=/lume" \
    -DCMAKE_EXE_LINKER_FLAGS="-Wl,-z,max-page-size=16384" \
    -DCMAKE_FIND_ROOT_PATH="$prefix" \
    -DOPENSSL_ROOT_DIR="$prefix" \
    -DOPENSSL_USE_STATIC_LIBS=TRUE \
    -DLUME_MOONLIGHT_BUILD_TESTS=OFF \
    ${live_args[@]+"${live_args[@]}"} >/dev/null
cmake --build "$build" --target lume-moonlight -j "$jobs" >/dev/null

cp -- "$build/lume-moonlight" "$out"
"$strip_bin" "$out"

# ---- Check what we built: AArch64 PIE for the Android linker, 16 KiB-aligned, no foreign libs ----
# (readelf output is captured first: with pipefail, grep -q closing the pipe early would fail it)
header=$("$readelf_bin" -h "$out")
segments=$("$readelf_bin" -lW "$out")
dynamic=$("$readelf_bin" -d "$out")
grep -q 'Type:[[:space:]]*DYN' <<<"$header" || die "$out is not a PIE (ELF type is not DYN)"
grep -q 'Machine:[[:space:]]*AArch64' <<<"$header" || die "$out is not AArch64"
grep -q 'interpreter: /system/bin/linker64' <<<"$segments" || die "$out does not use /system/bin/linker64"
grep -q 'FLAGS_1.*PIE' <<<"$dynamic" || die "$out has no DF_1_PIE flag"
aligns=$(awk '$1 == "LOAD" { print $NF }' <<<"$segments" | sort -u | tr '\n' ' ')
[[ "$aligns" == "0x4000 " ]] || die "$out LOAD segments are not all 16 KiB aligned ($aligns)"
needed=$(sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' <<<"$dynamic" | sort | tr '\n' ' ')
for lib in $needed; do
    case "$lib" in
        libc.so|libm.so|libdl.so) ;;
        *) die "$out needs $lib; only libc, libm and libdl are allowed" ;;
    esac
done
kind=$([[ ${#live_args[@]} -gt 0 ]] && echo "live (moonlight-common-c + libopus)" || echo "pair-only (no moonlight-common-c)")
echo "build_android_arm64: built $out ($(du -h "$out" | awk '{print $1}'), $kind, NEEDED: $needed)"
