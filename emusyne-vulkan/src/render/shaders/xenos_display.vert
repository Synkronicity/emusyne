#version 450

// The scan-out's picture (xenos_display.frag): one triangle over the whole display image.
void main() {
    const vec2 at = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(at * 2.0 - 1.0, 0.0, 1.0);
}
