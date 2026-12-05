#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Runs the LumeWorkspace Hub slots/consent/CAS/dual-fence TLA+ model checker suite (TLC)
# and verifies the Go/C function drift guard.
#
# Expected results:
#   - All negative/bug-reproduction configs (HubSlots_Bug*.cfg) MUST FAIL with their
#     target invariant violation (proving every invariant catches broken code/orders).
#   - All positive exhaustive configs (HubSlots_SlotsFifo, HubSlots_ConsentCAS,
#     HubSlots_DualFence, HubSlots_Full) MUST PASS with 0 errors, deadlock freedom,
#     and temporal liveness.
#
# Environment overrides:
#   TLA_HOME    Directory containing tla2tools.jar (and optionally jre/bin/java)
#   TLA2TOOLS   Explicit path to tla2tools.jar (pinned v1.7.4)
#   JAVA        Explicit path to java executable (Java 17+ / 21+)
#   TLA_WORKERS TLC worker count (default: auto)
#   TLA_METADIR Scratch directory for TLC state files (default: <script_dir>/build/tlc-states)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"

PINNED_VERSION="v1.7.4"
PINNED_SHA256="936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88"

QUICK_MODE=0
SKIP_DRIFT=0
for arg in "$@"; do
  case "$arg" in
    --quick)      QUICK_MODE=1 ;;
    --skip-drift) SKIP_DRIFT=1 ;;
    -h|--help)
      sed -n '2,20p' "$0"
      exit 0
      ;;
    *)
      echo "Unknown option: $arg" >&2
      exit 2
      ;;
  esac
done

# Resolve Java
if [[ -z "${JAVA:-}" ]]; then
  if [[ -n "${TLA_HOME:-}" && -x "$TLA_HOME/jre/bin/java" ]]; then
    JAVA="$TLA_HOME/jre/bin/java"
  else
    JAVA="$(command -v java || true)"
  fi
fi
if [[ -z "$JAVA" || ! -x "$JAVA" ]]; then
  echo "[tla] ERROR: java not found. Set JAVA or TLA_HOME." >&2
  exit 1
fi

# Resolve tla2tools.jar without hardcoded personal paths
if [[ -z "${TLA2TOOLS:-}" ]]; then
  for cand in \
    "${TLA_HOME:-}/tla2tools.jar" \
    "$REPO_ROOT/../lumeworkspace-tla-tools/tla2tools.jar" \
    "$HOME/Projects/lumeworkspace-tla-tools/tla2tools.jar" \
    "$SCRIPT_DIR/.cache/tla2tools.jar"; do
    if [[ -n "$cand" && -f "$cand" ]]; then
      TLA2TOOLS="$cand"
      break
    fi
  done
fi
if [[ -z "${TLA2TOOLS:-}" || ! -f "$TLA2TOOLS" ]]; then
  echo "[tla] ERROR: tla2tools.jar not found." >&2
  echo "  Place tla2tools-${PINNED_VERSION#v}.jar (sha256: $PINNED_SHA256) at one of:" >&2
  echo "    - \$TLA2TOOLS" >&2
  echo "    - \$TLA_HOME/tla2tools.jar" >&2
  echo "    - \$HOME/Projects/lumeworkspace-tla-tools/tla2tools.jar" >&2
  exit 1
fi

# Verify sha256 if shasum/sha256sum is present
ACTUAL_SHA=""
if command -v shasum >/dev/null 2>&1; then
  ACTUAL_SHA="$(shasum -a 256 "$TLA2TOOLS" | awk '{print $1}')"
elif command -v sha256sum >/dev/null 2>&1; then
  ACTUAL_SHA="$(sha256sum "$TLA2TOOLS" | awk '{print $1}')"
fi
if [[ -n "$ACTUAL_SHA" && "$ACTUAL_SHA" != "$PINNED_SHA256" ]]; then
  echo "[tla] WARN: tla2tools.jar sha256=$ACTUAL_SHA differs from pinned $PINNED_VERSION ($PINNED_SHA256)" >&2
fi

WORKERS="${TLA_WORKERS:-auto}"
METADIR="${TLA_METADIR:-$SCRIPT_DIR/build/tlc-states}"
mkdir -p "$METADIR"

if [[ "$SKIP_DRIFT" -eq 0 ]]; then
  echo "[tla] Checking Go/C function drift guard..."
  python3 "$SCRIPT_DIR/test_tla_drift.py"
fi

run_tlc() {
  local cfg="$1"
  local cfg_metadir="$METADIR/$cfg"
  mkdir -p "$cfg_metadir"
  (
    cd "$SCRIPT_DIR"
    "$JAVA" -XX:+UseParallelGC -cp "$TLA2TOOLS" \
      tlc2.TLC -cleanup -metadir "$cfg_metadir" -workers "$WORKERS" \
      -config "${cfg}.cfg" HubSlots.tla 2>&1
  )
}

run_negative() {
  local cfg="$1"
  local expected_inv="$2"
  echo "[tla] Negative check (expect $expected_inv violation): $cfg"
  local out status=0
  out="$(run_tlc "$cfg")" || status=$?
  if [[ "$status" -eq 0 ]]; then
    echo "[tla] FAIL: $cfg unexpectedly PASSED (failed to catch $expected_inv)!" >&2
    printf '%s\n' "$out" | tail -n 20 >&2
    exit 1
  fi
  if ! printf '%s\n' "$out" | grep -q "Invariant ${expected_inv} is violated"; then
    echo "[tla] FAIL: $cfg failed, but did NOT report 'Invariant ${expected_inv} is violated'!" >&2
    printf '%s\n' "$out" | tail -n 30 >&2
    exit 1
  fi
  local summary
  summary="$(printf '%s\n' "$out" | grep -E 'states generated|Finished in' | tr '\n' ' ')"
  echo "  PASS (counterexample confirmed: $expected_inv) — $summary"
}

run_positive() {
  local cfg="$1"
  echo "[tla] Positive exhaustive check: $cfg"
  local out status=0
  out="$(run_tlc "$cfg")" || status=$?
  if [[ "$status" -ne 0 ]] || ! printf '%s\n' "$out" | grep -q "Model checking completed. No error has been found."; then
    echo "[tla] FAIL: $cfg reported an error (exit=$status)!" >&2
    printf '%s\n' "$out" | tail -n 40 >&2
    exit 1
  fi
  local summary
  summary="$(printf '%s\n' "$out" | grep -E 'states generated|The depth of|Finished in' | tr '\n' ' ')"
  echo "  PASS — $summary"
}

# 1. Negative checks (must ALL fail with counterexamples — includes both real pre-fix bugs)
run_negative "HubSlots_BugSetSlotLimitBeforeEvict" "MaxActiveSlotsBound"
run_negative "HubSlots_BugAutoAllowDupReq"         "DeniedPeerNeverGetsSlot"
run_negative "HubSlots_BugAutoAllowInFlightRace"   "DeniedPeerNeverGetsSlot"
run_negative "HubSlots_BugEvictBeforeRelease"      "ReleaseAllPrecedesEvict"
run_negative "HubSlots_BugEvictNewest"             "EvictionPicksOldest"
run_negative "HubSlots_BugIgnoreBaseRev"           "StaleBaseRevNeverWins"
run_negative "HubSlots_BugSingleFenceReclaim"      "DualFenceReclaimSafe"
run_negative "HubSlots_BugNoSlotMu"                "NoDoubleSlotAssignment"
run_negative "HubSlots_BugAdmitDeniedPeer"         "DeniedPeerNeverGetsSlot"

# 2. Positive exhaustive checks (must ALL pass with 0 safety/deadlock/liveness errors)
run_positive "HubSlots_SlotsFifo"
run_positive "HubSlots_DualFence"
if [[ "$QUICK_MODE" -eq 0 ]]; then
  run_positive "HubSlots_ConsentCAS"
  run_positive "HubSlots_Full"
fi

echo "[tla] ALL CHECKS PASSED."
