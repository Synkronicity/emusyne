#version 450
#extension GL_EXT_multiview : enable
// Colour drawn over a zeta buffer's memory, as the zeta buffer reads it:
// the A8R8G8B8 word is Z24S8, or F24S8, whose depths are singles without their last seven bits: 1e30's is
// the greatest (NVxx::clear_depth).
layout(constant_id = 0) const bool FLOATING = false;
layout(push_constant) uniform Zeta { uint mode, bit; } pc;
layout(set = 3, binding = 0) uniform sampler2DArray colour_image;
void main() {
    const uvec4 c = uvec4(round(texelFetch(colour_image, ivec3(gl_FragCoord.xy, gl_ViewIndex), 0) * 255.0));
    const uint word = c.a << 24 | c.r << 16 | c.g << 8 | c.b;
    const uint z = word >> 8;
    if (pc.mode == 0u)
        gl_FragDepth = !FLOATING ? float(z) / 16777215.0 : z >= floatBitsToUint(1e30) >> 7 ? 1.0 : uintBitsToFloat(z << 7) / 1e30;
    else if (((word >> pc.bit) & 1u) == 0u) discard;
}
