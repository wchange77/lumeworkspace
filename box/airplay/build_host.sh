#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Linux host build of the AirPlay receiver and its pre-auth regression test: the same pinned UxPlay + patches +
# libplist as build_android_arm64.sh (pins are read from that script), system libcrypto, ASan/UBSan.
set -euo pipefail
export LC_ALL=C

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
work=${LUME_AIRPLAY_HOST_WORK:-"$script_dir/build-host"}
cc=${CC:-cc}

die() { echo "build_host: $*" >&2; exit 1; }

while (( $# )); do
    case $1 in
        --work)
            [[ ${2:-} != -* && -n ${2:-} ]] || die "missing value for $1"
            work=$2
            shift 2 ;;
        --help|-h) echo 'Usage: build_host.sh [--work DIR]'; exit 0 ;;
        *) die "unknown option $1" ;;
    esac
done

pin() {
    local value
    value=$(sed -n "s/^$1=\"\\([^\"]*\\)\".*/\\1/p" "$script_dir/build_android_arm64.sh")
    [[ -n $value ]] || die "pin $1 not found in build_android_arm64.sh"
    printf '%s' "$value"
}
UXPLAY_REPO=$(pin UXPLAY_REPO)
UXPLAY_COMMIT=$(pin UXPLAY_COMMIT)
LIBPLIST_REPO=$(pin LIBPLIST_REPO)
LIBPLIST_COMMIT=$(pin LIBPLIST_COMMIT)

mkdir -p -- "$work"
work=$(cd -- "$work" && pwd)

fetch_pinned() {
    local dir=$1 repo=$2 ref=$3
    if [[ -d $dir/.git ]] && [[ "$(git -C "$dir" rev-parse HEAD 2>/dev/null || true)" == "$ref" ]]; then
        return 0
    fi
    rm -rf -- "$dir"
    git init -q "$dir"
    git -C "$dir" remote add origin "$repo"
    git -C "$dir" fetch -q --depth 1 origin "$ref"
    git -C "$dir" checkout -q FETCH_HEAD
    [[ "$(git -C "$dir" rev-parse HEAD)" == "$ref" ]] || die "expected $ref in $dir"
}

san=(-g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer)

if [[ ! -f $work/libplist-2.0.a ]]; then
    fetch_pinned "$work/libplist" "$LIBPLIST_REPO" "$LIBPLIST_COMMIT"
    mkdir -p "$work/build-plist"
    objs=()
    for f in "$work/libplist"/src/*.c "$work/libplist/libcnary/node.c" "$work/libplist/libcnary/node_list.c"; do
        base=$(basename "$f")
        [[ $base == main.c || $base == plistutil.c || $base == test* ]] && continue
        obj="$work/build-plist/${base%.c}.o"
        "$cc" "${san[@]}" -DPACKAGE_VERSION=\"2.6.0\" \
            -DHAVE_STRNDUP=1 -DHAVE_STRDUP=1 -DHAVE_ASPRINTF=1 -DHAVE_VASPRINTF=1 -DHAVE_ENDIAN_H=1 \
            -I"$work/libplist/include" -I"$work/libplist/src" -I"$work/libplist/libcnary/include" \
            -c "$f" -o "$obj"
        objs+=("$obj")
    done
    ar rcs "$work/libplist-2.0.a" "${objs[@]}"
fi

patch_sha=$(cat "$script_dir"/patches/*.patch | sha256sum | awk '{print $1}')
if [[ ! -f $work/libuxplay_airplay.a || "$(cat "$work/uxplay.patch.sha256" 2>/dev/null || true)" != "$patch_sha" ]]; then
    fetch_pinned "$work/UxPlay" "$UXPLAY_REPO" "$UXPLAY_COMMIT"
    git -C "$work/UxPlay" reset -q --hard "$UXPLAY_COMMIT"
    git -C "$work/UxPlay" clean -qfdx
    for p in "$script_dir"/patches/*.patch; do
        git -C "$work/UxPlay" apply --check "$p"
        git -C "$work/UxPlay" apply "$p"
    done
    rm -rf -- "$work/build-uxplay"
    mkdir -p "$work/build-uxplay"
    ux_flags=(
        "${san[@]}" -DSTANDALONE -D__STDC_CONSTANT_MACROS -D__STDC_LIMIT_MACROS
        -DTARGET_POSIX -D_LINUX -D_REENTRANT -DNOHOLD -DPLIST_210 -DPLIST_230
        -I"$work/UxPlay/lib" -I"$work/UxPlay/lib/playfair" -I"$work/UxPlay/lib/fairplay_v2"
        -I"$work/UxPlay/lib/llhttp" -I"$work/UxPlay/lib/mdnsd" -I"$work/libplist/include"
    )
    ux_objs=()
    for dir in lib lib/playfair lib/fairplay_v2 lib/llhttp lib/mdnsd; do
        for f in "$work/UxPlay/$dir"/*.c; do
            obj="$work/build-uxplay/$(printf '%s' "$dir/$(basename "$f")" | tr '/.' '__').o"
            "$cc" "${ux_flags[@]}" -c "$f" -o "$obj"
            ux_objs+=("$obj")
        done
    done
    ar rcs "$work/libuxplay_airplay.a" "${ux_objs[@]}"
    printf '%s\n' "$patch_sha" > "$work/uxplay.patch.sha256"
fi

inc=(-I"$script_dir" -I"$work/UxPlay/lib" -I"$work/libplist/include")
libs=("$work/libuxplay_airplay.a" "$work/libplist-2.0.a" -lcrypto -lpthread -lm -ldl)

"$cc" -std=c11 "${san[@]}" -Wall -Wextra -Werror "${inc[@]}" \
    "$script_dir/lume_airplay.c" \
    "$script_dir/airplay_trusted_clients.c" \
    "$script_dir/airplay_video_url.c" \
    "$script_dir/airplay_audio.c" \
    "$script_dir/airplay_local_transport.c" \
    "${libs[@]}" -o "$work/lume_airplay"

"$cc" -std=c11 "${san[@]}" -Wall -Wextra -Werror "${inc[@]}" \
    "$script_dir/test_airplay_preauth.c" \
    "${libs[@]}" -o "$work/test_airplay_preauth"

echo "build_host: built $work/lume_airplay and $work/test_airplay_preauth"
