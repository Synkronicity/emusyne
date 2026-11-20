#version 450

layout(location = 0) in vec4 in_position;
layout(location = 1) in vec4 in_color;
layout(location = 2) in vec3 in_stq;
layout(location = 3) in float in_fog;
layout(location = 4) in float in_depth_oow;
layout(location = 0) noperspective out vec4 color;
layout(location = 1) noperspective out vec3 stq;
layout(location = 2) noperspective out float fog;
layout(location = 3) noperspective out float depth_oow;

void main() {
    gl_Position = in_position;
    color = in_color;
    stq = in_stq;
    fog = in_fog;
    depth_oow = in_depth_oow;
}
