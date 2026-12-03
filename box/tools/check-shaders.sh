#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail

if [[ $# -lt 1 || $# -gt 2 || ${2:---vulkan} != --vulkan ]]; then
    echo "Usage $0 OUTPUT_DIRECTORY [--vulkan]" >&2
    exit 2
fi
shaders="$(cd "$(dirname "$0")/../crates/render/shaders" && pwd)"
out="$1"
mkdir -p "$out"
for pass in tile warp; do
    glslangValidator --target-env vulkan1.1 -V -l -o "$out/$pass-linked.spv" \
        "$shaders/$pass.vert" "$shaders/$pass.frag"
    for stage in vert frag; do
        name="$pass.$stage"
        glslangValidator --target-env vulkan1.1 -V -o "$out/$name.spv" "$shaders/$name"
        spirv-val --target-env vulkan1.1 "$out/$name.spv"
        spirv-dis "$out/$name.spv" -o "$out/$name.spvasm"
    done
done

require() { grep -Fq "$2" "$out/$1.spvasm"; }
require tile.vert 'OpDecorate %position Location 0'
require tile.vert 'OpDecorate %tile_uv Location 1'
require warp.vert 'OpDecorate %display_ndc Location 0'
require warp.vert 'OpDecorate %optical_uv Location 1'
for shader in tile.vert tile.frag; do
    require "$shader" 'OpMemberDecorate %TilePush 0 ColMajor'
    require "$shader" 'OpMemberDecorate %TilePush 0 MatrixStride 16'
    require "$shader" 'OpMemberDecorate %TilePush 0 Offset 0'
    require "$shader" 'OpMemberDecorate %TilePush 1 Offset 64'
done
require tile.frag 'OpDecorate %video DescriptorSet 0'
require tile.frag 'OpDecorate %video Binding 0'
require warp.frag 'OpMemberDecorate %WarpPush 0 ColMajor'
require warp.frag 'OpMemberDecorate %WarpPush 0 MatrixStride 16'
require warp.frag 'OpMemberDecorate %WarpPush 0 Offset 0'
require warp.frag 'OpMemberDecorate %WarpPush 1 Offset 64'
require warp.frag 'OpDecorate %world_layer DescriptorSet 0'
require warp.frag 'OpDecorate %world_layer Binding 0'
require warp.frag 'OpDecorate %head_layer DescriptorSet 0'
require warp.frag 'OpDecorate %head_layer Binding 1'
echo "Shader linkage, SPIR-V validation and layout checks passed."
if [[ ${2:-} == --vulkan ]]; then
    repo="$(cd "$(dirname "$0")/../.." && pwd)"
    read -ra vulkan_flags <<< "$(pkg-config --cflags --libs vulkan)"
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror \
        -I"$repo/box/include" -I"$repo/rtc/include" \
        "$repo/box/tools/check-vulkan.c" -o "$out/check-vulkan" "${vulkan_flags[@]}"
    "$out/check-vulkan" "$out"/{tile.vert,tile.frag,warp.vert,warp.frag}.spv
fi
