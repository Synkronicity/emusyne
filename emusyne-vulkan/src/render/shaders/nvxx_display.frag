#version 450

// The Xbox's display: the scanned memory, then the video overlay over it, then the DAC's gamma
// ramp over both.

layout(set=0,binding=0) uniform sampler2D target;
layout(std430,set=0,binding=1) readonly buffer Scanned { uint memory[]; };
layout(std430,set=0,binding=2) readonly buffer Overlay { uint overlay[]; };

layout(push_constant) uniform Display {
    uint source;
    uint target_w, target_h;
    uint quantize;       // its surface format (colour bits 3:0)
    uint dither;
    uint memory_format;  // 32 X8R8G8B8, 16 R5G6B5, 15 X1R5G5B5
    uint memory_stride;
    uint overlay_flags;
    uint out_x, out_y, out_w, out_h;
    uint key;
    uint source_stride, source_bytes, source_offset;
    uint sixths, target_sixths;
    uint ramp_offset;
    uint layer;
    int layer_x, layer_y;
} p;

layout(location=0) out vec4 color;

// A 5- or 6-bit level widened to 8 bits, as the scanout does.
uint widen(uint c, uint bits) { return (c << (8u - bits)) | (c >> (2u * bits - 8u)); }

uint level(uint v, uint maximum, uint cell) {
    if (cell == 16u) return (v * maximum + 127u) / 255u;
    return min(maximum, (v * maximum * 32u + (2u * cell + 1u) * 255u) / (255u * 32u));
}
const uint bayer[16] = uint[16](0u, 8u, 2u, 10u, 12u, 4u, 14u, 6u, 3u, 11u, 1u, 9u, 15u, 7u, 13u, 5u);

// ITU-R BT.601 or BT.709, studio swing, to full-range RGB in 8.8 fixed point.
uvec3 rgb_of(int y, int u, int v, bool bt709) {
    int c = 298 * (y - 16), d = u - 128, e = v - 128;
    int r = bt709 ? c + 459 * e : c + 409 * e;
    int g = bt709 ? c - 55 * d - 136 * e : c - 100 * d - 208 * e;
    int b = bt709 ? c + 541 * d : c + 516 * d;
    return uvec3(clamp((ivec3(r, g, b) + 128) >> 8, 0, 255));
}

void main() {
    uvec2 pixel = uvec2(gl_FragCoord.xy), at = (pixel * 12u + 6u) / (2u * p.sixths);
    uvec3 rgb = uvec3(0u);
    const ivec2 origin = ivec2(p.layer_x, p.layer_y);
    const ivec2 t = ivec2(at) - origin;
    const bool inside = t.x >= 0 && t.y >= 0 && uint(t.x) < p.target_w && uint(t.y) < p.target_h;
    if (p.layer != 0u && !inside) discard;
    if (p.source == 1u && inside) {
        const ivec2 texel = (ivec2(pixel * 2u + 1u) * 3 - origin * int(p.sixths)) * int(p.target_sixths) / (6 * int(p.sixths));
        rgb = uvec3(round(texelFetch(target, texel, 0).rgb * 255.0));
        uint colour = p.quantize & 15u;
        if (colour >= 1u && colour <= 3u) {
            uint cell = p.dither != 0u ? bayer[(uint(t.y) & 3u) * 4u + (uint(t.x) & 3u)] : 16u;
            uint green = colour == 3u ? 63u : 31u;
            rgb = uvec3(widen(level(rgb.r, 31u, cell), 5u), widen(level(rgb.g, green, cell), colour == 3u ? 6u : 5u),
                        widen(level(rgb.b, 31u, cell), 5u));
        }
    } else if (p.source == 2u) {
        if (p.memory_format == 32u) {
            uint word = memory[(at.y * p.memory_stride >> 2) + at.x];
            rgb = uvec3((word >> 16) & 255u, (word >> 8) & 255u, word & 255u);
        } else {
            uint offset = at.y * p.memory_stride + at.x * 2u;
            uint word = memory[offset >> 2];
            uint v = (offset & 2u) != 0u ? word >> 16 : word & 0xffffu;
            rgb = p.memory_format == 16u
                ? uvec3(widen(v >> 11, 5u), widen((v >> 5) & 63u, 6u), widen(v & 31u, 5u))
                : uvec3(widen((v >> 10) & 31u, 5u), widen((v >> 5) & 31u, 5u), widen(v & 31u, 5u));
        }
    }
    // Each overlay pixel, with the colour key, only where the scan shows the key's colour.
    uint x = at.x - p.out_x, y = at.y - p.out_y;
    if ((p.overlay_flags & 1u) != 0u && x < p.out_w && y < p.out_h &&
        ((p.overlay_flags & 4u) == 0u || (rgb.r << 16 | rgb.g << 8 | rgb.b) == p.key)) {
        uint column = overlay[x], row = overlay[p.out_w + y];
        uint offset = row * p.source_stride + (column & ~1u) * 2u;
        if (offset + 4u <= p.source_bytes) {
            uint word = p.source_offset + (offset >> 2), shift = (offset & 3u) * 8u;
            uint pair = shift == 0u ? overlay[word] : (overlay[word] >> shift) | (overlay[word + 1u] << (32u - shift));
            uint b0 = pair & 255u, b1 = (pair >> 8) & 255u, b2 = (pair >> 16) & 255u, b3 = pair >> 24;
            bool yuyv = (p.overlay_flags & 2u) != 0u;
            int y0 = int(yuyv ? b0 : b1), u = int(yuyv ? b1 : b0), y1 = int(yuyv ? b2 : b3), v = int(yuyv ? b3 : b2);
            rgb = rgb_of((column & 1u) != 0u ? y1 : y0, u, v, (p.overlay_flags & 8u) != 0u);
        }
    }
    // The DAC's ramp over everything the scan shows, each component through its own column.
    if ((p.overlay_flags & 16u) != 0u)
        rgb = uvec3(overlay[p.ramp_offset + rgb.r] & 255u, (overlay[p.ramp_offset + rgb.g] >> 8) & 255u,
                    (overlay[p.ramp_offset + rgb.b] >> 16) & 255u);
    color = vec4(vec3(rgb) / 255.0, 1.0);
}
