#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Signs an aligned, unsigned APK and verifies the result. Shared by the Box and the
# Mobile Cast release builds so the release key is handled in one place.
#
#   sign_apk.sh --in UNSIGNED.apk --out SIGNED.apk --min-sdk N [--sdk ANDROID_SDK_DIR]
#
# Release key, read from the environment (nothing secret is put on a command line):
#   LUME_RELEASE_KEYSTORE            path of the keystore file (JKS or PKCS12)
#   LUME_RELEASE_KEY_ALIAS           alias of the signing key
#   LUME_RELEASE_KEYSTORE_PASSWORD   keystore password
#   LUME_RELEASE_KEY_PASSWORD        key password; defaults to the keystore password
#   LUME_RELEASE_CERT_SHA256         SHA-256 digest of the release certificate (hex; colons
#                                    and case are ignored). When set, a package signed by
#                                    any other certificate is deleted and the script fails.
#
# Without LUME_RELEASE_KEYSTORE the APK is signed with a key that is generated on the
# spot and thrown away, and whose certificate says "NOT FOR RELEASE". Such a package
# installs, but no other build can upgrade it. LUME_REQUIRE_RELEASE_KEY=1 turns the
# missing release key into an error and makes LUME_RELEASE_CERT_SHA256 mandatory, so a
# wrong keystore or alias cannot ship; the release workflow sets it for tags.
set -euo pipefail
export LC_ALL=C

die() { echo "sign_apk: $*" >&2; exit 1; }

in='' out='' min_sdk='' sdk=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}
while (( $# )); do
    case $1 in
        --in|--out|--min-sdk|--sdk)
            [[ -n ${2:-} && ${2:-} != -* ]] || die "missing value for $1"
            case $1 in
                --in) in=$2 ;;
                --out) out=$2 ;;
                --min-sdk) min_sdk=$2 ;;
                --sdk) sdk=$2 ;;
            esac
            shift 2 ;;
        *) die "unknown option $1" ;;
    esac
done
[[ -f $in ]] || die "--in must name the unsigned APK"
[[ -n $out && $min_sdk =~ ^[0-9]+$ ]] || die "--out FILE and --min-sdk N are required"

apksigner=''
if [[ -n $sdk ]]; then
    apksigner=$(find "$sdk/build-tools" -maxdepth 2 -name apksigner -type f 2>/dev/null | sort -V | tail -n1 || true)
fi
[[ -n $apksigner ]] || apksigner=$(command -v apksigner || true)
[[ -n $apksigner && -x $apksigner ]] || die "apksigner not found under the Android SDK build-tools or on PATH"

if [[ -n ${LUME_RELEASE_KEYSTORE:-} ]]; then
    [[ -f $LUME_RELEASE_KEYSTORE ]] || die "LUME_RELEASE_KEYSTORE does not name a file"
    [[ -n ${LUME_RELEASE_KEY_ALIAS:-} ]] || die "LUME_RELEASE_KEY_ALIAS is not set"
    [[ -n ${LUME_RELEASE_KEYSTORE_PASSWORD:-} ]] || die "LUME_RELEASE_KEYSTORE_PASSWORD is not set"
    export LUME_RELEASE_KEYSTORE_PASSWORD
    export LUME_RELEASE_KEY_PASSWORD=${LUME_RELEASE_KEY_PASSWORD:-$LUME_RELEASE_KEYSTORE_PASSWORD}
    ks=$LUME_RELEASE_KEYSTORE
    alias=$LUME_RELEASE_KEY_ALIAS
    kind='the release key'
else
    [[ ${LUME_REQUIRE_RELEASE_KEY:-} != 1 ]] ||
        die "LUME_REQUIRE_RELEASE_KEY=1 but LUME_RELEASE_KEYSTORE is not set: refusing to sign a release with a throwaway key"
    keytool=keytool
    [[ -z ${JAVA_HOME:-} || ! -x $JAVA_HOME/bin/keytool ]] || keytool=$JAVA_HOME/bin/keytool
    command -v "$keytool" >/dev/null || die "keytool not found (set JAVA_HOME)"
    tmp=$(mktemp -d)
    trap 'rm -rf -- "$tmp"' EXIT
    # Not a secret: this key exists only for the next few lines.
    export LUME_RELEASE_KEYSTORE_PASSWORD=throwaway LUME_RELEASE_KEY_PASSWORD=throwaway
    ks="$tmp/throwaway.p12"
    alias=throwaway
    kind='a THROWAWAY key (not a release build)'
    "$keytool" -genkeypair -keystore "$ks" -storetype PKCS12 -alias "$alias" \
        -storepass:env LUME_RELEASE_KEYSTORE_PASSWORD -keypass:env LUME_RELEASE_KEY_PASSWORD \
        -keyalg RSA -keysize 2048 -validity 30 \
        -dname 'CN=LumeWorkspace throwaway build key, O=NOT FOR RELEASE' >/dev/null 2>&1 ||
        die "could not generate the throwaway key"
fi

"$apksigner" sign \
    --min-sdk-version "$min_sdk" \
    --v4-signing-enabled false \
    --ks "$ks" \
    --ks-key-alias "$alias" \
    --ks-pass env:LUME_RELEASE_KEYSTORE_PASSWORD \
    --key-pass env:LUME_RELEASE_KEY_PASSWORD \
    --out "$out" \
    "$in"
chmod 0644 "$out"

certs=$("$apksigner" verify --min-sdk-version "$min_sdk" --print-certs "$out")
printf '%s\n' "$certs" | grep -E 'certificate (DN|SHA-256 digest)' || true

# Every installed copy can only be upgraded by the certificate it was first installed
# with, so a release signed by the wrong one must never leave this script.
if [[ -n ${LUME_RELEASE_KEYSTORE:-} ]]; then
    digest=$(printf '%s\n' "$certs" | sed -n 's/.*certificate SHA-256 digest: \([0-9a-f]\{64\}\)$/\1/p' | sort -u)
    want=$(printf '%s' "${LUME_RELEASE_CERT_SHA256:-}" | tr -d ': \t\r\n' | tr 'A-F' 'a-f')
    if [[ ! $digest =~ ^[0-9a-f]{64}$ ]]; then
        rm -f -- "$out"
        die "could not read exactly one signer certificate digest from the signed package"
    elif [[ -z $want ]]; then
        if [[ ${LUME_REQUIRE_RELEASE_KEY:-} == 1 ]]; then
            rm -f -- "$out"
            die "LUME_RELEASE_CERT_SHA256 is not set. This keystore signs with certificate $digest: if that is the release key, pin that value"
        fi
    elif [[ $digest != "$want" ]]; then
        rm -f -- "$out"
        die "signed with certificate $digest, but the release certificate is $want: wrong keystore or alias"
    fi
fi
echo "sign_apk: signed $(basename -- "$out") with $kind"
