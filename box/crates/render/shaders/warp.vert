#version 450

layout(location = 0) in vec2 display_ndc;
layout(location = 1) in vec2 optical_uv;
layout(location = 0) out vec2 source_uv;

void main() {
    gl_Position = vec4(display_ndc, 0.0, 1.0);
    source_uv = optical_uv;
}
