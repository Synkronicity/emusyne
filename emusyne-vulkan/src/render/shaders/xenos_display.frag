#version 450

// The Xbox 360's scan-out composed on the GPU (xenos_renderer::present), as the machine's own
// scan-out draws it from RAM (xbox360.cpp core::scan_out): the primary surface's pixels (32 bits,
// B, G, R, A in memory, tiled in 32x32 blocks as the GPU's 2D textures are), its window from the
// viewport's start, 1:1 or through the scaler, inside the borders, black round it. The scaler is the
// machine's stand-in: a tent as wide as a source pixel or the ratio, whichever is wider, centred.

// The surface's memory: the GPU's copy of it where the renderer holds one, else RAM's bytes.
layout(set = 0, binding = 0) readonly buffer Source { uint words[]; };
// The display's colour lookup table (present_request::lut): 10-bit red in bits 20-29, green 10-19,
// blue 0-9, by each 8-bit channel; before the scaler.
layout(set = 0, binding = 1) readonly buffer Lut { uint lut[256]; };
// The surface's picture, where the renderer holds one and has not made its bytes yet (p.picture).
layout(set = 0, binding = 2) uniform sampler2D surface_picture;

layout(push_constant) uniform Push {
    uint base;      // the surface's first word in `words`
    uint limit;     // the words there are
    uint pitch;     // the surface's pitch in pixels
    uint x, y;      // the window's place in the surface
    uint view_x, view_y;
    uint avail_w, avail_h; // the window from the viewport's start
    uint pic_x, pic_y, pic_w, pic_h;
    float h_ratio, v_ratio; // 0: 1:1
    uint format;            // 0 ARGB8888, 1 ARGB2101010 (D1GRPH_CONTROL bits 8-10)
    uint picture;           // 0: `words`; else 1, bit 1 the resolve's red and blue swap, bits 2-3 its endian swap
    uint picture_at;        // where the surface begins in the picture: x, y << 16
} p;

layout(location = 0) out vec4 colour;

uint tiled_offset_2d(uint x, uint y, uint pitch, uint log2b) {
    const uint aligned = (pitch + 31u) & ~31u;
    const uint macro = ((x >> 5) + (y >> 5) * (aligned >> 5)) << (log2b + 7u);
    const uint micro = ((x & 7u) + ((y & 6u) << 2)) << log2b;
    const uint offset = macro + ((micro & ~15u) << 1) + (micro & 15u) + ((y & 8u) << (3u + log2b)) + ((y & 1u) << 4);
    return (((offset & ~511u) << 3) + ((offset & 448u) << 2) + (offset & 63u) + ((y & 16u) << 7) +
            (((((y & 8u) >> 2) + (x >> 3)) & 3u) << 6)) >> log2b;
}

// The word a resolve of the picture's texel puts into memory (xenos_resolve.comp's kind 0).
uint picture_word(uint x, uint y) {
    const vec4 t = texelFetch(surface_picture, ivec2(x + (p.picture_at & 0xffffu), y + (p.picture_at >> 16)), 0);
    const uint v = packUnorm4x8((p.picture & 2u) != 0u ? t.bgra : t), mode = p.picture >> 2;
    const uint w = mode == 1u || mode == 2u ? ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu) : v;
    return mode == 2u || mode == 3u ? (w << 16) | (w >> 16) : w;
}

// A source pixel of the window from the viewport's start (each index clamped to the window).
vec3 texel(int sx, int sy) {
    const uint x = p.view_x + uint(clamp(sx, 0, int(p.avail_w) - 1)), y = p.view_y + uint(clamp(sy, 0, int(p.avail_h) - 1));
    uint v;
    if (p.picture != 0u) {
        v = picture_word(p.x + x, p.y + y);
    } else {
        const uint at = p.base + tiled_offset_2d(p.x + x, p.y + y, p.pitch, 2u);
        if (at >= p.limit) return vec3(0.0);
        v = words[at];
    }
    if (p.format == 1u) {
        // ARGB2101010: each 10-bit channel through the table between its two 8-bit entries.
        const uvec3 c = uvec3((v >> 20) & 1023u, (v >> 10) & 1023u, v & 1023u), i = c >> 2u, j = min(i + 1u, uvec3(255u));
        const vec3 f = vec3(c & 3u) / 4.0;
        const vec3 a = vec3(float((lut[i.x] >> 20) & 1023u), float((lut[i.y] >> 10) & 1023u), float(lut[i.z] & 1023u));
        const vec3 b = vec3(float((lut[j.x] >> 20) & 1023u), float((lut[j.y] >> 10) & 1023u), float(lut[j.z] & 1023u));
        return mix(a, b, f) / 1023.0;
    }
    return vec3(float((lut[(v >> 16) & 255u] >> 20) & 1023u), float((lut[(v >> 8) & 255u] >> 10) & 1023u), float(lut[v & 255u] & 1023u)) / 1023.0;
}

// The scaler's taps along one axis for output pixel o: the first source index, how many, the centre
// and the radius (xbox360.cpp scale_axis).
void taps(uint o, float ratio, out int first, out int count, out float centre, out float radius) {
    centre = (float(o) + 0.5) * ratio - 0.5;
    radius = max(1.0, ratio);
    first = int(floor(centre - radius)) + 1;
    count = int(floor(centre + radius)) - first + 1;
}

void main() {
    const uint ox = uint(gl_FragCoord.x), oy = uint(gl_FragCoord.y);
    colour = vec4(0.0, 0.0, 0.0, 1.0);
    if (ox < p.pic_x || oy < p.pic_y || ox >= p.pic_x + p.pic_w || oy >= p.pic_y + p.pic_h || p.avail_w == 0u || p.avail_h == 0u) return;
    const uint px = ox - p.pic_x, py = oy - p.pic_y;
    if (p.h_ratio <= 0.0 || p.v_ratio <= 0.0) {
        // 1:1 from the viewport's start.
        if (px < p.avail_w && py < p.avail_h) colour.rgb = texel(int(px), int(py));
        return;
    }
    int fx, nx, fy, ny;
    float cx, rx, cy, ry;
    taps(px, p.h_ratio, fx, nx, cx, rx);
    taps(py, p.v_ratio, fy, ny, cy, ry);
    vec3 sum = vec3(0.0);
    float total = 0.0;
    for (int j = 0; j < ny; ++j) {
        const float wy = max(0.0, 1.0 - abs(float(fy + j) - cy) / ry);
        if (wy <= 0.0) continue;
        for (int i = 0; i < nx; ++i) {
            const float wx = max(0.0, 1.0 - abs(float(fx + i) - cx) / rx);
            if (wx <= 0.0) continue;
            sum += wx * wy * texel(fx + i, fy + j);
            total += wx * wy;
        }
    }
    if (total > 0.0) colour.rgb = sum / total;
}
