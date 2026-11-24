#version 450
#extension GL_EXT_multiview : enable
// A 2D blit's source pixels, with their own alpha or the one the surface format keeps.
layout(push_constant) uniform Blit { vec2 scale, offset; float alpha; } pc; // alpha < 0: the source's
layout(set = 0, binding = 0) uniform sampler2DArray source;
layout(location = 0) out vec4 out_color;
void main() {
    const vec4 c = texelFetch(source, ivec3(gl_FragCoord.xy * pc.scale + pc.offset, gl_ViewIndex), 0);
    out_color = vec4(c.rgb, pc.alpha < 0.0 ? c.a : pc.alpha);
}
