// SPDX-License-Identifier: GPL-3.0-only
#version 450

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
layout(push_constant) uniform TilePush {
    mat4 clip_from_world;
    vec4 style;
} tile;

void main() {
    vec2 edge = min(uv, 1.0 - uv);
    float grid = float(fract(uv.x * 12.0) < 0.04 || fract(uv.y * 7.0) < 0.04);
    float border = 1.0 - smoothstep(0.0, 0.016, min(edge.x, edge.y));
    vec3 base = mix(vec3(0.055, 0.11, 0.17), vec3(0.08, 0.16, 0.22), uv.y);
    vec3 accent = mix(vec3(0.28, 0.43, 0.55), vec3(0.39, 0.84, 0.91), tile.style.x);
    color = vec4(mix(base, accent, max(0.13 * grid, border)), 1.0);
}
