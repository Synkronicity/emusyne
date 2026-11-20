#version 450
layout(location = 0) in vec4 v_col;
layout(location = 1) in vec3 v_uvw;
layout(location = 2) in vec4 v_off;

layout(location = 0) out vec4 o_color;

float dc_depth(float invw) { return log2(1.0 + max(100000.0 * invw, -0.999999)) / 34.0; }

void main() {
    o_color = vec4(0.0);
    gl_FragDepth = dc_depth(v_uvw.z);
}
