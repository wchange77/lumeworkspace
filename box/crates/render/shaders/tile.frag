#version 450

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform sampler2D video;

layout(push_constant) uniform TilePush {
    mat4 clip_from_world;
    vec4 style;
} tile;

void main() {
    vec4 texel = texture(video, uv);
    vec2 edge_px = min(uv, 1.0 - uv) / max(fwidth(uv), vec2(1e-6));
    float edge = min(edge_px.x, edge_px.y);
    float alpha = texel.a * smoothstep(0.0, 1.0, edge);
    float cue = clamp(tile.style.x, 0.0, 1.0) * 0.24 * (1.0 - smoothstep(1.0, 2.5, edge));
    color = vec4(mix(texel.rgb, vec3(0.48, 0.75, 1.0), cue) * alpha, alpha);
}
