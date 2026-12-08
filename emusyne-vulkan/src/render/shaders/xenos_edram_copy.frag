#version 450
// Variants by define: DEPTH (depth and stencil, else colour) and MS (multisampled, each sample from
// the source's same sample, else one sample).
#if DEPTH
#extension GL_ARB_shader_stencil_export : require
#endif

// An EDRAM copy by drawing (xenos_edram_copy.vert): each pixel (each sample) of a region of the
// destination target from the source target's pixel the tiles' places give, exactly: depth as its
// float, stencil exported, colour as its value.
#if MS
#define SOURCE sampler2DMS
#define USOURCE usampler2DMS
#define SAMPLE gl_SampleID
#else
#define SOURCE sampler2D
#define USOURCE usampler2D
#define SAMPLE 0
#endif

layout(set = 0, binding = 0) uniform SOURCE source;
#if DEPTH
layout(set = 0, binding = 1) uniform USOURCE source_stencil;
#else
layout(location = 0) out vec4 colour;
#endif
layout(location = 0) flat in ivec2 offset;

void main() {
    const ivec2 at = ivec2(floor(gl_FragCoord.xy)) + offset;
#if DEPTH
    gl_FragDepth = texelFetch(source, at, SAMPLE).r;
    gl_FragStencilRefARB = int(texelFetch(source_stencil, at, SAMPLE).r);
#else
    colour = texelFetch(source, at, SAMPLE);
#endif
}
