#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail
export LC_ALL=C

android=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
repo=$(cd -- "$android/../.." && pwd)
ndk=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}
sdk=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}
box_so= rtc_so= hub_bin= airplay_bin= apk= release= emulator=

usage() {
    echo 'Usage: stage_native.sh [--ndk DIR] [--box-so FILE] [--rtc-so FILE] [--lumehub-bin FILE] [--airplay-bin FILE] [--emulator-x86_64] [--apk [--release]]'
    echo '  --apk      build the debug variant, signed with the local debug key (development, emulator)'
    echo '  --release  with --apk: build the non-debuggable release variant and sign it through sign_apk.sh'
    echo '             (release key from LUME_RELEASE_KEYSTORE & co., else a throwaway key; see that script)'
    echo '  --emulator-x86_64  build an isolated x86_64 APK without the ARM64-only AirPlay receiver'
    echo '  LUME_VERSION_NAME=major.minor.patch sets the version the APK and the Hub built here report'
    echo '             (version code is derived); without it both take the default in app/build.gradle.kts.'
}
die() { echo "stage_native: $*" >&2; exit 1; }

while (( $# )); do
    case $1 in
        --ndk|--box-so|--rtc-so|--lumehub-bin|--airplay-bin)
            [[ ${2:-} != -* && -n ${2:-} ]] || die "missing value for $1"
            case $1 in
                --ndk) ndk=$2 ;;
                --box-so) box_so=$2 ;;
                --rtc-so) rtc_so=$2 ;;
                --lumehub-bin) hub_bin=$2 ;;
                --airplay-bin) airplay_bin=$2 ;;
            esac
            shift 2 ;;
        --apk) apk=1; shift ;;
        --release) release=1; shift ;;
        --emulator-x86_64) emulator=1; shift ;;
        --help|-h) usage; exit 0 ;;
        *) usage >&2; die "unknown option $1" ;;
    esac
done
[[ -z $release || -n $apk ]] || die "--release needs --apk"

abi=arm64-v8a rust_target=aarch64-linux-android go_arch=arm64 machine=AArch64 apk_arch=arm64
work="$android/build/native"
app_build="$android/app/build"
gradle_args=()
if [[ -n $emulator ]]; then
    [[ -z $airplay_bin && ${LUME_BUILD_AIRPLAY:-0} != 1 ]] || die "AirPlay is ARM64-only"
    abi=x86_64 rust_target=x86_64-linux-android go_arch=amd64 machine=X86-64 apk_arch=x86_64
    work="$work/emulator-x86_64"
    app_build="$work/app"
    gradle_args+=(--init-script "$android/scripts/emulator-x86_64.init.gradle")
fi
apk_base="$android/build/lumebox-android-$apk_arch"
hub_ver=${LUME_VERSION_NAME:-}
if [[ -z $hub_ver ]]; then
    hub_ver=$(awk -F'"' '/^[[:space:]]*versionName[[:space:]]*=/ && NF >= 3 { print $2; exit }' "$android/app/build.gradle.kts")
fi
[[ $hub_ver =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] ||
    die "cannot tell which version the Hub should report (got '$hub_ver'): set LUME_VERSION_NAME=major.minor.patch"

ndk=${ndk:-${sdk:?set ANDROID_HOME or pass --ndk}/ndk/26.3.11579264}
ndk=$(realpath -- "$ndk")
host=linux-x86_64
llvm="$ndk/toolchains/llvm/prebuilt/$host/bin"
cc="$llvm/${rust_target}28-clang"
glslc="$ndk/shader-tools/$host/glslc"
[[ -x $cc && -x $glslc ]] || die "Linux x86-64 NDK with API 28 clang and glslc required"
export ANDROID_NDK_HOME="$ndk"

out="$app_build/generated/lumeNative/jniLibs/$abi"
mkdir -p -- "$work/tmp" "$out"
export TMPDIR="$work/tmp"
export CARGO_TARGET_DIR=${CARGO_TARGET_DIR:-"$work/cargo-target"}
CARGO_TARGET_DIR=$(realpath -m -- "$CARGO_TARGET_DIR")

if [[ -n $apk ]]; then
    gradle=${GRADLE:-gradle}
    version=$("$gradle" -Djava.io.tmpdir="$TMPDIR" --version | awk '$1 == "Gradle" {print $2}') ||
        die "could not run Gradle"
    if [[ ! $version =~ ^8\.([0-9]+)(\.[0-9]+)?$ ]] || (( 10#${BASH_REMATCH[1]} < 7 )); then
        die "the APK build requires Gradle 8.7 or later in the 8.x series"
    fi
    if [[ -z ${ANDROID_USER_HOME:-} ]]; then
        export ANDROID_PREFS_ROOT=${ANDROID_PREFS_ROOT:-"$android/build/android-user"}
        mkdir -p -- "$ANDROID_PREFS_ROOT"
        export ANDROID_USER_HOME="${ANDROID_PREFS_ROOT%/}/.android"
    fi
fi

if [[ -z $box_so ]]; then
    cargo_home=${CARGO_HOME:-"$HOME/.cargo"}
    cargo_target=${rust_target^^}
    cargo_target=${cargo_target//-/_}
    cargo_flags="CARGO_TARGET_${cargo_target}_RUSTFLAGS"
    env -u RUSTFLAGS \
        "CARGO_TARGET_${cargo_target}_LINKER=$cc" \
        "$cargo_flags=${RUSTFLAGS:-} ${!cargo_flags:-} --remap-path-prefix=$repo=. --remap-path-prefix=$cargo_home=/cargo -C link-arg=-Wl,-z,max-page-size=16384" \
        cargo build --locked --manifest-path "$repo/box/Cargo.toml" -p lume-box --release \
            --target "$rust_target" --features native-vulkan
    box_so="$CARGO_TARGET_DIR/$rust_target/release/liblume_box.so"
fi
if [[ -z $rtc_so ]]; then
    cmake -S "$repo/rtc" -B "$work/rtc" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" -DCMAKE_BUILD_TYPE=Release \
        -DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-28 -DLUME_RTC_BUILD_TESTS=OFF
    cmake --build "$work/rtc" --target lume_rtc_android
    rtc_so="$work/rtc/liblume_rtc.so"
fi
if [[ -z $hub_bin ]]; then
    # Keep the version symbol so the packaged executable can be verified without running it.
    hub_ldflags="-w -buildid= -extldflags=-Wl,-z,max-page-size=16384 -X main.version=$hub_ver"
    (cd -- "$repo/hub" && GOCACHE="$work/go-cache" GOTMPDIR="$TMPDIR" GOOS=android GOARCH="$go_arch" \
        CGO_ENABLED=1 CC="$cc" go build -mod=readonly -trimpath -buildmode=pie \
        -ldflags="$hub_ldflags" -o "$work/lumehub" ./cmd/lumehub)
    hub_bin="$work/lumehub"
fi
if [[ -z $airplay_bin && ${LUME_BUILD_AIRPLAY:-0} == 1 ]]; then
    bash "$repo/box/airplay/build_android_arm64.sh" \
        --ndk "$ndk" \
        --work "${LUME_AIRPLAY_WORK:-$work/airplay}" \
        --out "$work/liblumeairplay.so"
    airplay_bin="$work/liblumeairplay.so"
fi
scrcpy_bin="$work/scrcpy/liblumescrcpy.so"
bash "$repo/box/scrcpy/build_android_arm64.sh" --ndk "$ndk" --target "$rust_target" --work "$work/scrcpy" --out "$scrcpy_bin"
for input in "$box_so" "$rtc_so" "$hub_bin" "$scrcpy_bin" ${airplay_bin:+"$airplay_bin"}; do
    [[ -f $input ]] || die "missing native input"
    header=$("$llvm/llvm-readelf" -h "$input")
    [[ $header == *ELF64* && $header == *"$machine"* && $header == *DYN* ]] || die "expected an Android $abi ELF"
done
python3 "$repo/tools/verify_hub_version.py" --elf "$hub_bin" --abi "$abi" --version "$hub_ver"
for pie_bin in "$hub_bin" "$scrcpy_bin" ${airplay_bin:+"$airplay_bin"}; do
    segments=$("$llvm/llvm-readelf" -l "$pie_bin")
    [[ $segments == *'[Requesting program interpreter: /system/bin/linker64]'* ]] ||
        die "$(basename -- "$pie_bin") must be an Android PIE executable"
done

exports() {
    "$llvm/llvm-readelf" --dyn-syms --wide "$1" |
        awk '$1 ~ /^[0-9]+:$/ && ($5 == "GLOBAL" || $5 == "WEAK") && ($6 == "DEFAULT" || $6 == "PROTECTED") && $7 != "UND" {sub(/@.*/, "", $8); print $8}' |
        sort -u
}
{
    sed -nE 's/^[[:space:]]*int32_t (lume_box_[a-z_]+)\(.*/\1/p' "$repo/box/include/lume_box_android.h"
    sed -nE 's/^[[:space:]]*int32_t (lume_hud_[a-z_]+)\(.*/\1/p' "$repo/box/include/lume_hud_android.h"
} | sort -u > "$work/box-header.exports"
exports "$box_so" > "$work/box.exports"
diff -u "$work/box-header.exports" "$work/box.exports" || die "Box ABI exports differ from the public header"

shaders="$repo/box/crates/render/shaders"
names=(tile.vert tile.frag warp.vert warp.frag preview.frag video.frag)
for shader in "${names[@]}"; do
    source="$shaders/$shader"
    [[ -f $source ]] || source="$android/jni/$shader"
    "$glslc" --target-env=vulkan1.1 -O "$source" -o "$work/$shader.spv"
done
python3 - "$work" "${names[@]}" <<'PY'
import pathlib
import struct
import sys

work = pathlib.Path(sys.argv[1])
with (work / "box_shaders.h").open("w", encoding="ascii") as output:
    arrays = []
    for shader in sys.argv[2:]:
        code = (work / f"{shader}.spv").read_bytes()
        name = shader.replace(".", "_")
        arrays.append(name)
        output.write(f"static const uint32_t {name}[] = {{\n")
        for offset in range(0, len(code), 32):
            words = struct.iter_unpack("<I", code[offset:offset + 32])
            output.write("    " + ", ".join(f"0x{word:08x}" for (word,) in words) + ",\n")
        output.write("};\n")
    output.write("static const struct { const uint32_t* words; size_t bytes; } box_shaders[] = {\n")
    for name in arrays:
        output.write(f"    {{ {name}, sizeof {name} }},\n")
    output.write("};\n")
PY

# Link by the APK's fixed filename, including when a supplied Box ELF has no SONAME.
if [[ ! $box_so -ef "$work/liblume_box.so" ]]; then
    install -m 0644 -- "$box_so" "$work/liblume_box.so"
fi
if [[ ! $rtc_so -ef "$out/liblume_rtc.so" ]]; then
    install -m 0644 -- "$rtc_so" "$out/liblume_rtc.so"
fi
# box/audio (AAudio output and the AirPlay audio socket) is linked statically into the JNI library.
bash "$repo/box/audio/build_android_arm64.sh" --ndk "$ndk" --target "$rust_target" --work "$work/audio"
"$cc" -std=c11 -O2 -fPIC -shared -Wall -Wextra -Werror -Wpedantic -fvisibility=hidden \
    -ffile-prefix-map="$repo"=. -I"$work" -I"$repo/box/include" -I"$repo/rtc/include" -I"$repo/box/audio/include" \
    "$android/jni/lume_box_jni.c" "$android/jni/vulkan_window.c" "$android/jni/vulkan_scene.c" \
    "$android/jni/box_audio_jni.c" -L"$work/audio" -llumeaudio \
    -L"$work" -llume_box -L"$out" -llume_rtc -landroid -lvulkan -laaudio -lm \
    -Wl,--no-undefined -Wl,-z,max-page-size=16384 \
    -Wl,-soname,liblume_box_jni.so \
    -Wl,--version-script="$android/jni/liblume_box_jni.map" -o "$work/liblume_box_jni.so"
java="$android/java/org/lumeworkspace/box/LumeBox.java"
hud_kt="$android/app/src/main/java/org/lumeworkspace/box/RustHudBridge.kt"
audio_kt="$android/app/src/main/java/org/lumeworkspace/box/BoxAudio.kt"
{
    sed -nE 's/.*private static native [a-z]+ (native[A-Za-z]+)\(.*/Java_org_lumeworkspace_box_LumeBox_\1/p' "$java"
    sed -nE 's/.*external fun (nativeHud[A-Za-z]+)\(.*/Java_org_lumeworkspace_box_RustHudBridge_\1/p' "$hud_kt"
    sed -nE 's/.*external fun (nativeAudio[A-Za-z]+)\(.*/Java_org_lumeworkspace_box_BoxAudio_\1/p' "$audio_kt"
} | sort -u > "$work/jni-java.exports"
exports "$work/liblume_box_jni.so" > "$work/jni.exports"
diff -u "$work/jni-java.exports" "$work/jni.exports" || die "JNI exports differ from LumeBox.java / RustHudBridge.kt / BoxAudio.kt"

install -m 0644 -- "$work/liblume_box.so" "$work/liblume_box_jni.so" "$out/"
if [[ ! $hub_bin -ef "$out/liblumehub.so" ]]; then
    install -m 0755 -- "$hub_bin" "$out/liblumehub.so"
fi
install -m 0755 -- "$scrcpy_bin" "$out/liblumescrcpy.so"
if [[ -n $airplay_bin ]]; then
    if [[ ! $airplay_bin -ef "$out/liblumeairplay.so" ]]; then
        install -m 0755 -- "$airplay_bin" "$out/liblumeairplay.so"
    fi
else
    rm -f -- "$out/liblumeairplay.so"
fi
python3 "$android/scripts/verify_16kb_alignment.py" --dir "$out"
echo "Staged Android $abi native files."

if [[ -n $apk ]]; then
    [[ -z ${LUME_VERSION_NAME:-} ]] || gradle_args+=("-PlumeVersionName=$LUME_VERSION_NAME")
    if [[ -n $release ]]; then
        gradle_task=:app:assembleRelease
        raw_apk="$app_build/outputs/apk/release/app-release-unsigned.apk"
    else
        gradle_task=:app:assembleDebug
        raw_apk="$app_build/outputs/apk/debug/app-debug.apk"
    fi
    "$gradle" --no-daemon --project-cache-dir "$android/build/gradle-cache" \
        -Djava.io.tmpdir="$TMPDIR" -Pkotlin.compiler.execution.strategy=in-process \
        ${gradle_args[@]+"${gradle_args[@]}"} -p "$android" "$gradle_task"
    final_apk="$apk_base.apk"
    aligned_apk="$work/lumebox-aligned-unsigned.apk"
    # Keep android:extractNativeLibs=true for the bundled PIE executables
    # (liblumehub.so / liblumescrcpy.so / liblumeairplay.so) while storing
    # every .so uncompressed on a 16 KB ZIP boundary for Android 15/16.
    python3 "$android/scripts/verify_16kb_alignment.py" --realign-apk "$raw_apk" "$aligned_apk"
    python3 "$repo/tools/verify_hub_version.py" --apk "$aligned_apk" --abi "$abi" --version "$hub_ver"
    sdk_root=${sdk:-$(dirname -- "$(dirname -- "$ndk")")}
    if [[ -n $release ]]; then
        # The aligned, unsigned package stays next to the signed one, so a release can be
        # signed in a separate job that alone holds the release key (the release workflow
        # does this; here the key is used if the environment has it, else a throwaway one).
        install -m 0644 -- "$aligned_apk" "$apk_base-unsigned.apk"
        bash "$android/scripts/sign_apk.sh" --in "$aligned_apk" --out "$final_apk" --min-sdk 28 --sdk "$sdk_root"
    else
        apksigner=$(find "$sdk_root/build-tools" -maxdepth 2 -name apksigner -type f 2>/dev/null | sort -V | tail -n1 || true)
        [[ -n $apksigner ]] || apksigner=$(command -v apksigner || true)
        [[ -n $apksigner && -x $apksigner ]] || die "apksigner not found under $sdk_root/build-tools or PATH"
        debug_ks="${ANDROID_USER_HOME:-}/debug.keystore"
        if [[ ! -f $debug_ks && -n ${ANDROID_PREFS_ROOT:-} ]]; then
            debug_ks="${ANDROID_PREFS_ROOT%/}/.android/debug.keystore"
        fi
        [[ -f $debug_ks ]] || debug_ks="$HOME/.android/debug.keystore"
        [[ -f $debug_ks ]] || die "debug.keystore not found at $debug_ks"
        "$apksigner" sign \
            --min-sdk-version 28 \
            --v4-signing-enabled false \
            --ks "$debug_ks" \
            --ks-key-alias androiddebugkey \
            --ks-pass pass:android \
            --key-pass pass:android \
            --out "$final_apk" \
            "$aligned_apk"
        chmod 0644 -- "$final_apk"
        "$apksigner" verify --min-sdk-version 28 "$final_apk"
    fi
    ANDROID_HOME="${ANDROID_HOME:-$sdk_root}" python3 "$android/scripts/verify_16kb_alignment.py" --apk "$final_apk"
    echo "Built $final_apk"
fi
