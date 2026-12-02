#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Runs the rtc/ acceptance benchmarks on the target box (RK3566, Linux ARM64).
#
# usage: box-bench.sh BUILD_DIR STREAMS_DIR OUT_DIR [SOAK_MINUTES]
#   BUILD_DIR    cmake build of rtc/ configured with -DLUME_RTC_WITH_RKMPP=ON
#   STREAMS_DIR  output of gen-test-streams.sh (recorded streams with the same
#                names work too)
#   OUT_DIR      results: env.txt, vulkan.txt, <scenario>.txt/.jsonl
#
# Raw results can identify the board; keep them on the box and copy only the
# summary numbers into rtc/BENCHMARKS.md. Nothing here changes system settings.
set -uo pipefail
build=${1:?usage: box-bench.sh BUILD_DIR STREAMS_DIR OUT_DIR [SOAK_MINUTES]}
streams=${2:?}
out=${3:?}
soak_min=${4:-30}
st="$build/lume-rtc-selftest"
[[ -x $st ]] || { echo "box-bench: $st not found" >&2; exit 2; }
mkdir -p "$out"

{
  uname -srm
  grep -m1 -E 'model name|Hardware' /proc/cpuinfo || true
  echo "cpus: $(nproc)"
  echo "governor: $(cat /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor 2>/dev/null | sort -u | tr '\n' ' ')"
  ls -l /dev/mpp_service /dev/dri 2>/dev/null || true
} > "$out/env.txt"

# A2 decision input: which zero-copy import path the box's Vulkan driver allows.
if command -v vulkaninfo >/dev/null; then
  vulkaninfo 2>/dev/null | grep -E 'deviceName|driverName|apiVersion|samplerYcbcrConversion|VK_EXT_external_memory_dma_buf|VK_EXT_image_drm_format_modifier|VK_KHR_external_memory_fd|VK_KHR_sampler_ycbcr_conversion' \
    | sort -u > "$out/vulkan.txt"
else
  echo "vulkaninfo not installed" > "$out/vulkan.txt"
fi

fail=0
run() { # name args...
  local name=$1; shift
  echo "== $name"
  "$st" --backend rkmpp --gates --json "$out/$name.jsonl" "$@" 2>&1 | tee "$out/$name.txt" || fail=1
}

for codec in h264 h265; do
  run "focus_$codec" --codec "$codec" --scenario focus --duration-s 120 \
      --focus-file "$streams/focus_1080p60.$codec"
done
run resume_local --codec h264 --scenario resume --duration-s 120 --idr-delay-ms 0 \
    --focus-file "$streams/focus_1080p60.h264"
run resume_lan40 --codec h264 --scenario resume --duration-s 120 --idr-delay-ms 40 \
    --focus-file "$streams/focus_1080p60.h264"
run "soak_${soak_min}min" --codec h264 --scenario soak --duration-s $((soak_min * 60)) \
    --focus-file "$streams/focus_1080p60.h264" --peripheral-file "$streams/periph_720p15.h264"

echo "box-bench: results in $out ($([[ $fail == 0 ]] && echo 'all gates passed' || echo 'SOME GATES FAILED'))"
exit $fail
