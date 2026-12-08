#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# LAB/DEV ONLY: Persistently harden ADB over USB + TCP on an RK3566 Android box for unattended HIL.
# NEVER run this on a shipping unit. Before shipping a device, clear persist.internet_adb_enable /
# persist.adb.tcp.port, remove lume_adb_persist.rc, reboot, and verify via:
#   bash tools/hil/board_smoke.sh --serial <usb-serial> --shipping-check

set -euo pipefail

SERIAL=""
PUBKEY=""
PORT="5555"
MIN_FREE_MB="512"
DRY_RUN="0"

usage() {
  cat <<'EOF'
Usage: rk3566_persist_adb.sh --serial <adb-serial> --pubkey <adbkey.pub> [options]

WARNING: LAB/DEV ONLY. Do not run on shipping units. For production/shipping boxes,
network ADB (:5555) must remain disabled and verified with board_smoke.sh --shipping-check.

Options:
  --serial <id>         Target ADB device serial (required)
  --pubkey <file>       Path to ADB public key file to authorize (required)
  --port <port>         Persistent ADB TCP port in 1024..65535 (default: 5555)
  --min-free-mb <mb>    Minimum free space required on /data in MiB (default: 512)
  --dry-run             Validate inputs and print planned ADB steps without touching a device
  --help                Show this help text and exit
EOF
}

die() {
  printf '[rk3566_persist_adb] ERROR: %s\n' "$*" >&2
  exit 1
}

is_uint() {
  [[ "$1" =~ ^[0-9]+$ ]]
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --serial)
      [[ $# -ge 2 ]] || die "--serial requires a value"
      SERIAL="$2"
      shift 2
      ;;
    --pubkey)
      [[ $# -ge 2 ]] || die "--pubkey requires a value"
      PUBKEY="$2"
      shift 2
      ;;
    --port)
      [[ $# -ge 2 ]] || die "--port requires a value"
      PORT="$2"
      shift 2
      ;;
    --min-free-mb)
      [[ $# -ge 2 ]] || die "--min-free-mb requires a value"
      MIN_FREE_MB="$2"
      shift 2
      ;;
    --dry-run)
      DRY_RUN="1"
      shift
      ;;
    --help|-h)
      usage
      exit 0
      ;;
    *)
      die "unknown option: $1 (use --help)"
      ;;
  esac
done

# 1. Parameter & public key validation
[[ -n "$SERIAL" ]] || die "--serial is required"
[[ "$SERIAL" =~ ^[A-Za-z0-9][A-Za-z0-9._:@-]*$ ]] || die "invalid --serial format: $SERIAL"
[[ -n "$PUBKEY" ]] || die "--pubkey is required"
[[ -f "$PUBKEY" && -r "$PUBKEY" ]] || die "pubkey file not readable: $PUBKEY"

is_uint "$PORT" || die "--port must be an integer (got: $PORT)"
if (( PORT < 1024 || PORT > 65535 )); then
  die "--port must be in 1024..65535 (got: $PORT)"
fi

is_uint "$MIN_FREE_MB" || die "--min-free-mb must be a positive integer (got: $MIN_FREE_MB)"
if (( MIN_FREE_MB < 1 )); then
  die "--min-free-mb must be >= 1 (got: $MIN_FREE_MB)"
fi

LINE_COUNT="$(tr -d '\r' < "$PUBKEY" | wc -l | tr -d '[:space:]')"
KEY_CONTENT="$(tr -d '\r' < "$PUBKEY" | awk 'NF {print; exit}')"
[[ -n "$KEY_CONTENT" ]] || die "pubkey file is empty: $PUBKEY"
NON_EMPTY_LINES="$(tr -d '\r' < "$PUBKEY" | awk 'NF {c++} END {print c+0}')"
if (( NON_EMPTY_LINES != 1 )); then
  die "pubkey file must contain exactly one non-empty ADB key line (found $NON_EMPTY_LINES non-empty / $LINE_COUNT lines)"
fi
if [[ "$KEY_CONTENT" =~ [[:cntrl:]] ]]; then
  die "pubkey contains control characters"
fi
if [[ ! "$KEY_CONTENT" =~ ^[A-Za-z0-9+/=]{32,}([[:space:]]+[^[:cntrl:]]+)?$ ]]; then
  die "pubkey does not match valid base64 ADB RSA public key format"
fi

RC_TEMPLATE_CONTENT="$(cat <<EOF
# Auto-installed by LumeWorkspace rk3566_persist_adb.sh
on property:sys.boot_completed=1
    setprop persist.sys.usb.config mtp,adb
    setprop persist.adb.tcp.port ${PORT}
    setprop service.adb.tcp.port ${PORT}
    restart adbd
EOF
)"

run_adb() {
  if [[ "$DRY_RUN" == "1" ]]; then
    printf '[dry-run] adb -s %s' "$SERIAL"
    local arg
    for arg in "$@"; do
      if [[ "$arg" == *" "* ]]; then
        printf ' "%s"' "$arg"
      else
        printf ' %s' "$arg"
      fi
    done
    printf '\n'
    return 0
  fi
  adb -s "$SERIAL" "$@"
}

if [[ "$DRY_RUN" == "1" ]]; then
  printf '[rk3566_persist_adb] DRY-RUN plan for serial=%s port=%s min_free_mb=%s pubkey=%s\n' \
    "$SERIAL" "$PORT" "$MIN_FREE_MB" "$PUBKEY"
  run_adb root
  run_adb wait-for-device
  run_adb shell "df -h /data && df -k /data"
  run_adb shell "setprop persist.sys.usb.config mtp,adb"
  run_adb shell "setprop persist.adb.tcp.port ${PORT}"
  run_adb shell "setprop service.adb.tcp.port ${PORT}"
  run_adb shell "settings put global adb_enabled 1"
  run_adb shell "settings put global adb_allowed_connection_time 0"
  run_adb shell "install -m 0644 /data/local/tmp/lume_adb_persist.rc /vendor/etc/init/lume_adb_persist.rc || echo 'read-only /vendor fallback: staged at /data/local/tmp/lume_adb_persist.rc'"
  run_adb shell "append deduplicated pubkey -> /data/misc/adb/adb_keys && chmod 0640 /data/misc/adb/adb_keys && chown system:shell /data/misc/adb/adb_keys"
  run_adb shell "getprop persist.sys.usb.config && getprop persist.adb.tcp.port && settings get global adb_enabled && settings get global adb_allowed_connection_time && ls -l /data/misc/adb/adb_keys"
  printf '[rk3566_persist_adb] DRY-RUN complete (validated pubkey length=%d).\n' "${#KEY_CONTENT}"
  exit 0
fi

# 2. Live device execution
command -v adb >/dev/null 2>&1 || die "adb binary not found in PATH"

printf '[rk3566_persist_adb] Elevating ADB root on %s...\n' "$SERIAL"
run_adb root
sleep 1
run_adb wait-for-device
ROOT_UID="$(adb -s "$SERIAL" shell id -u | tr -d '\r[:space:]')"
[[ "$ROOT_UID" == "0" ]] || die "adb root did not elevate to uid 0 (got: '$ROOT_UID')"

# 3. Check /data free space before writing (handles both Toybox 6-col and BusyBox wrapped 5-col df)
printf '[rk3566_persist_adb] Checking /data free space (min %s MiB)...\n' "$MIN_FREE_MB"
DF_HUMAN="$(adb -s "$SERIAL" shell df -h /data | tr -d '\r')"
printf '%s\n' "$DF_HUMAN"
AVAIL_KB="$(adb -s "$SERIAL" shell "df -P -k /data 2>/dev/null || df -k /data" | tr -d '\r' | awk 'NR > 1 && NF >= 5 && $(NF-1) ~ /^[0-9]+%$/ { avail = $(NF-2) } END { print avail }')"
is_uint "$AVAIL_KB" || die "failed to parse available KB on /data (got: '$AVAIL_KB')"
AVAIL_MB="$(( AVAIL_KB / 1024 ))"
if (( AVAIL_MB < MIN_FREE_MB )); then
  die "insufficient free space on /data: ${AVAIL_MB} MiB < required ${MIN_FREE_MB} MiB"
fi
printf '[rk3566_persist_adb] /data free space OK: %d MiB >= %d MiB\n' "$AVAIL_MB" "$MIN_FREE_MB"

# 4. Persist ADB USB + TCP properties and global settings
printf '[rk3566_persist_adb] Setting persistent ADB properties and global settings...\n'
run_adb shell "setprop persist.sys.usb.config mtp,adb"
run_adb shell "setprop persist.adb.tcp.port ${PORT}"
run_adb shell "setprop service.adb.tcp.port ${PORT}"
run_adb shell "settings put global adb_enabled 1"
run_adb shell "settings put global adb_allowed_connection_time 0"

# 5. Stage boot-fallback init .rc file and attempt /vendor/etc/init install
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT
TMP_RC="${TMP_DIR}/lume_adb_persist.rc"
TMP_KEY="${TMP_DIR}/lume_new_adbkey.pub"
printf '%s\n' "$RC_TEMPLATE_CONTENT" > "$TMP_RC"
printf '%s\n' "$KEY_CONTENT" > "$TMP_KEY"
run_adb push "$TMP_RC" /data/local/tmp/lume_adb_persist.rc >/dev/null
run_adb shell "chmod 0644 /data/local/tmp/lume_adb_persist.rc"

if adb -s "$SERIAL" shell "cp /data/local/tmp/lume_adb_persist.rc /vendor/etc/init/lume_adb_persist.rc && chmod 0644 /vendor/etc/init/lume_adb_persist.rc && chown root:root /vendor/etc/init/lume_adb_persist.rc && (command -v restorecon >/dev/null 2>&1 && restorecon /vendor/etc/init/lume_adb_persist.rc || true)" >/dev/null 2>&1; then
  printf '[rk3566_persist_adb] Installed boot-fallback rc at /vendor/etc/init/lume_adb_persist.rc\n'
else
  printf '[rk3566_persist_adb] NOTE: /vendor/etc/init is read-only; rc template staged at /data/local/tmp/lume_adb_persist.rc.\n'
  printf '[rk3566_persist_adb]       To install onto /vendor on unlocked builds, run: adb -s %s remount && adb -s %s shell cp /data/local/tmp/lume_adb_persist.rc /vendor/etc/init/lume_adb_persist.rc\n' "$SERIAL" "$SERIAL"
  printf '[rk3566_persist_adb]       persist.* properties and global settings remain persistent across reboots.\n'
fi

# 6. Deduplicated append of ADB public key with strict 0640 system:shell permissions
printf '[rk3566_persist_adb] Installing deduplicated ADB public key into /data/misc/adb/adb_keys...\n'
run_adb push "$TMP_KEY" /data/local/tmp/lume_new_adbkey.pub >/dev/null
adb -s "$SERIAL" shell sh -s <<'REMOTE_EOF'
set -e
trap 'rm -f /data/local/tmp/lume_new_adbkey.pub' EXIT
mkdir -p /data/misc/adb
touch /data/misc/adb/adb_keys
KEY_LINE="$(cat /data/local/tmp/lume_new_adbkey.pub)"
if ! grep -qxF -- "$KEY_LINE" /data/misc/adb/adb_keys; then
  if [ -s /data/misc/adb/adb_keys ] && [ -n "$(tail -c 1 /data/misc/adb/adb_keys)" ]; then
    printf '\n' >> /data/misc/adb/adb_keys
  fi
  printf '%s\n' "$KEY_LINE" >> /data/misc/adb/adb_keys
fi
chmod 0640 /data/misc/adb/adb_keys
chown system:shell /data/misc/adb/adb_keys
if command -v restorecon >/dev/null 2>&1; then
  restorecon /data/misc/adb/adb_keys || true
fi
REMOTE_EOF

# 7. Readback verification
printf '[rk3566_persist_adb] Verifying persisted configuration...\n'
GOT_USB="$(adb -s "$SERIAL" shell getprop persist.sys.usb.config | tr -d '\r[:space:]')"
GOT_PORT="$(adb -s "$SERIAL" shell getprop persist.adb.tcp.port | tr -d '\r[:space:]')"
GOT_ENABLED="$(adb -s "$SERIAL" shell settings get global adb_enabled | tr -d '\r[:space:]')"
GOT_TIMEOUT="$(adb -s "$SERIAL" shell settings get global adb_allowed_connection_time | tr -d '\r[:space:]')"
GOT_PERM="$(adb -s "$SERIAL" shell "stat -c '%a %U:%G' /data/misc/adb/adb_keys 2>/dev/null || ls -l /data/misc/adb/adb_keys" | tr -d '\r')"

[[ "$GOT_USB" == *"adb"* ]] || die "verification failed: persist.sys.usb.config='$GOT_USB'"
[[ "$GOT_PORT" == "$PORT" ]] || die "verification failed: persist.adb.tcp.port='$GOT_PORT' != '$PORT'"
[[ "$GOT_ENABLED" == "1" ]] || die "verification failed: settings global adb_enabled='$GOT_ENABLED'"
[[ "$GOT_TIMEOUT" == "0" ]] || die "verification failed: settings global adb_allowed_connection_time='$GOT_TIMEOUT'"

if ! adb -s "$SERIAL" shell cat /data/misc/adb/adb_keys | tr -d '\r' | grep -qxF -- "$KEY_CONTENT"; then
  die "verification failed: pubkey not present in /data/misc/adb/adb_keys"
fi
if [[ ! "$GOT_PERM" =~ ^0?640[[:space:]]+system:shell$ && ! "$GOT_PERM" =~ ^-rw-r-----[.+[:space:]].*[[:space:]]system[[:space:]]+shell[[:space:]] ]]; then
  die "verification failed: unexpected /data/misc/adb/adb_keys permissions/owner: '$GOT_PERM'"
fi

printf '[rk3566_persist_adb] PASS — usb=%s tcp_port=%s adb_enabled=%s timeout=%s keys_perm="%s"\n' \
  "$GOT_USB" "$GOT_PORT" "$GOT_ENABLED" "$GOT_TIMEOUT" "$GOT_PERM"
