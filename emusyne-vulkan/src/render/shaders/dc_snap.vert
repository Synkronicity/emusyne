#version 450
layout(location = 0) in vec4 in_pos;
layout(location = 1) in vec4 in_col;
layout(location = 2) in vec3 in_uvw;
layout(location = 3) in vec4 in_off;

layout(location = 0) out vec4 v_col;
layout(location = 1) out vec3 v_uvw;
layout(location = 2) out vec4 v_off;
// flat: its provoking vertex, the triangle's first vertex. The hardware draws translucent
// fragments of equal depth in submission order.
layout(location = 3) flat out uint v_seq;

void main() {
    gl_Position = in_pos;
    v_col = in_col * in_uvw.z;
    v_uvw = in_uvw;
    v_off = in_off;
    v_seq = uint(gl_VertexIndex);
}
