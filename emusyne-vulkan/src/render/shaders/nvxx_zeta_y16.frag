#version 450
#extension GL_EXT_multiview : enable
// A zeta buffer read as a linear Y16 texture at its own pitch: each Z24S8 or F24S8 word (Z in bits 31:8,
// stencil in 7:0) is two texels, its low half then its high half, at the render scale. Scaled, a pixel lands
// on either texel of a word wherever the game's mapping picked one at the console's size (Midtown Madness 3
// reads the high half, two texels a pixel), so there both texels are the high half, the depth's top 16 bits.
layout(constant_id = 0) const bool FLOATING = false;
layout(set = 3, binding = 0) uniform sampler2DArray depth_image;
layout(set = 3, binding = 1) uniform usampler2DArray stencil_image;
layout(push_constant) uniform Zeta { uint argb; uint scaled; } pc;
layout(location = 0) out vec4 out_color;
void main() {
    const ivec2 texel = ivec2(gl_FragCoord.xy);
    const ivec3 at = ivec3(texel.x >> 1, texel.y, gl_ViewIndex);
    const float depth = clamp(texelFetch(depth_image, at, 0).r, 0.0, 1.0);
    const uint z = FLOATING ? floatBitsToUint(depth * 1e30) >> 7 : uint(round(depth * 16777215.0));
    const uint word = (z << 8) | (texelFetch(stencil_image, at, 0).r & 0xffu);
    out_color = vec4(float((texel.x & 1) != 0 || pc.scaled != 0u ? word >> 16 : word & 0xffffu) / 65535.0);
}
