#version 450
#extension GL_EXT_multiview : enable
// A zeta buffer in memory holds the Z24S8 or F24S8 word (Z in bits 31:8, stencil in 7:0).
layout(constant_id = 0) const bool FLOATING = false;
layout(set = 3, binding = 0) uniform sampler2DArray depth_image;
layout(set = 3, binding = 1) uniform usampler2DArray stencil_image;
layout(push_constant) uniform Zeta { uint argb; } pc;
layout(location = 0) out vec4 out_color;
void main() {
    const ivec3 at = ivec3(gl_FragCoord.xy, gl_ViewIndex);
    const float depth = clamp(texelFetch(depth_image, at, 0).r, 0.0, 1.0);
    const uint z = FLOATING ? floatBitsToUint(depth * 1e30) >> 7 : uint(round(depth * 16777215.0));
    const uint word = (z << 8) | (texelFetch(stencil_image, at, 0).r & 0xffu);
    const vec4 bytes = vec4(uvec4(word, word >> 8, word >> 16, word >> 24) & 0xffu) / 255.0;
    out_color = pc.argb != 0u ? bytes.bgra : bytes;
}
