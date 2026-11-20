#version 450
// COLOR_CLEAR_VALUE
layout(push_constant) uniform Clear { vec4 colour; } pc;
layout(location = 0) out vec4 out_color;
void main() { out_color = pc.colour; }
