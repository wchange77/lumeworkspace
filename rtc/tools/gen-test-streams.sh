#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Generates clean, synthetic low-latency H.264/H.265 test bitstreams with
# ffmpeg (testsrc2 pattern; no recorded content). Settings mirror the sender
# profile in ADR-001 A3: no B-frames, zero-latency tuning, CBR, SPS/PPS(/VPS)
# repeated before every IDR so a stream can be entered at any key frame.
#
# usage: gen-test-streams.sh OUT_DIR [SECONDS]
#   OUT_DIR/focus_1080p60.h264  OUT_DIR/periph_720p15.h264
#   OUT_DIR/focus_1080p60.h265  OUT_DIR/periph_720p15.h265
set -euo pipefail
out=${1:?usage: gen-test-streams.sh OUT_DIR [SECONDS]}
secs=${2:-30}
mkdir -p "$out"

gen() { # name size fps kbps codec
  local name=$1 size=$2 fps=$3 kbps=$4 codec=$5 gop=$(( $3 * 2 ))
  local src=(-f lavfi -i "testsrc2=size=${size}:rate=${fps}" -t "$secs" -pix_fmt yuv420p)
  local rc=(-b:v "${kbps}k" -maxrate "${kbps}k" -bufsize "$(( kbps / fps ))k")
  if [[ $codec == h264 ]]; then
    ffmpeg -hide_banner -loglevel error -y "${src[@]}" -c:v libx264 -preset veryfast -tune zerolatency \
      -profile:v high -bf 0 -g "$gop" -keyint_min "$gop" -sc_threshold 0 "${rc[@]}" \
      -x264-params repeat-headers=1:aud=1 -f h264 "$out/$name.h264"
  else
    ffmpeg -hide_banner -loglevel error -y "${src[@]}" -c:v libx265 -preset ultrafast -tune zerolatency \
      "${rc[@]}" -x265-params "log-level=error:bframes=0:open-gop=0:keyint=${gop}:min-keyint=${gop}:scenecut=0:repeat-headers=1:aud=1" \
      -f hevc "$out/$name.h265"
  fi
}

for codec in h264 h265; do
  gen focus_1080p60 1920x1080 60 10000 "$codec"
  gen periph_720p15 1280x720 15 2000 "$codec"
done
ls -l "$out"
