#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail

usage() {
    echo "Usage: bash hub/scripts/build-targets.sh [--version VER] [output-directory]" >&2
    exit 2
}

out='' version=''
while (( $# )); do
    case $1 in
        --version)
            [[ $# -ge 2 && -z $version && $2 =~ ^[a-zA-Z0-9][a-zA-Z0-9._+-]*$ ]] || usage
            version=$2
            shift 2
            ;;
        -*) usage ;;
        *)
            [[ -z $out && -n $1 ]] || usage
            out=$1
            shift
            ;;
    esac
done

hub=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
out=${out:-"$hub/dist"}
mkdir -p -- "$out"
out=$(cd -- "$out" && pwd)
cd -- "$hub"

flags=(-mod=readonly -trimpath -buildvcs=false)
if [[ -n $version ]]; then
    flags+=(-ldflags "-X main.version=$version")
fi
binaries=()
build() {
    local os=$1 arch=$2 binary="lumehub-$1-$2${3:-}"
    CGO_ENABLED=0 GOOS="$os" GOARCH="$arch" go build "${flags[@]}" -o "$out/$binary" ./cmd/lumehub
    binaries+=("$binary")
    printf 'Built %s\n' "$out/$binary"
}

build darwin amd64
build darwin arm64
build linux amd64
build linux arm64
build windows amd64 .exe

cd -- "$out"
if command -v sha256sum >/dev/null; then
    sums=$(sha256sum -- "${binaries[@]}")
else
    sums=$(shasum -a 256 -- "${binaries[@]}")
fi
printf '%s\n' "$sums" > SHA256SUMS.txt
