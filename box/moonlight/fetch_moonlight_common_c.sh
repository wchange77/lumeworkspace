#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Fetch and strictly SHA-256-verify the pinned upstream moonlight-common-c source archive.
set -euo pipefail
export LC_ALL=C

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
pin_file="$script_dir/MOONLIGHT_COMMON_C_PIN.txt"
out_dir="$script_dir/third_party/moonlight-common-c"
dry_run=0

usage() {
    cat <<'EOF'
Usage: fetch_moonlight_common_c.sh [--out DIR] [--pin FILE] [--dry-run]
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

[[ "$commit" =~ ^[0-9a-f]{40}$ ]] || die "invalid commit SHA '$commit' in $pin_file"
[[ "$asset" =~ ^[A-Za-z0-9._-]+$ && "$asset" != "." && "$asset" != ".." ]] || die "unsafe asset filename '$asset' in $pin_file"
[[ "$expected_sha" =~ ^[0-9a-f]{64}$ ]] || die "invalid SHA-256 checksum in $pin_file"
[[ "$url" =~ ^https://github\.com/moonlight-stream/moonlight-common-c/archive/[0-9a-f]{40}\.tar\.gz$ ]] || die "unexpected URL in $pin_file"

expected_prefix="moonlight-common-c-${commit}"

if (( dry_run )); then
    printf 'project=moonlight-stream/moonlight-common-c\ncommit=%s\nlicense=%s\nasset=%s\nurl=%s\nsha256=%s\nout=%s\n' \
        "$commit" "$license_id" "$asset" "$url" "$expected_sha" "$out_dir"
    exit 0
fi

command -v curl >/dev/null 2>&1 || die "curl is required"
command -v tar >/dev/null 2>&1 || die "tar is required"

sha_tool=""
if command -v sha256sum >/dev/null 2>&1; then
    sha_tool="sha256sum"
elif command -v shasum >/dev/null 2>&1; then
    sha_tool="shasum"
else
    die "sha256sum or shasum is required"
fi

work_dir=$(mktemp -d)
cleanup() {
    rm -rf -- "$work_dir"
}
trap cleanup EXIT

tarball="$work_dir/$asset"
echo "fetch_moonlight_common_c: downloading moonlight-common-c@${commit:0:12}..."
curl -fsSL --proto '=https' --tlsv1.2 -o "$tarball" "$url"

if [[ "$sha_tool" == "sha256sum" ]]; then
    actual_sha=$(sha256sum "$tarball" | awk '{print $1}')
else
    actual_sha=$(shasum -a 256 "$tarball" | awk '{print $1}')
fi

if [[ "$actual_sha" != "$expected_sha" ]]; then
    rm -f -- "$tarball"
    die "SHA-256 mismatch for $asset (expected $expected_sha, got $actual_sha)"
fi

# Validate archive entries before extraction: reject absolute paths, path traversal,
# symlinks/hardlinks/devices, and any entry outside the expected commit root prefix.
while IFS= read -r line; do
    [[ -n "$line" ]] || continue
    mode=${line%% *}
    path=${line##* }
    case "$mode" in
        -*|d*) ;;
        *) die "refusing non-regular/non-dir tar entry (mode=$mode, path=$path)" ;;
    esac
    case "$path" in
        /*|*../*|*/..|..|"")
            die "refusing unsafe archive path '$path'"
            ;;
        "${expected_prefix}"|"${expected_prefix}/"*)
            ;;
        *)
            die "refusing unexpected root archive path '$path' (expected ${expected_prefix}/...)"
            ;;
    esac
done < <(tar -tvzf "$tarball")

extract_dir="$work_dir/extract"
mkdir -p -- "$extract_dir"
tar -xzf "$tarball" -C "$extract_dir"

src_root="$extract_dir/$expected_prefix"
[[ -d "$src_root" && -f "$src_root/src/Limelight.h" ]] || die "extracted archive missing src/Limelight.h"

parent_dir=$(dirname -- "$out_dir")
mkdir -p -- "$parent_dir"
if [[ -e "$out_dir" ]]; then
    rm -rf -- "$out_dir"
fi
mv -- "$src_root" "$out_dir"

echo "fetch_moonlight_common_c: verified SHA-256 and unpacked $out_dir (commit ${commit:0:12})"
