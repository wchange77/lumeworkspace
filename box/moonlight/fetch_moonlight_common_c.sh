#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Fetch and strictly SHA-256-verify the pinned upstream sources of the live box/moonlight build:
# moonlight-common-c with its enet and nanors submodules, and libopus.
set -euo pipefail
export LC_ALL=C

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
pin_file="$script_dir/MOONLIGHT_COMMON_C_PIN.txt"
out_dir="$script_dir/third_party"
dry_run=0

usage() {
    cat <<'EOF'
Usage: fetch_moonlight_common_c.sh [--out DIR] [--pin FILE] [--dry-run]
  Writes DIR/moonlight-common-c (enet/ and nanors/ filled in) and DIR/opus,
  replacing only those two directories. Default DIR: box/moonlight/third_party.
EOF
}

die() {
    echo "fetch_moonlight_common_c: $*" >&2
    exit 1
}

while (( $# )); do
    case "$1" in
        --out|--pin)
            [[ ${2:-} != -* && -n ${2:-} ]] || die "missing value for $1"
            case "$1" in
                --out) out_dir="$2" ;;
                --pin) pin_file="$2" ;;
            esac
            shift 2
            ;;
        --dry-run)
            dry_run=1
            shift
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        *)
            usage >&2
            die "unknown option: $1"
            ;;
    esac
done

[[ -n "$out_dir" ]] || die "unsafe empty --out path"
norm_out="$out_dir"
while [[ "$norm_out" != "/" && "$norm_out" == */ ]]; do
    norm_out="${norm_out%/}"
done
case "$norm_out" in
    ""|"/"|"."|".."|*/..|../*|*/../*)
        die "refusing unsafe --out path '$out_dir'"
        ;;
esac
out_dir="$norm_out"

[[ -f "$pin_file" ]] || die "pin file not found: $pin_file"

# Parse KEY=VALUE safely without executing arbitrary shell code.
read_pin_value() {
    local key="$1"
    local val
    val=$(awk -F= -v k="$key" '
        /^[[:space:]]*#/ || /^[[:space:]]*$/ { next }
        $1 == k {
            sub(/^[^=]*=/, "", $0)
            gsub(/^"|"$/, "", $0)
            print $0
            found=1
            exit
        }
        END { if (!found) exit 1 }
    ' "$pin_file") || die "missing key $key in $pin_file"
    printf '%s' "$val"
}

commit=$(read_pin_value "MOONLIGHT_COMMON_C_COMMIT")
asset=$(read_pin_value "MOONLIGHT_COMMON_C_ASSET")
url=$(read_pin_value "MOONLIGHT_COMMON_C_URL")
expected_sha=$(read_pin_value "MOONLIGHT_COMMON_C_SHA256")
license_id=$(read_pin_value "UPSTREAM_LICENSE")
enet_commit=$(read_pin_value "ENET_COMMIT")
enet_url=$(read_pin_value "ENET_URL")
enet_sha=$(read_pin_value "ENET_SHA256")
nanors_commit=$(read_pin_value "NANORS_COMMIT")
nanors_url=$(read_pin_value "NANORS_URL")
nanors_sha=$(read_pin_value "NANORS_SHA256")
opus_version=$(read_pin_value "OPUS_VERSION")
opus_url=$(read_pin_value "OPUS_URL")
opus_sha=$(read_pin_value "OPUS_SHA256")

for c in "$commit" "$enet_commit" "$nanors_commit"; do
    [[ "$c" =~ ^[0-9a-f]{40}$ ]] || die "invalid commit SHA '$c' in $pin_file"
done
for s in "$expected_sha" "$enet_sha" "$nanors_sha" "$opus_sha"; do
    [[ "$s" =~ ^[0-9a-f]{64}$ ]] || die "invalid SHA-256 checksum '$s' in $pin_file"
done
[[ "$opus_version" =~ ^[0-9]+\.[0-9]+(\.[0-9]+)?$ ]] || die "invalid OPUS_VERSION '$opus_version'"

expected_prefix="moonlight-common-c-${commit}"
expected_asset="${expected_prefix}.tar.gz"
expected_url="https://github.com/moonlight-stream/moonlight-common-c/archive/${commit}.tar.gz"
[[ "$asset" == "$expected_asset" ]] || die "asset '$asset' does not match commit '$commit' (expected '$expected_asset')"
[[ "$url" == "$expected_url" ]] || die "url '$url' does not match commit '$commit' (expected '$expected_url')"
[[ "$enet_url" == "https://github.com/cgutman/enet/archive/${enet_commit}.tar.gz" ]] ||
    die "ENET_URL does not match ENET_COMMIT"
[[ "$nanors_url" == "https://github.com/sleepybishop/nanors/archive/${nanors_commit}.tar.gz" ]] ||
    die "NANORS_URL does not match NANORS_COMMIT"
[[ "$opus_url" == "https://github.com/xiph/opus/releases/download/v${opus_version}/opus-${opus_version}.tar.gz" ]] ||
    die "OPUS_URL does not match OPUS_VERSION"

if (( dry_run )); then
    printf 'project=moonlight-stream/moonlight-common-c\ncommit=%s\nlicense=%s\nasset=%s\nurl=%s\nsha256=%s\n' \
        "$commit" "$license_id" "$asset" "$url" "$expected_sha"
    printf 'enet=%s sha256=%s\nnanors=%s sha256=%s\nopus=%s sha256=%s\nout=%s\n' \
        "$enet_commit" "$enet_sha" "$nanors_commit" "$nanors_sha" "$opus_version" "$opus_sha" "$out_dir"
    exit 0
fi

command -v curl >/dev/null 2>&1 || die "curl is required"
command -v tar >/dev/null 2>&1 || die "tar is required"
command -v python3 >/dev/null 2>&1 || die "python3 is required for safe tar archive validation"

sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    else
        die "sha256sum or shasum is required"
    fi
}

work_dir=$(mktemp -d)
cleanup() {
    rm -rf -- "$work_dir"
}
trap cleanup EXIT

# fetch_verified URL SHA256 ROOT_PREFIX -> prints the extracted root directory.
# Downloads over HTTPS, checks the SHA-256, then checks every tar member before extracting
# (no absolute paths, '..', symlinks, hardlinks, FIFOs or device nodes; one expected root).
fetch_verified() {
    local url=$1 sha=$2 prefix=$3
    local tarball="$work_dir/$prefix.tar.gz"
    echo "fetch_moonlight_common_c: downloading $url" >&2
    curl -fsSL --proto '=https' --tlsv1.2 -o "$tarball" "$url"
    local actual
    actual=$(sha256_of "$tarball")
    if [[ "$actual" != "$sha" ]]; then
        rm -f -- "$tarball"
        die "SHA-256 mismatch for $url (expected $sha, got $actual)"
    fi
    python3 - "$tarball" "$prefix" <<'PY'
import sys
import tarfile

tarball, expected_prefix = sys.argv[1], sys.argv[2]
with tarfile.open(tarball, "r:gz") as tf:
    members = tf.getmembers()
    if not members:
        raise SystemExit("fetch_moonlight_common_c: empty archive")
    for m in members:
        name = m.name
        if not name or name.startswith("/") or "\\" in name:
            raise SystemExit(f"fetch_moonlight_common_c: unsafe archive path {name!r}")
        parts = name.split("/")
        if ".." in parts:
            raise SystemExit(f"fetch_moonlight_common_c: path traversal in {name!r}")
        if name != expected_prefix and not name.startswith(expected_prefix + "/"):
            raise SystemExit(
                f"fetch_moonlight_common_c: unexpected root entry {name!r} (expected {expected_prefix}/...)"
            )
        if not (m.isfile() or m.isdir()):
            raise SystemExit(
                f"fetch_moonlight_common_c: refusing non-regular/non-dir tar member {name!r} (type={m.type!r})"
            )
PY
    local extract="$work_dir/x-$prefix"
    mkdir -p -- "$extract"
    tar -xzf "$tarball" -C "$extract"
    [[ -d "$extract/$prefix" ]] || die "archive $url did not unpack to $prefix/"
    printf '%s' "$extract/$prefix"
}

mcc_root=$(fetch_verified "$url" "$expected_sha" "$expected_prefix")
[[ -f "$mcc_root/src/Limelight.h" && -f "$mcc_root/CMakeLists.txt" ]] || die "moonlight-common-c archive missing src/Limelight.h"
enet_root=$(fetch_verified "$enet_url" "$enet_sha" "enet-$enet_commit")
[[ -f "$enet_root/CMakeLists.txt" && -f "$enet_root/include/enet/enet.h" ]] || die "enet archive missing CMakeLists.txt"
nanors_root=$(fetch_verified "$nanors_url" "$nanors_sha" "nanors-$nanors_commit")
[[ -f "$nanors_root/rs.c" && -f "$nanors_root/deps/obl/oblas_lite.c" ]] || die "nanors archive missing rs.c"
opus_root=$(fetch_verified "$opus_url" "$opus_sha" "opus-$opus_version")
[[ -f "$opus_root/CMakeLists.txt" && -f "$opus_root/include/opus_multistream.h" ]] || die "opus archive missing CMakeLists.txt"

# Fill the empty submodule directories of the moonlight-common-c archive.
for sub in enet nanors; do
    [[ -d "$mcc_root/$sub" ]] || die "moonlight-common-c archive has no $sub/ submodule directory"
    [[ -z "$(ls -A -- "$mcc_root/$sub")" ]] || die "moonlight-common-c $sub/ is not empty"
    rmdir -- "$mcc_root/$sub"
done
mv -- "$enet_root" "$mcc_root/enet"
mv -- "$nanors_root" "$mcc_root/nanors"

mkdir -p -- "$out_dir"
for name in moonlight-common-c opus; do
    if [[ -e "$out_dir/$name" || -L "$out_dir/$name" ]]; then
        rm -rf -- "${out_dir:?}/$name"
    fi
done
mv -- "$mcc_root" "$out_dir/moonlight-common-c"
mv -- "$opus_root" "$out_dir/opus"

echo "fetch_moonlight_common_c: verified SHA-256 of 4 archives; unpacked $out_dir/moonlight-common-c (commit ${commit:0:12}, enet ${enet_commit:0:12}, nanors ${nanors_commit:0:12}) and $out_dir/opus ($opus_version)"
