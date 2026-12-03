#version 450

layout(location = 0) in vec2 source_uv;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform sampler2D world_layer;
layout(set = 0, binding = 1) uniform sampler2D head_layer;

layout(push_constant) uniform WarpPush {
    mat4 render_clip_from_final_ndc;
    vec4 source_rect;
} warp;

vec4 sample_eye(sampler2D layer, vec2 uv) {
    if (!(all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0))))) {
        return vec4(0.0);
    }
    vec2 half_texel = min(0.5 / vec2(textureSize(layer, 0)), 0.5 * warp.source_rect.zw);
    vec2 first = warp.source_rect.xy + half_texel;
    vec2 last = warp.source_rect.xy + warp.source_rect.zw - half_texel;
    return textureLod(layer, clamp(warp.source_rect.xy + uv * warp.source_rect.zw, first, last), 0.0);
}

void main() {
    vec4 clip = warp.render_clip_from_final_ndc * vec4(2.0 * source_uv - 1.0, 0.0, 1.0);
    vec4 world = clip.w > 1e-6 ? sample_eye(world_layer, 0.5 * (clip.xy / clip.w + 1.0)) : vec4(0.0);
    vec4 head = sample_eye(head_layer, source_uv);
    color = vec4(head.rgb + (1.0 - head.a) * world.rgb, 1.0);
}
