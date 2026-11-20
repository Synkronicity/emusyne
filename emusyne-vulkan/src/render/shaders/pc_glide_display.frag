#version 450

layout(set = 0, binding = 0) uniform sampler2D framebuffer;
layout(std140, set = 0, binding = 1) uniform GammaRamp {
    uvec4 entries[64];
} ramp;
layout(location = 0) out vec4 output_color;

float display_channel(float value) {
    uint index = uint(round(value * 255.0));
    return float(ramp.entries[index >> 2][index & 3]) / 255.0;
}

void main() {
    // The display ramp operates on the completed, quantized framebuffer, after guest blending.
    vec4 color = texelFetch(framebuffer, ivec2(gl_FragCoord.xy), 0);
    output_color = vec4(display_channel(color.r), display_channel(color.g),
                        display_channel(color.b), color.a);
}
