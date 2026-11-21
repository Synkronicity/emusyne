#version 450
layout(location = 0) in vec4 v_col;
layout(location = 1) in vec3 v_uvw;
layout(location = 2) in vec4 v_off;

layout(location = 0) out vec4 o_color;

layout(push_constant) uniform SH { vec4 color; } u;

void main() {
    o_color = u.color;
}
