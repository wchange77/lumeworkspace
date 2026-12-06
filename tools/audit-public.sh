#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# LumeWorkspace public repository hygiene, compliance, and contract audit gate.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

FAIL=0

echo "[audit] Checking required license & notice files..."
for req in LICENSE THIRD_PARTY_NOTICES.md README.md docs/CONTRACTS.md; do
  if [[ ! -f "$req" ]]; then
    echo "  FAIL: missing required file: $req"
    FAIL=1
  fi
done

if ! grep -q "GNU GENERAL PUBLIC LICENSE" LICENSE 2>/dev/null; then
  echo "  FAIL: LICENSE does not appear to be GNU GPL v3"
  FAIL=1
fi

if ! grep -Eq "Virtual-Display-Driver.*MIT" THIRD_PARTY_NOTICES.md 2>/dev/null; then
  echo "  FAIL: THIRD_PARTY_NOTICES.md must document Virtual-Display-Driver under MIT license"
  FAIL=1
fi

echo "[audit] Verifying commercial clearance (zero closed-source usbmmidd virtual display residue)..."
if [[ -e "desktop/extensions/usbmmidd_package_win.h" ]]; then
  echo "  FAIL: closed-source wrapper desktop/extensions/usbmmidd_package_win.h must be removed"
  FAIL=1
fi
if [[ ! -f "desktop/extensions/VDD_MIT_PIN.txt" ]]; then
  echo "  FAIL: missing MIT Virtual-Display-Driver pin file desktop/extensions/VDD_MIT_PIN.txt"
  FAIL=1
fi
# Judge by the hits, not the exit status: grep exits 2 when any listed path is missing,
# even if another one matched.
residue=$(grep -rniE "usbmmidd" THIRD_PARTY_NOTICES.md desktop/extensions/ desktop/README.md desktop/ENHANCEMENTS.md desktop/direct_win/ desktop/hubbridge/ direct/ docs/BRINGUP_GUIDE.md docs/DIRECT_PLUG_ARCHITECTURE.md 2>/dev/null || true)
if [[ -n "$residue" ]]; then
  printf '%s\n' "$residue"
  echo "  FAIL: found closed-source usbmmidd residue in cleared notices, extensions, desktop/direct docs, or runtime trees"
  FAIL=1
fi
for pkg_dir in desktop/dist dist release-out; do
  if [[ -d "$pkg_dir" ]]; then
    if find "$pkg_dir" -iname '*usbmmidd*' -print -quit 2>/dev/null | grep -q .; then
      echo "  FAIL: found closed-source usbmmidd payload inside packaging directory $pkg_dir"
      FAIL=1
    fi
  fi
done

echo "[audit] Scanning tracked/non-ignored files for sensitive leaks..."
FILES=$(find . -type f \
  -not -path './.git' \
  -not -path './.git/*' \
  -not -path './log' \
  -not -path './log/*' \
  -not -path './.build-*' \
  -not -path '*/.build-*' \
  -not -path './target/*' \
  -not -path '*/target/*' \
  -not -path './build/*' \
  -not -path '*/build/*' \
  -not -path '*/.cxx/*' \
  -not -path '*/.build/*' \
  -not -path './.gradle/*' \
  -not -path '*/.gradle/*' \
  -not -path '*/LumeCast.xcodeproj/*' \
  -not -path './node_modules/*' \
  -not -path '*/__pycache__/*' \
  -not -name '*.pyc' \
  -not -path './tools/audit-public.sh')
# Every scan below passes on an empty list, so an empty list is a broken audit, not a clean tree.
if [[ -z "$FILES" ]]; then
  echo "  FAIL: found no files to scan (run from the repository root)"
  exit 1
fi

# The pattern goes through `-e` so one that starts with dashes (the PEM header) is not parsed
# as a grep option. grep exit 1 (no match in a batch) is normal; exit >= 2 means the scan
# itself broke and must fail the audit instead of reading as "no hits".
scan_files() {
  local list="$1"
  local pattern="$2"
  [[ -n "$list" ]] || return 0
  # shellcheck disable=SC2016  # $0/$@ are expanded by the inner sh, not by this shell
  if ! printf '%s\n' "$list" | tr '\n' '\0' |
    xargs -0 sh -c 'grep -HEn -e "$0" -- "$@"; rc=$?; [ "$rc" -le 1 ] || exit 255' "$pattern"; then
    echo "  FAIL: leak scan could not run (grep error above); refusing to report a clean tree" >&2
    return 2
  fi
}

# 1a. Hardcoded private LAN IPs (10.x.x.x / 192.168.x.x — zero exemptions)
hits=$(scan_files "$FILES" '(^|[^0-9])(10\.[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}|192\.168\.[0-9]{1,3}\.[0-9]{1,3})([^0-9]|$)')
if [[ -n "$hits" ]]; then
  printf '%s\n' "$hits"
  echo "  FAIL: found hardcoded private LAN IP (10.x / 192.168.x)"
  FAIL=1
fi

# 1b. Hardcoded RFC 1918 172.16.0.0/12 IPs (exempting only the documented offline SoftAP subnet
# 172.24.42.0/24 in hub/netmode & box/linux web_remote unit tests, plus 172.24.43.10 out-of-subnet test)
hits172_raw=$(scan_files "$FILES" '(^|[^0-9])172\.(1[6-9]|2[0-9]|3[0-1])\.[0-9]{1,3}\.[0-9]{1,3}([^0-9]|$)')
if [[ -n "$hits172_raw" ]]; then
  hits172=$(printf '%s\n' "$hits172_raw" | awk '
    {
      line = $0
      if ($0 ~ /^\.\/hub\/netmode\/types\.go:/ || $0 ~ /^\.\/box\/linux\/src\/web_remote\.rs:/) {
        gsub(/172\.24\.42\.[0-9]+/, "<SOFTAP_SUBNET>", line)
      } else if ($0 ~ /^\.\/hub\/netmode\/netmode_test\.go:/) {
        gsub(/172\.24\.42\.[0-9]+/, "<SOFTAP_SUBNET>", line)
        gsub(/172\.24\.43\.10/, "<SOFTAP_OUTSIDE_TEST>", line)
      }
      if (line ~ /(^|[^0-9])172\.(1[6-9]|2[0-9]|3[0-1])\.[0-9]+\.[0-9]+([^0-9]|$)/) {
        print $0
      }
    }' || true)
  if [[ -n "$hits172" ]]; then
    printf '%s\n' "$hits172"
    echo "  FAIL: found hardcoded private LAN IP (172.16-31.x.x)"
    FAIL=1
  fi
fi

# 2. Local personal workstation paths
hits=$(scan_files "$FILES" '(/Users/[a-zA-Z0-9._-]+|C:\\Users\\[a-zA-Z0-9._-]+|/home/data_[0-9])')
if [[ -n "$hits" ]]; then
  printf '%s\n' "$hits"
  echo "  FAIL: found local workstation path"
  FAIL=1
fi

# 3. Non-noreply personal/university email addresses
hits=$(scan_files "$FILES" '[A-Za-z0-9._%+-]+@([A-Za-z0-9.-]+\.edu\.cn|gmail\.com|qq\.com|163\.com)')
if [[ -n "$hits" ]]; then
  printf '%s\n' "$hits"
  echo "  FAIL: found personal/academic email address"
  FAIL=1
fi

# 4. Private key material (PEM blocks)
hits=$(scan_files "$FILES" '-----BEGIN ([A-Z0-9 ]+ )?PRIVATE KEY-----')
if [[ -n "$hits" ]]; then
  printf '%s\n' "$hits"
  echo "  FAIL: found private key PEM block in repository"
  FAIL=1
fi

# 5. Proprietary hardware codenames, NDA glasses USB VID/PID, or legacy private branding
hits=$(scan_files "$FILES" '(0483:5743|PGlass2P|chimetahub|chimeta-esp-|com\.chimeta)')
if [[ -n "$hits" ]]; then
  printf '%s\n' "$hits"
  echo "  FAIL: found restricted hardware identifier or legacy internal branding"
  FAIL=1
fi

# 6. Accidental upstream production endpoints outside docs/notices
CODE_FILES=$(printf '%s\n' "$FILES" | grep -Ev '^\./(README\.md|THIRD_PARTY_NOTICES\.md|docs/)' || true)
if [[ -n "$CODE_FILES" ]]; then
  hits=$(scan_files "$CODE_FILES" '(api\.crossdesk\.cn|web\.crossdesk\.cn|relay\.crossdesk\.cn|update\.crossdesk\.cn)')
  if [[ -n "$hits" ]]; then
    printf '%s\n' "$hits"
    echo "  FAIL: found hardcoded upstream crossdesk.cn endpoint in code"
    FAIL=1
  fi
fi

# 7. Cross-subsystem contract conformance verification (Contract 1/2/3)
if [[ -f "./tools/verify_contracts.py" ]]; then
  echo "[audit] Running cross-subsystem contract conformance checks..."
  if ! python3 ./tools/verify_contracts.py --root "$ROOT"; then
    echo "  FAIL: cross-subsystem contract conformance failed"
    FAIL=1
  fi
fi

# 8. Supply-chain pin, lockfile, and third-party notice verification
if [[ -f "./tools/verify_supply_chain.py" ]]; then
  echo "[audit] Running supply-chain pin, lockfile, and notice checks..."
  if ! python3 ./tools/verify_supply_chain.py --root "$ROOT"; then
    echo "  FAIL: supply-chain pin/lockfile/notice verification failed"
    FAIL=1
  fi
else
  echo "[SKIP] supply-chain check — ./tools/verify_supply_chain.py not present"
fi

if [[ "$FAIL" -ne 0 ]]; then
  echo "[audit] FAILED — fix issues above before pushing publicly."
  exit 1
fi

echo "[audit] PASSED — clean for public open-source release."
