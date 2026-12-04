#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Fetch and strictly SHA-256-verify the pinned MediaMTX binary from MEDIAMTX_PIN.txt.
set -euo pipefail
export LC_ALL=C

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
pin_file="$script_dir/MEDIAMTX_PIN.txt"
arch=""
out_dir="$script_dir/bin"
dry_run=0

usage() {
    cat <<'EOF'
Usage: fetch_mediamtx.sh [--arch amd64|arm64] [--out DIR] [--pin FILE] [--dry-run]
EOF
}

die() {
    echo "fetch_mediamtx: $*" >&2
    exit 1
}

while (( $# )); do
    case "$1" in
        --arch|--out|--pin)
            [[ ${2:-} != -* && -n ${2:-} ]] || die "missing value for $1"
            case "$1" in
                --arch) arch="$2" ;;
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

if [[ -z "$arch" ]]; then
    case "$(uname -m)" in
        x86_64|amd64) arch="amd64" ;;
        aarch64|arm64) arch="arm64" ;;
        *) die "unsupported host architecture '$(uname -m)'; specify --arch amd64|arm64" ;;
    esac
fi

case "$arch" in
    amd64)
        asset=$(read_pin_value "MEDIAMTX_LINUX_AMD64_ASSET")
        url=$(read_pin_value "MEDIAMTX_LINUX_AMD64_URL")
        expected_sha=$(read_pin_value "MEDIAMTX_LINUX_AMD64_SHA256")
        ;;
    arm64)
        asset=$(read_pin_value "MEDIAMTX_LINUX_ARM64_ASSET")
        url=$(read_pin_value "MEDIAMTX_LINUX_ARM64_URL")
        expected_sha=$(read_pin_value "MEDIAMTX_LINUX_ARM64_SHA256")
        ;;
    *)
        die "unsupported --arch '$arch' (expected amd64 or arm64)"
        ;;
esac

version=$(read_pin_value "MEDIAMTX_VERSION")
[[ "$asset" =~ ^[A-Za-z0-9._-]+$ && "$asset" != "." && "$asset" != ".." ]] || die "unsafe asset filename '$asset' in $pin_file"
[[ "$expected_sha" =~ ^[0-9a-f]{64}$ ]] || die "invalid SHA-256 checksum in $pin_file"
[[ "$url" =~ ^https://github\.com/bluenviron/mediamtx/releases/download/ ]] || die "unexpected URL in $pin_file"

if (( dry_run )); then
    printf 'version=%s\narch=%s\nasset=%s\nurl=%s\nsha256=%s\nout=%s/mediamtx\n' \
        "$version" "$arch" "$asset" "$url" "$expected_sha" "$out_dir"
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
tmp_dest=""
cleanup() {
    rm -rf -- "$work_dir"
    if [[ -n "$tmp_dest" && -e "$tmp_dest" ]]; then
        rm -f -- "$tmp_dest"
    fi
}
trap cleanup EXIT

tarball="$work_dir/$asset"
echo "fetch_mediamtx: downloading MediaMTX v${version} (${arch})..."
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

# Verify archive entry metadata before extracting: must be a single regular file named mediamtx.
entry_list=$(tar -tvzf "$tarball" mediamtx) || die "mediamtx entry missing from $asset"
entry_count=$(printf '%s\n' "$entry_list" | awk 'NF > 0 { c++ } END { print c+0 }')
[[ "$entry_count" -eq 1 ]] || die "expected exactly 1 mediamtx entry in $asset (got $entry_count)"
entry_mode=$(printf '%s\n' "$entry_list" | awk 'NF > 0 { print $1; exit }')
entry_name=$(printf '%s\n' "$entry_list" | awk 'NF > 0 { print $NF; exit }')
[[ "$entry_mode" == -* ]] || die "refusing non-regular mediamtx entry (mode: $entry_mode)"
[[ "$entry_name" == "mediamtx" ]] || die "refusing unexpected archive path '$entry_name'"

extract_dir="$work_dir/extract"
mkdir -p -- "$extract_dir"
tar -xzf "$tarball" -C "$extract_dir" mediamtx
[[ -f "$extract_dir/mediamtx" && ! -L "$extract_dir/mediamtx" ]] || die "extracted mediamtx is missing or symlink"

mkdir -p -- "$out_dir"
tmp_dest=$(mktemp "$out_dir/.mediamtx.tmp.XXXXXX")
cp -P -- "$extract_dir/mediamtx" "$tmp_dest"
chmod 0755 "$tmp_dest"
mv -f -- "$tmp_dest" "$out_dir/mediamtx"
tmp_dest=""

echo "fetch_mediamtx: verified SHA-256 and installed $out_dir/mediamtx (v${version}, ${arch})"
