#version 450
#extension GL_EXT_multiview : enable
// A zeta buffer whose number format changed under it (CONTROL0 Z_FORMAT): the depth whose bits are those of the old format's,
// fixed point or float (NVxx::stored_depth, clear_depth). The memory's bits stay on the card; ours are an image a format.
layout(constant_id = 0) const bool FLOATING = false; // the old format
layout(constant_id = 1) const bool Z16 = false;
layout(set = 3, binding = 0) uniform sampler2DArray depth_image;
void main() {
    const float depth = clamp(texelFetch(depth_image, ivec3(gl_FragCoord.xy, gl_ViewIndex), 0).r, 0.0, 1.0);
    const float most = Z16 ? 65535.0 : 16777215.0;
    if (FLOATING) {
        const uint single = floatBitsToUint(depth * (Z16 ? 511.9375 : 1e30));
        const uint bits = Z16 ? (single < 0x3c000000u ? 0u : min((single - 0x3c000000u) >> 11, 0xffffu)) : min(single >> 7, 0xffffffu);
        gl_FragDepth = float(bits) / most;
    } else {
        const uint bits = uint(round(depth * most));
        if (Z16) gl_FragDepth = bits == 0u ? 0.0 : uintBitsToFloat((bits << 11) + 0x3c000000u) / 511.9375;
        else gl_FragDepth = bits >= floatBitsToUint(1e30) >> 7 ? 1.0 : uintBitsToFloat(bits << 7) / 1e30;
    }
}
