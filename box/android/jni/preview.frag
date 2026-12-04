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
    float border = 1.0 - smoothstep(0.0, 0.004, min(edge.x, edge.y));
    vec3 base = vec3(0.012, 0.015, 0.020);
    vec3 accent = mix(vec3(0.14, 0.20, 0.28), vec3(0.26, 0.56, 0.68), tile.style.x);
    color = vec4(mix(base, accent, 0.55 * border), 1.0);
}
