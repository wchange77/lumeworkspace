#!/usr/bin/env bash
# LumeWorkspace public repository hygiene & compliance audit script.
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

echo "[audit] Scanning tracked/non-ignored files for sensitive leaks..."
# Exclude this script itself and THIRD_PARTY_NOTICES/BRANDING_SPEC/README attribution mentions
FILES=$(find . -type f \
  -not -path './.git/*' \
  -not -path './target/*' \
  -not -path '*/target/*' \
  -not -path './build/*' \
  -not -path '*/build/*' \
  -not -path './node_modules/*' \
  -not -path '*/__pycache__/*' \
  -not -name '*.pyc' \
  -not -path './tools/audit-public.sh')

# 1. Check for hardcoded private LAN IPs (10.x.x.x / 192.168.x.x)
if echo "$FILES" | xargs grep -En '(^|[^0-9])(10\.[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}|192\.168\.[0-9]{1,3}\.[0-9]{1,3})([^0-9]|$)' 2>/dev/null; then
  echo "  FAIL: found hardcoded private LAN IP"
  FAIL=1
fi

# 2. Check for local personal workstation paths
if echo "$FILES" | xargs grep -En '(/Users/[a-zA-Z0-9._-]+|C:\\Users\\[a-zA-Z0-9._-]+|/home/data_[0-9])' 2>/dev/null; then
  echo "  FAIL: found local workstation path"
  FAIL=1
fi

# 3. Check for non-noreply personal/university email addresses
if echo "$FILES" | xargs grep -En '[A-Za-z0-9._%+-]+@([A-Za-z0-9.-]+\.edu\.cn|gmail\.com|qq\.com|163\.com)' 2>/dev/null; then
  echo "  FAIL: found personal/academic email address"
  FAIL=1
fi

# 4. Check for accidental upstream production endpoints outside docs/notices
CODE_FILES=$(echo "$FILES" | grep -Ev '^\./(README\.md|THIRD_PARTY_NOTICES\.md|docs/)' || true)
if [[ -n "$CODE_FILES" ]]; then
  if echo "$CODE_FILES" | xargs grep -En '(api\.crossdesk\.cn|web\.crossdesk\.cn)' 2>/dev/null; then
    echo "  FAIL: found hardcoded upstream crossdesk.cn endpoint in code"
    FAIL=1
  fi
fi

if [[ "$FAIL" -ne 0 ]]; then
  echo "[audit] FAILED — fix issues above before pushing publicly."
  exit 1
fi

echo "[audit] PASSED — clean for public open-source release."
