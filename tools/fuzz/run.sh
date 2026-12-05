#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
#
# Run LumeWorkspace libFuzzer harnesses against isolated working copies of the
# seed corpora under tools/fuzz/corpus/. Never mutates tracked seed files.
#
# Usage:
#   tools/fuzz/run.sh [--bin-dir DIR] [--work DIR] [--seconds S] [--parallel N] [--only NAME]
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/../.." && pwd)

BIN_DIR="$REPO_ROOT/build/fuzz"
WORK_DIR=""
SECONDS_PER_TARGET=600
PARALLEL=1
ONLY=""
MAX_LEN=8192
RSS_LIMIT_MB=1024

while (( $# )); do
  case "$1" in
    --bin-dir)
      BIN_DIR="${2:?missing value for --bin-dir}"
      shift 2
      ;;
    --work)
      WORK_DIR="${2:?missing value for --work}"
      shift 2
      ;;
    --seconds)
      SECONDS_PER_TARGET="${2:?missing value for --seconds}"
      shift 2
      ;;
    --parallel)
      PARALLEL="${2:?missing value for --parallel}"
      shift 2
      ;;
    --max-len)
      MAX_LEN="${2:?missing value for --max-len}"
      shift 2
      ;;
    --only)
      ONLY="${2:?missing value for --only}"
      shift 2
      ;;
    -h|--help)
      sed -n '2,9p' "$0"
      exit 0
      ;;
    *)
      echo "run.sh: unknown option: $1" >&2
      exit 2
      ;;
  esac
done

if [[ -z "$WORK_DIR" ]]; then
  WORK_DIR="$BIN_DIR/run"
fi

TARGETS=(
  fuzz_lau1_annexb
  fuzz_miracast_mice
  fuzz_miracast_rtsp_wfd
  fuzz_miracast_mpegts
  fuzz_stream_dlna_url
  fuzz_airplay_media
  fuzz_offline_mdns
  fuzz_control_ndjson
)

SELECTED=()
for t in "${TARGETS[@]}"; do
  if [[ -z "$ONLY" || "$ONLY" == "$t" ]]; then
    if [[ ! -x "$BIN_DIR/$t" ]]; then
      echo "run.sh: missing fuzz binary $BIN_DIR/$t (run tools/fuzz/build.sh first)" >&2
      exit 1
    fi
    SELECTED+=("$t")
  fi
done

if (( ${#SELECTED[@]} == 0 )); then
  echo "run.sh: no matching target for --only '$ONLY'" >&2
  exit 2
fi

mkdir -p "$WORK_DIR"

export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1:allocator_may_return_null=1:quarantine_size_mb=64}"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}"

run_one() {
  local t="$1"
  local wdir="$WORK_DIR/$t"
  local cdir="$wdir/corpus"
  local adir="$wdir/artifacts"
  local logf="$wdir/fuzz.log"
  mkdir -p "$cdir" "$adir"

  if [[ -d "$SCRIPT_DIR/corpus/$t" ]]; then
    cp -n "$SCRIPT_DIR/corpus/$t"/* "$cdir/" 2>/dev/null || true
  fi

  local t_max_len="$MAX_LEN"
  if [[ "$t" == "fuzz_miracast_mpegts" || "$t" == "fuzz_stream_dlna_url" ]]; then
    if (( t_max_len < 16384 )); then
      t_max_len=16384
    fi
  fi

  echo "[fuzz-run] starting $t (${SECONDS_PER_TARGET}s, max_len=$t_max_len)"
  if "$BIN_DIR/$t" \
      -max_total_time="$SECONDS_PER_TARGET" \
      -max_len="$t_max_len" \
      -rss_limit_mb="$RSS_LIMIT_MB" \
      -use_value_profile=1 \
      -timeout=10 \
      -print_final_stats=1 \
      -artifact_prefix="$adir/" \
      "$cdir" >"$logf" 2>&1; then
    local stats
    stats=$(grep -E "stat::number_of_executed_units|stat::average_exec_per_sec|Done .* runs|cov: .* ft:" "$logf" | tail -n 4 | tr '\n' ' ')
    echo "[fuzz-run] PASS $t | $stats"
    return 0
  else
    local rc=$?
    echo "[fuzz-run] FAIL $t (exit $rc) — log: $logf" >&2
    tail -n 25 "$logf" >&2
    return "$rc"
  fi
}

FAILS=0
PIDS=()
NAMES=()

for t in "${SELECTED[@]}"; do
  run_one "$t" &
  PIDS+=("$!")
  NAMES+=("$t")
  while (( ${#PIDS[@]} >= PARALLEL )); do
    if ! wait "${PIDS[0]}"; then
      FAILS=$((FAILS + 1))
    fi
    PIDS=("${PIDS[@]:1}")
    NAMES=("${NAMES[@]:1}")
  done
done

for idx in "${!PIDS[@]}"; do
  if ! wait "${PIDS[$idx]}"; then
    FAILS=$((FAILS + 1))
  fi
done

echo "[fuzz-run] finished ${#SELECTED[@]} harness(es), failures=$FAILS"
exit "$FAILS"
