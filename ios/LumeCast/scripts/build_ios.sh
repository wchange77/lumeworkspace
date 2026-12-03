#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Build, unit-test, unsigned-IPA packager, and local USB sideload helper for LumeCast (iOS 16+, arm64).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
IOS_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

MODE=""
VERSION="0.3.0"
OUT_DIR="$IOS_DIR/dist"
TEAM_ID=""
BUNDLE_PREFIX=""
DEVICE_ID=""

usage() {
  cat <<'EOF'
Usage:
  build_ios.sh --test
  build_ios.sh --unsigned-ipa [--version <X.Y.Z>] [--out <dir>]
  build_ios.sh --sideload --team-id <TEAM_ID> [--bundle-prefix <reverse.dns>] [--version <X.Y.Z>] [--device-id <udid>]

Modes:
  --test          Compile & run LumeCastCoreTests using swiftc -warnings-as-errors (no xcodegen/xcodebuild needed).
  --unsigned-ipa  Generate Xcode project via xcodegen, build Release iphoneos arm64 unsigned,
                  pack Payload/LumeCast.app (with embedded PlugIns/LumeCastBroadcast.appex) into
                  <out>/lumecast-ios-unsigned-<ver>.ipa, verify Mach-O slices & plists, and write SHA256SUMS.txt.
  --sideload      Generate local gitignored Xcode project configured with DEVELOPMENT_TEAM=<TEAM_ID>
                  without committing Team ID to tracked files, and build for USB iPhone deployment.
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --test)
      MODE="test"
      shift
      ;;
    --unsigned-ipa)
      MODE="unsigned-ipa"
      shift
      ;;
    --sideload)
      MODE="sideload"
      shift
      ;;
    --version)
      [[ $# -ge 2 ]] || { echo "ERROR: --version requires a value" >&2; exit 2; }
      VERSION="$2"
      shift 2
      ;;
    --version=*)
      VERSION="${1#*=}"
      shift
      ;;
    --out)
      [[ $# -ge 2 ]] || { echo "ERROR: --out requires a value" >&2; exit 2; }
      OUT_DIR="$2"
      shift 2
      ;;
    --out=*)
      OUT_DIR="${1#*=}"
      shift
      ;;
    --team-id)
      [[ $# -ge 2 ]] || { echo "ERROR: --team-id requires a value" >&2; exit 2; }
      TEAM_ID="$2"
      shift 2
      ;;
    --team-id=*)
      TEAM_ID="${1#*=}"
      shift
      ;;
    --bundle-prefix)
      [[ $# -ge 2 ]] || { echo "ERROR: --bundle-prefix requires a value" >&2; exit 2; }
      BUNDLE_PREFIX="$2"
      shift 2
      ;;
    --bundle-prefix=*)
      BUNDLE_PREFIX="${1#*=}"
      shift
      ;;
    --device-id)
      [[ $# -ge 2 ]] || { echo "ERROR: --device-id requires a value" >&2; exit 2; }
      DEVICE_ID="$2"
      shift 2
      ;;
    --device-id=*)
      DEVICE_ID="${1#*=}"
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "ERROR: unknown argument: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if [[ -z "$MODE" ]]; then
  usage >&2
  exit 2
fi

# Strip optional leading 'v' from semver tag and validate safe filename characters.
VERSION="${VERSION#v}"
if [[ ! "$VERSION" =~ ^[0-9A-Za-z._+-]+$ ]]; then
  echo "ERROR: invalid version string: $VERSION" >&2
  exit 2
fi

find_xcodegen() {
  if command -v xcodegen >/dev/null 2>&1; then
    command -v xcodegen
    return 0
  fi
  if command -v brew >/dev/null 2>&1; then
    local bp
    bp="$(brew --prefix 2>/dev/null || true)"
    if [[ -n "$bp" && -x "$bp/bin/xcodegen" ]]; then
      echo "$bp/bin/xcodegen"
      return 0
    fi
  fi
  return 1
}

CLEANUP_TMP_DIR=""
CLEANUP_REMOVE_XCODEPROJ=0

cleanup_on_exit() {
  if [[ -n "${CLEANUP_TMP_DIR:-}" && -d "$CLEANUP_TMP_DIR" ]]; then
    rm -rf "$CLEANUP_TMP_DIR"
  fi
  if [[ "${CLEANUP_REMOVE_XCODEPROJ:-0}" -eq 1 && -d "$IOS_DIR/LumeCast.xcodeproj" ]]; then
    rm -rf "$IOS_DIR/LumeCast.xcodeproj"
  fi
}
trap cleanup_on_exit EXIT

run_test() {
  if ! command -v swiftc >/dev/null 2>&1; then
    echo "ERROR: swiftc is required for --test" >&2
    exit 1
  fi

  CLEANUP_TMP_DIR="$(mktemp -d)"

  local bin_path="$CLEANUP_TMP_DIR/LumeCastCoreTests"
  echo "[ios] Compiling LumeCastCoreTests with swiftc -warnings-as-errors..."
  swiftc \
    -parse-as-library \
    -O \
    -warnings-as-errors \
    "$IOS_DIR"/Core/*.swift \
    "$IOS_DIR/Tests/LumeCastCoreTests.swift" \
    -o "$bin_path"

  echo "[ios] Running LumeCastCoreTests..."
  "$bin_path"
}

run_unsigned_ipa() {
  local xcodegen_bin
  if ! xcodegen_bin="$(find_xcodegen)"; then
    echo "ERROR: xcodegen is required for --unsigned-ipa (install via: brew install xcodegen)" >&2
    exit 1
  fi
  if ! command -v xcodebuild >/dev/null 2>&1; then
    echo "ERROR: xcodebuild is required for --unsigned-ipa" >&2
    exit 1
  fi

  CLEANUP_TMP_DIR="$(mktemp -d)"
  local tmp_dir="$CLEANUP_TMP_DIR"
  if [[ ! -d "$IOS_DIR/LumeCast.xcodeproj" ]]; then
    CLEANUP_REMOVE_XCODEPROJ=1
  fi

  echo "[ios] Generating LumeCast.xcodeproj via xcodegen..."
  (cd "$IOS_DIR" && "$xcodegen_bin" generate --spec project.yml)

  echo "[ios] Building LumeCast (Release, iphoneos, arm64, unsigned)..."
  xcodebuild \
    -project "$IOS_DIR/LumeCast.xcodeproj" \
    -scheme LumeCast \
    -configuration Release \
    -sdk iphoneos \
    -arch arm64 \
    ONLY_ACTIVE_ARCH=NO \
    MARKETING_VERSION="$VERSION" \
    CODE_SIGNING_ALLOWED=NO \
    CODE_SIGNING_REQUIRED=NO \
    CODE_SIGN_IDENTITY="" \
    SYMROOT="$tmp_dir/sym" \
    OBJROOT="$tmp_dir/obj" \
    -derivedDataPath "$tmp_dir/dd" \
    clean build

  local app_path="$tmp_dir/sym/Release-iphoneos/LumeCast.app"
  if [[ ! -d "$app_path" ]]; then
    app_path="$tmp_dir/dd/Build/Products/Release-iphoneos/LumeCast.app"
  fi
  if [[ ! -d "$app_path" ]]; then
    echo "ERROR: built LumeCast.app not found under $tmp_dir" >&2
    exit 1
  fi

  local app_bin="$app_path/LumeCast"
  local appex_path="$app_path/PlugIns/LumeCastBroadcast.appex"
  local appex_bin="$appex_path/LumeCastBroadcast"

  if [[ ! -f "$app_bin" ]]; then
    echo "ERROR: missing app binary: $app_bin" >&2
    exit 1
  fi
  if [[ ! -d "$appex_path" || ! -f "$appex_bin" ]]; then
    echo "ERROR: missing embedded Broadcast Upload Extension: $appex_path" >&2
    exit 1
  fi

  echo "[ios] Verifying arm64 Mach-O slices and Info.plist integrity..."
  local app_archs appex_archs
  app_archs="$(lipo -archs "$app_bin")"
  appex_archs="$(lipo -archs "$appex_bin")"
  echo "  LumeCast.app archs: $app_archs"
  echo "  LumeCastBroadcast.appex archs: $appex_archs"
  if [[ " $app_archs " != *" arm64 "* ]]; then
    echo "ERROR: LumeCast binary missing arm64 slice ($app_archs)" >&2
    exit 1
  fi
  if [[ " $appex_archs " != *" arm64 "* ]]; then
    echo "ERROR: LumeCastBroadcast binary missing arm64 slice ($appex_archs)" >&2
    exit 1
  fi

  plutil -lint "$app_path/Info.plist"
  plutil -lint "$appex_path/Info.plist"

  local ext_point ext_mode
  ext_point="$(/usr/libexec/PlistBuddy -c 'Print :NSExtension:NSExtensionPointIdentifier' "$appex_path/Info.plist")"
  ext_mode="$(/usr/libexec/PlistBuddy -c 'Print :NSExtension:RPBroadcastProcessMode' "$appex_path/Info.plist")"
  if [[ "$ext_point" != "com.apple.broadcast-services-upload" ]]; then
    echo "ERROR: unexpected NSExtensionPointIdentifier: $ext_point" >&2
    exit 1
  fi
  if [[ "$ext_mode" != "RPBroadcastProcessModeSampleBuffer" ]]; then
    echo "ERROR: unexpected RPBroadcastProcessMode: $ext_mode" >&2
    exit 1
  fi

  mkdir -p "$OUT_DIR"
  OUT_DIR="$(cd "$OUT_DIR" && pwd)"

  local ipa_name="lumecast-ios-unsigned-${VERSION}.ipa"
  local ipa_path="$OUT_DIR/$ipa_name"
  local stage_dir="$tmp_dir/stage"
  mkdir -p "$stage_dir/Payload"
  cp -R "$app_path" "$stage_dir/Payload/LumeCast.app"
  rm -f "$ipa_path"

  echo "[ios] Packing $ipa_name..."
  (cd "$stage_dir" && zip -qry "$ipa_path" Payload)

  echo "[ios] Verifying archive integrity and emitting SHA256SUMS.txt..."
  unzip -tq "$ipa_path"
  (
    cd "$OUT_DIR"
    LC_ALL=C shasum -a 256 "$ipa_name" | LC_ALL=C sort -k2 | tr -d '\r' > SHA256SUMS.txt
    shasum -a 256 -c SHA256SUMS.txt
  )

  echo "[ios] Done:"
  echo "  IPA:  $ipa_path"
  echo "  SHA:  $OUT_DIR/SHA256SUMS.txt"
}

run_sideload() {
  if [[ -z "$TEAM_ID" ]]; then
    echo "ERROR: --sideload requires --team-id <TEAM_ID>" >&2
    exit 2
  fi
  if [[ ! "$TEAM_ID" =~ ^[A-Z0-9]{10}$ ]]; then
    echo "ERROR: --team-id must be a 10-character uppercase alphanumeric Apple Team ID" >&2
    exit 2
  fi
  if [[ -n "$BUNDLE_PREFIX" && ! "$BUNDLE_PREFIX" =~ ^[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)+$ ]]; then
    echo "ERROR: --bundle-prefix must be a valid reverse-DNS identifier (e.g. com.example.lumecast)" >&2
    exit 2
  fi

  local xcodegen_bin
  if ! xcodegen_bin="$(find_xcodegen)"; then
    echo "ERROR: xcodegen is required for --sideload (install via: brew install xcodegen)" >&2
    exit 1
  fi
  if ! command -v xcodebuild >/dev/null 2>&1; then
    echo "ERROR: xcodebuild is required for --sideload" >&2
    exit 1
  fi

  echo "[ios] Generating local gitignored LumeCast.xcodeproj (never modifies tracked project.yml)..."
  (cd "$IOS_DIR" && "$xcodegen_bin" generate --spec project.yml)

  local local_build_dir="$IOS_DIR/build/sideload"
  mkdir -p "$local_build_dir"
  local xcconfig_path="$local_build_dir/LocalSigning.xcconfig"
  cat > "$xcconfig_path" <<EOF
DEVELOPMENT_TEAM = ${TEAM_ID}
CODE_SIGN_STYLE = Automatic
MARKETING_VERSION = ${VERSION}
EOF
  if [[ -n "$BUNDLE_PREFIX" ]]; then
    echo "LUME_BUNDLE_PREFIX = ${BUNDLE_PREFIX}" >> "$xcconfig_path"
    echo "[ios] Overriding app/extension bundle IDs locally to ${BUNDLE_PREFIX} and ${BUNDLE_PREFIX}.broadcast via $xcconfig_path."
  fi

  local dest="generic/platform=iOS"
  if [[ -n "$DEVICE_ID" ]]; then
    dest="platform=iOS,id=${DEVICE_ID}"
  fi

  echo "[ios] Building signed LumeCast for $dest..."
  xcodebuild \
    -project "$IOS_DIR/LumeCast.xcodeproj" \
    -scheme LumeCast \
    -configuration Debug \
    -destination "$dest" \
    -xcconfig "$xcconfig_path" \
    -derivedDataPath "$local_build_dir/DerivedData" \
    -allowProvisioningUpdates \
    build

  echo "[ios] Local sideload build succeeded."
  echo "  Xcode project (gitignored): $IOS_DIR/LumeCast.xcodeproj"
  echo "  Install via Xcode or: xcrun devicectl device install app --device <UDID> \"$local_build_dir/DerivedData/Build/Products/Debug-iphoneos/LumeCast.app\""
}

case "$MODE" in
  test)
    run_test
    ;;
  unsigned-ipa)
    run_unsigned_ipa
    ;;
  sideload)
    run_sideload
    ;;
esac
