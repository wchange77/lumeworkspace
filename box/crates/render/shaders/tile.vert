#version 450

layout(location = 0) in vec3 position;
layout(location = 1) in vec2 tile_uv;
layout(location = 0) out vec2 uv;

layout(push_constant) uniform TilePush {
    mat4 clip_from_world;
    vec4 style;
} tile;

void main() {
    gl_Position = tile.clip_from_world * vec4(position, 1.0);
    uv = tile_uv;
}
