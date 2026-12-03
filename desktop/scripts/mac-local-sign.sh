#!/usr/bin/env bash
# Reuse an existing Keychain identity. The private key stays in Keychain.
set -euo pipefail

if [[ $# -lt 1 || $# -gt 2 || ( $# -eq 2 && "$2" != --adhoc ) || "$(uname -s)" != Darwin ]]; then
    echo "Usage on macOS: $0 <app-bundle> [--adhoc]" >&2
    exit 2
fi

app="$1"
config="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/branding.json"
bundle_id="$(/usr/libexec/PlistBuddy -c 'Print CFBundleIdentifier' "$app/Contents/Info.plist")"
value() {
    python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]][sys.argv[3]])' "$config" "$1" "$2"
}
[[ "$bundle_id" == "$(value bundle_ids desktop)" ]]
identity=-
opts=()
requirement=()
if [[ "${2:-}" != --adhoc ]]; then
    local_identity="$(value macos_signing certificate_cn)"
    name="${APPLE_DEVELOPER_ID:-$local_identity}"
    identity="$(security find-identity -v -p codesigning | python3 -c '
import re, sys
rows = re.findall(r"""^\s*\d+\)\s+([0-9A-F]{40})\s+"([^"]+)"$""", sys.stdin.read(), re.M)
matches = {fingerprint for fingerprint, name in rows if name == sys.argv[1]}
if len(matches) != 1:
    sys.exit("Install and trust exactly one code-signing identity named " + sys.argv[1])
print(matches.pop())
' "$name")"
    if [[ -n "${APPLE_DEVELOPER_ID:-}" ]]; then
        opts=(--timestamp --options runtime)
    else
        opts=(--timestamp=none)
        requirement=(--requirements "=designated => identifier \"$bundle_id\" and certificate leaf = H\"$identity\"")
    fi
fi

shopt -s nullglob
for library in "$app"/Contents/Frameworks/*.dylib; do
    codesign --force --sign "$identity" ${opts[@]+"${opts[@]}"} "$library"
done
for helper in "$app"/Contents/MacOS/*_updater "$app"/Contents/MacOS/lume-hubbridge; do
    [[ -f "$helper" ]] || continue
    codesign --force --sign "$identity" ${opts[@]+"${opts[@]}"} "$helper"
done
codesign --force --sign "$identity" ${opts[@]+"${opts[@]}"} ${requirement[@]+"${requirement[@]}"} \
    --identifier "$bundle_id" "$app"
codesign --verify --deep --strict "$app"
