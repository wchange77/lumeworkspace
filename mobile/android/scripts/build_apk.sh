#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Reproducible non-interactive build & verification script for LumeCast Android APK.
#
# Requirements (GitHub Actions ubuntu-24.04 or local macOS/Linux):
#   - JDK 17..21 (JAVA_HOME pointing to JDK 17 or 21; Gradle 8.7 targets Java 17 bytecode)
#   - Android SDK (ANDROID_HOME or ANDROID_SDK_ROOT) with platform android-35,
#     build-tools 35.0.0+ (for zipalign -P 16), CMake 3.22+, and NDK r26+ (verified with NDK r28.2)
#   - Gradle 8.7..8.x on PATH (or cached in $GRADLE_USER_HOME/wrapper/dists/gradle-8.*-bin)
set -euo pipefail

# The signing passwords are for sign_apk.sh alone: take them out of the environment that
# Gradle, CMake and every other tool started below inherits.
RELEASE_KS_PASS=${LUME_RELEASE_KEYSTORE_PASSWORD:-}
RELEASE_KEY_PASS=${LUME_RELEASE_KEY_PASSWORD:-}
unset LUME_RELEASE_KEYSTORE_PASSWORD LUME_RELEASE_KEY_PASSWORD

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ANDROID_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
DIST_DIR="$ANDROID_DIR/dist"

# 1. Resolve a compatible JDK (17..21) when default java is newer (e.g., OpenJDK 26) or unset.
detect_jdk() {
  if [[ -n "${JAVA_HOME:-}" && -x "$JAVA_HOME/bin/java" ]]; then
    local major
    major=$("$JAVA_HOME/bin/java" -version 2>&1 | sed -n 's/.*version "\([0-9]*\).*/\1/p' | head -n1)
    if [[ -n "$major" && "$major" -ge 17 && "$major" -le 21 ]]; then
      echo "$JAVA_HOME"
      return 0
    fi
  fi

  local candidates=(
    "/usr/lib/jvm/java-17-openjdk-amd64"
    "/usr/lib/jvm/java-17-openjdk-arm64"
    "/usr/lib/jvm/temurin-17-jdk-amd64"
    "/usr/lib/jvm/java-21-openjdk-amd64"
    "/opt/homebrew/opt/openjdk@17/libexec/openjdk.jdk/Contents/Home"
    "/usr/local/opt/openjdk@17/libexec/openjdk.jdk/Contents/Home"
    "$HOME/.homebrew/opt/openjdk@17/libexec/openjdk.jdk/Contents/Home"
  )
  for c in "${candidates[@]}"; do
    if [[ -x "$c/bin/java" ]]; then
      echo "$c"
      return 0
    fi
  done

  if command -v java >/dev/null 2>&1; then
    local major
    major=$(java -version 2>&1 | sed -n 's/.*version "\([0-9]*\).*/\1/p' | head -n1)
    if [[ -n "$major" && "$major" -ge 17 && "$major" -le 21 ]]; then
      dirname "$(dirname "$(readlink -f "$(command -v java)")")"
      return 0
    fi
    echo "ERROR: Default java is JDK ${major:-unknown}; Gradle 8.7 + AGP 8.5.2 requires JDK 17..21." >&2
    echo "       Set JAVA_HOME to a JDK 17 or JDK 21 installation and re-run." >&2
    return 1
  fi
  echo "ERROR: No JDK 17..21 installation found. Set JAVA_HOME." >&2
  return 1
}

# 2. Resolve Android SDK root.
detect_android_sdk() {
  if [[ -n "${ANDROID_HOME:-}" && -d "$ANDROID_HOME" ]]; then
    echo "$ANDROID_HOME"
    return 0
  fi
  if [[ -n "${ANDROID_SDK_ROOT:-}" && -d "$ANDROID_SDK_ROOT" ]]; then
    echo "$ANDROID_SDK_ROOT"
    return 0
  fi
  for c in "$HOME/Library/Android/sdk" "$HOME/Android/Sdk" "/usr/local/lib/android/sdk"; do
    if [[ -d "$c" ]]; then
      echo "$c"
      return 0
    fi
  done
  echo "ERROR: Android SDK not found. Set ANDROID_HOME." >&2
  return 1
}

# Validate that a Gradle binary is in the AGP 8.5.2 supported range (8.7 <= version < 9.0).
gradle_version_supported() {
  local bin="$1"
  local ver major minor
  ver=$(JAVA_HOME="$JAVA_HOME" "$bin" --version 2>/dev/null | sed -n 's/^Gradle \([0-9][0-9]*\.[0-9][0-9]*\).*/\1/p' | head -n1 || true)
  if [[ -z "$ver" ]]; then
    return 1
  fi
  major="${ver%%.*}"
  minor="${ver#*.}"
  if [[ "$major" -eq 8 && "$minor" -ge 7 ]]; then
    return 0
  fi
  return 1
}

# 3. Resolve Gradle 8.7..8.x (gradlew if wrapper jar present, else PATH, else cached 8.x dist).
detect_gradle() {
  if [[ -x "$ANDROID_DIR/gradlew" && -f "$ANDROID_DIR/gradle/wrapper/gradle-wrapper.jar" ]]; then
    if gradle_version_supported "$ANDROID_DIR/gradlew"; then
      echo "$ANDROID_DIR/gradlew"
      return 0
    fi
  fi
  if command -v gradle >/dev/null 2>&1; then
    local sys_gradle
    sys_gradle="$(command -v gradle)"
    if gradle_version_supported "$sys_gradle"; then
      echo "$sys_gradle"
      return 0
    else
      echo "WARN: Ignoring incompatible system gradle at $sys_gradle (AGP 8.5.2 requires Gradle 8.7..8.x)." >&2
    fi
  fi
  local ghome="${GRADLE_USER_HOME:-$HOME/.gradle}"
  local cand
  while IFS= read -r cand; do
    if [[ -n "$cand" && -x "$cand" ]] && gradle_version_supported "$cand"; then
      echo "$cand"
      return 0
    fi
  done < <(find "$ghome/wrapper/dists" -maxdepth 5 -path "*/gradle-8.*/bin/gradle" 2>/dev/null | sort -V -r || true)

  echo "ERROR: Compatible Gradle 8.7..8.x not found (AGP 8.5.2 does not support Gradle <8.7 or 9.x)." >&2
  echo "       On GitHub Actions ubuntu-24.04 use gradle/actions/setup-gradle@v4 with gradle-version: '8.7'." >&2
  return 1
}

export JAVA_HOME
JAVA_HOME="$(detect_jdk)"
export ANDROID_HOME
ANDROID_HOME="$(detect_android_sdk)"
export ANDROID_SDK_ROOT="$ANDROID_HOME"

GRADLE_BIN="$(detect_gradle)"

# Auto-select highest installed NDK under $ANDROID_HOME/ndk when ANDROID_NDK_VERSION is unset.
GRADLE_EXTRA_ARGS=()
if [[ -n "${ANDROID_NDK_VERSION:-}" ]]; then
  GRADLE_EXTRA_ARGS+=("-PlumeNdkVersion=$ANDROID_NDK_VERSION")
elif [[ -d "$ANDROID_HOME/ndk" ]]; then
  BEST_NDK=$(ls -1 "$ANDROID_HOME/ndk" | sort -V | tail -n1 || true)
  if [[ -n "$BEST_NDK" ]]; then
    GRADLE_EXTRA_ARGS+=("-PlumeNdkVersion=$BEST_NDK")
  fi
fi

if [[ -n "${ANDROID_CMAKE_VERSION:-}" ]]; then
  GRADLE_EXTRA_ARGS+=("-PlumeCmakeVersion=$ANDROID_CMAKE_VERSION")
elif [[ -d "$ANDROID_HOME/cmake" ]]; then
  BEST_CMAKE=$(ls -1 "$ANDROID_HOME/cmake" | sort -V | tail -n1 || true)
  if [[ -n "$BEST_CMAKE" ]]; then
    GRADLE_EXTRA_ARGS+=("-PlumeCmakeVersion=$BEST_CMAKE")
  fi
fi

if [[ -n "${LUME_VERSION_NAME:-}" ]]; then
  GRADLE_EXTRA_ARGS+=("-PlumeVersionName=$LUME_VERSION_NAME")
fi

echo "[lumecast] JAVA_HOME=$JAVA_HOME"
echo "[lumecast] ANDROID_HOME=$ANDROID_HOME"
echo "[lumecast] GRADLE=$GRADLE_BIN"

cd "$ANDROID_DIR"
"$GRADLE_BIN" --no-daemon ${GRADLE_EXTRA_ARGS[@]+"${GRADLE_EXTRA_ARGS[@]}"} \
  :app:testDebugUnitTest \
  :app:assembleDebug \
  :app:assembleRelease

mkdir -p "$DIST_DIR"
cp -f "$ANDROID_DIR/app/build/outputs/apk/debug/app-debug.apk" \
  "$DIST_DIR/lumecast-android-debug.apk"
cp -f "$ANDROID_DIR/app/build/outputs/apk/release/app-release-unsigned.apk" \
  "$DIST_DIR/lumecast-android-release-unsigned.apk"

# The installable release package: the release variant, signed with the release key when
# one is configured and with a throwaway key otherwise (see sign_apk.sh).
SIGNER="$ANDROID_DIR/../../box/android/scripts/sign_apk.sh"
LUME_RELEASE_KEYSTORE_PASSWORD=$RELEASE_KS_PASS LUME_RELEASE_KEY_PASSWORD=$RELEASE_KEY_PASS \
  bash "$SIGNER" --in "$DIST_DIR/lumecast-android-release-unsigned.apk" \
  --out "$DIST_DIR/lumecast-android-release.apk" --min-sdk 33 --sdk "$ANDROID_HOME"

echo "[lumecast] Built APKs:"
ls -lh "$DIST_DIR/lumecast-android-debug.apk" "$DIST_DIR/lumecast-android-release-unsigned.apk" \
  "$DIST_DIR/lumecast-android-release.apk"

AAPT2=$(find "$ANDROID_HOME/build-tools" -maxdepth 2 -name aapt2 2>/dev/null | sort -V | tail -n1 || true)
if [[ -n "$AAPT2" && -x "$AAPT2" ]]; then
  echo "[lumecast] Verifying debug APK manifest via aapt2..."
  "$AAPT2" dump badging "$DIST_DIR/lumecast-android-debug.apk" | head -n 25
fi

ZIPALIGN=$(find "$ANDROID_HOME/build-tools" -maxdepth 2 -name zipalign 2>/dev/null | sort -V | tail -n1 || true)
if [[ -n "$ZIPALIGN" && -x "$ZIPALIGN" ]]; then
  ZIPALIGN_HELP=$("$ZIPALIGN" 2>&1 || true)
  if printf '%s\n' "$ZIPALIGN_HELP" | grep -q -- '-P '; then
    echo "[lumecast] Verifying 16 KB native-library zip alignment..."
    "$ZIPALIGN" -c -P 16 4 "$DIST_DIR/lumecast-android-debug.apk"
    "$ZIPALIGN" -c -P 16 4 "$DIST_DIR/lumecast-android-release-unsigned.apk"
    "$ZIPALIGN" -c -P 16 4 "$DIST_DIR/lumecast-android-release.apk"
    echo "[lumecast] 16 KB alignment OK for debug and release APKs."
  else
    echo "[lumecast] WARN: $ZIPALIGN lacks -P 16 (install build-tools;35.0.0+ for 16 KB alignment check); running 4-byte check..."
    "$ZIPALIGN" -c 4 "$DIST_DIR/lumecast-android-debug.apk"
    "$ZIPALIGN" -c 4 "$DIST_DIR/lumecast-android-release-unsigned.apk"
  fi
fi

VERIFIER="$ANDROID_DIR/../../box/android/scripts/verify_16kb_alignment.py"
if [[ ! -f "$VERIFIER" ]]; then
  echo "[lumecast] ERROR: missing 16 KB alignment verifier: $VERIFIER" >&2
  exit 1
fi
echo "[lumecast] Verifying ELF PT_LOAD and 16 KB ZIP offsets via verify_16kb_alignment.py..."
python3 "$VERIFIER" --zipalign none \
  --apk "$DIST_DIR/lumecast-android-debug.apk" \
  --apk "$DIST_DIR/lumecast-android-release-unsigned.apk" \
  --apk "$DIST_DIR/lumecast-android-release.apk"
