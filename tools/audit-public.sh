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
if grep -rniE "usbmmidd" THIRD_PARTY_NOTICES.md desktop/extensions/ desktop/README.md desktop/ENHANCEMENTS.md desktop/direct_win/ desktop/hubbridge/ direct/ docs/BRINGUP_GUIDE.md docs/DIRECT_PLUG_ARCHITECTURE.md 2>/dev/null; then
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

# 1. Hardcoded private LAN IPs (10.x.x.x / 192.168.x.x)
if echo "$FILES" | xargs grep -En '(^|[^0-9])(10\.[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}|192\.168\.[0-9]{1,3}\.[0-9]{1,3})([^0-9]|$)' 2>/dev/null; then
  echo "  FAIL: found hardcoded private LAN IP"
  FAIL=1
fi

# 2. Local personal workstation paths
if echo "$FILES" | xargs grep -En '(/Users/[a-zA-Z0-9._-]+|C:\\Users\\[a-zA-Z0-9._-]+|/home/data_[0-9])' 2>/dev/null; then
  echo "  FAIL: found local workstation path"
  FAIL=1
fi

# 3. Non-noreply personal/university email addresses
if echo "$FILES" | xargs grep -En '[A-Za-z0-9._%+-]+@([A-Za-z0-9.-]+\.edu\.cn|gmail\.com|qq\.com|163\.com)' 2>/dev/null; then
  echo "  FAIL: found personal/academic email address"
  FAIL=1
fi

# 4. Private key material (PEM blocks)
if echo "$FILES" | xargs grep -En '-----BEGIN ([A-Z0-9 ]+ )?PRIVATE KEY-----' 2>/dev/null; then
  echo "  FAIL: found private key PEM block in repository"
  FAIL=1
fi

# 5. Proprietary hardware codenames, NDA glasses USB VID/PID, or legacy private branding
if echo "$FILES" | xargs grep -En '(0483:5743|PGlass2P|chimetahub|chimeta-esp-|com\.chimeta)' 2>/dev/null; then
  echo "  FAIL: found restricted hardware identifier or legacy internal branding"
  FAIL=1
fi

# 6. Accidental upstream production endpoints outside docs/notices
CODE_FILES=$(echo "$FILES" | grep -Ev '^\./(README\.md|THIRD_PARTY_NOTICES\.md|docs/)' || true)
if [[ -n "$CODE_FILES" ]]; then
  if echo "$CODE_FILES" | xargs grep -En '(api\.crossdesk\.cn|web\.crossdesk\.cn|relay\.crossdesk\.cn|update\.crossdesk\.cn)' 2>/dev/null; then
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

if [[ "$FAIL" -ne 0 ]]; then
  echo "[audit] FAILED — fix issues above before pushing publicly."
  exit 1
fi

echo "[audit] PASSED — clean for public open-source release."
