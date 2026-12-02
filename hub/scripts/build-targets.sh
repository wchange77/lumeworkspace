#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail

if [[ $# -gt 1 || ${1:-} == -* ]]; then
    echo "Usage: bash hub/scripts/build-targets.sh [output-directory]" >&2
    exit 2
fi

hub=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
out=${1:-"$hub/dist"}
mkdir -p -- "$out"
out=$(cd -- "$out" && pwd)
cd -- "$hub"

build() {
    local os=$1 arch=$2 binary="lumehub-$1-$2${3:-}"
    CGO_ENABLED=0 GOOS="$os" GOARCH="$arch" go build -mod=readonly -trimpath -o "$out/$binary" ./cmd/lumehub
    printf 'Built %s\n' "$out/$binary"
}

build linux arm64
build darwin arm64
build windows amd64 .exe
