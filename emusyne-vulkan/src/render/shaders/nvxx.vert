#version 450
#extension GL_EXT_spirv_intrinsics : require
#ifdef NVXX_STEREO
#extension GL_EXT_multiview : require
#endif

// IEEE arithmetic, not Metal's fast math: a pass drawn over another at LEQUAL, depth not written,
// must land on the depth the first left. With fast math the pipelines placed some of the same
// triangles' depth apart.

spirv_execution_mode(capabilities = [4466], 4461, 32); // SignedZeroInfNanPreserve, 32-bit floats

// The card rasterises the transform's positions as they are, x and y in pixels and z in depth units,
// and takes w only to make what it interpolates perspective-correct. So the position goes to the host
// as it is, w 1, or -1 behind the eye for the host to clip as before (a corner's scale moves no clip,
// its sign does), and the values go divided by w with 1/w, across the screen, for the fragment stage
// to divide back (nvxx.frag). Through w the host's divide put one depth an ulp apart at different w:
// Battlefront II's water lost its reflection in blotches, Shenmue II's clouds triangles.
layout(location=0) noperspective out vec4 v_diffuse;
layout(location=1) noperspective out vec4 v_specular;
layout(location=2) noperspective out vec4 v_fog;
layout(location=3) noperspective out vec4 v_tex0;
layout(location=4) noperspective out vec4 v_tex1;
layout(location=5) noperspective out vec4 v_tex2;
layout(location=6) noperspective out vec4 v_tex3;
layout(location=7) noperspective out float v_q;
// The colours a flat face takes, from its provoking vertex.
layout(location=8) flat out vec4 v_diffuse_flat;
layout(location=9) flat out vec4 v_specular_flat;
layout(location=10) noperspective out float v_line;
#if defined(NVXX_EYE_CUT) || defined(NVXX_W_PLANE)
out gl_PerVertex { vec4 gl_Position; float gl_PointSize; float gl_ClipDistance[1]; };
#endif
// The position the same in every pipeline, to the bit: a light pass at EQUAL has to land on the depth of the first pass, and a
// corner almost on the eye's plane lies millions of pixels out, where one rounding apart moves its whole triangle's depth
// (Doom 3's floor on Intel, a wedge of it unlit).
invariant gl_Position;
// How far a scaled target's corner on the first pixel's centre was moved to the edge (below), for the fragment
// stage's check of a draw that reads the pixel it draws.
layout(location=12) noperspective out vec2 v_snap;
#ifdef NVXX_W_PLANE
// The vertex's place on the screen (NDC) times w, and w, for the fragment stage's w-buffer depth (nvxx.frag pixel_w).
layout(location=11) out vec3 v_plane;
#endif

layout(push_constant) uniform Push {
    vec2 surface_size;
    uint state_index;
    float depth_scale;
    uint vertex_base;
    float depth_bias, clip_min, clip_max, depth_factor;
    uint flags;
    float point_size, line_width;
#ifdef NVXX_STEREO
    uint target_key;
    float eye_shift, convergence;
#endif
    layout(offset = 60) float depth_rcp; // 1 / depth_scale, rounded once
    layout(offset = 96) float edge_half; // above 1x, half the image's pixels in one of the card's
    uint pass_sizes[4]; // the pictures a pass reads (pass_coordinates)
#ifdef NVXX_CYLINDER_WRAP
    // The draw's cylinder-wrapped coordinates, 4 bits a stage (s, t, r, q), and its first index.
    layout(offset = 72) uint wrap;
    uint wrap_first;
#endif
} pc;

layout(set=1,binding=6) readonly buffer Transformed { vec4 transformed[]; };
layout(set=1,binding=7) readonly buffer LineSegments { uvec2 segments[]; };
#ifdef NVXX_CYLINDER_WRAP
layout(set=1,binding=12) readonly buffer Indices { uint indices[]; };
#endif

// A pass that draws one picture from another above 1x: a glow's, a scene's copy, a step of a water's ripples. It keeps the
// title's coordinates, which put each read where the card's is, but for two that read a whole picture into a whole target:
// - One that shrinks it, a glow's. Its reads, each a blend of 2x2 a texel from the next, tile 4x4 on the card; as far apart
//   but each as many times narrower they left gaps, and the picture came out four times over (Splinter Cell: Double Agent's
//   lamps). Its steps, and its half pixel where its rectangle begins at one (Direct3D's 0.5), are the image's instead. Not
//   one through mipmaps: it reads the level of its own size, whose texels lie as far apart as its pixels (Yager's water).
// - Any other. It is laid from edge to edge: at a fractional scale the image is rounded to whole pixels, 277 for 128 at
//   13/6, and by the card's pixels each pass over its own last picture slid it a little more. Its steps stay the card's:
//   ripples smoothed by neighbors nearer than those they are pushed by grew into lines (Morrowind). One texel for pixel
//   through the nearest filter moves by the whole texels the card moves it by: Links 2004 takes the slope of its water
//   from reads 0.05 of a texel before a pixel and 0.15 past it, two texels on the card and one in a finer image. So does
//   one that ends up to a texel past the picture or short of it, while the card's pixel centers still pick each its own
//   texel: Silent Hill 2's pause copies its last frame each frame with coordinates 0 to 641 over 640, King Kong its picture
//   with 0 to 640 over 639.5.
struct screen_pass { bool is; vec2 corner, end, e1; uint other; float area; };
vec4 pass_coordinates(screen_pass p, uint at, vec2 xy, vec2 from, uint stage) {
    const uint first = uint(pc.line_width) * 9u;
    const vec4 here = transformed[at + 4u + stage];
    const vec2 t0 = transformed[first + 4u + stage].xy, d1 = transformed[first + 9u + 4u + stage].xy - t0;
    const vec2 e2 = transformed[first + p.other * 9u].xy - transformed[first].xy;
    const vec2 d2 = transformed[first + p.other * 9u + 4u + stage].xy - t0;
    const vec2 gx = (d1 * e2.y - d2 * p.e1.y) / p.area, gy = (d2 * p.e1.x - d1 * e2.x) / p.area;
    const vec2 by = xy - from;
    vec2 t = here.xy + gx * by.x + gy * by.y;
    // pass_sizes: the picture's width, height, its texels the coordinate's units or not (bit 31), the nearest filter (bit
    // 15) and mipmaps (bit 14); 0 for a stage that reads no render target, or one kept at the console's size.
    const uint size = pc.pass_sizes[stage];
    const vec2 slope = vec2(gx.x, gy.y);
    if (size == 0u || any(lessThanEqual(slope, vec2(0.0))) || abs(gx.y) + abs(gy.x) > 1e-7) return vec4(t, here.zw);
    const vec2 texels = vec2(size & 0x3fffu, (size >> 16) & 0x3fffu);
    const vec2 unit = (size & 0x80000000u) != 0u ? vec2(1.0) : 1.0 / texels;
    const bool nearest = (size & 0x8000u) != 0u, levels = (size & 0x4000u) != 0u;
    // The target's own pixels: at a fractional scale surface_size is its whole image over the scale, 127.85 for 128.
    const vec2 console = round(pc.surface_size);
    const vec2 over = slope * console / unit - texels;
    // The coordinate at the center of the card's first pixel, in texels.
    const vec2 to_first = vec2(0.5) - trunc(transformed[first].xy * 16.0) / 16.0;
    const vec2 begins = (t0 + slope * to_first) / unit;
    const bvec2 exact = lessThanEqual(abs(over), vec2(1.0 / 64.0));
    // Through the nearest filter, a texel a pixel right across the rectangle: at its first pixel's center and at its last's the
    // card is as many whole texels away. Over the rectangle alone: Beyond Good & Evil copies rows 70 to 410 of its screen onto
    // themselves by 340 texels in 339.5 pixels, and carried on to the screen's first row that is a texel out.
    const vec2 from_first = trunc(transformed[first].xy * 16.0) / 16.0;
    const vec2 pixel_first = ceil(p.corner - 0.5) + 0.5, pixel_last = max(ceil(p.end - 0.5) - 0.5, pixel_first);
    const vec2 texel_first = floor((t0 + slope * (pixel_first - from_first)) / unit - (pixel_first - 0.5) + 1.0 / 1024.0);
    const vec2 texel_last = floor((t0 + slope * (pixel_last - from_first)) / unit - (pixel_last - 0.5) + 1.0 / 1024.0);
    const bvec2 by_texel = bvec2(nearest && texel_first.x == texel_last.x, nearest && texel_first.y == texel_last.y);
    const vec2 fits = slope * pc.surface_size / (unit * texels) - 1.0;
    const bvec2 shrinks = bvec2(!levels && texels.x > console.x + 0.5 && abs(fits.x) < 0.005, !levels && texels.y > console.y + 0.5 && abs(fits.y) < 0.005);
    const vec2 at_pixel = xy * console / pc.surface_size; // the card's pixels, from edge to edge
    t = mix(t, ((at_pixel - 0.5) * texels / console + begins) * unit, bvec2(exact.x && !shrinks.x, exact.y && !shrinks.y));
    // A shrink: how much finer the image's pixels are than the card's; the rectangle's first half pixel and the step.
    const float finer = 1.0 - 0.5 / pc.edge_half;
    const vec2 half_pixel = mix(vec2(0.0), p.corner - trunc(p.corner), equal(abs(p.corner - trunc(p.corner)), vec2(0.5)));
    const vec2 step = t0 + slope * (p.corner - trunc(transformed[first].xy * 16.0) / 16.0);
    const bvec2 near = lessThanEqual(abs(step / unit), min(vec2(8.0), 0.25 * texels));
    t += mix(vec2(0.0), (slope * half_pixel - mix(vec2(0.0), step, near)) * finer, shrinks);
    t = mix(t, (at_pixel + texel_first) * unit, by_texel); // (a target of one pixel is both)
    return vec4(t, here.zw);
}
screen_pass find_pass() {
    const uint first = uint(pc.line_width) * 9u, records = (pc.flags >> 18) & 7u;
    screen_pass p = screen_pass(false, vec2(0.0), vec2(0.0), vec2(0.0), 0u, 0.0);
    vec2 low = vec2(1e9), high = vec2(-1e9);
    for (uint k = 0u; k < records; ++k) {
        const vec2 xy = trunc(transformed[first + k * 9u].xy * 16.0) / 16.0;
        low = min(low, xy);
        high = max(high, xy);
    }
    for (uint k = 0u; k < records; ++k) {
        const vec4 at = transformed[first + k * 9u];
        const vec2 xy = trunc(at.xy * 16.0) / 16.0;
        if (at.w != 1.0 || (xy.x != low.x && xy.x != high.x) || (xy.y != low.y && xy.y != high.y)) return p;
    }
    p.corner = low;
    p.end = high;
    p.e1 = transformed[first + 9u].xy - transformed[first].xy;
    for (uint k = 2u; k < records && !p.is; ++k) {
        const vec2 e2 = transformed[first + k * 9u].xy - transformed[first].xy;
        p.area = p.e1.x * e2.y - p.e1.y * e2.x;
        p.other = k;
        p.is = abs(p.area) >= 1.0;
    }
    return p;
}

// The card rounds each pixel's depth down to a whole unit and then adds the polygon offset; the host's buffer keeps the
// fraction. A face all of one depth is rounded at its corners, which is the same: Dead to Rights II puts its text a tenth
// of a unit behind the layer it lies on, a tie on the card. Such a corner's depth is in the two records after it, the two
// before it or one each side, at other places: a mesh repeats a corner for its next face's normal. Only faces drawn without
// perspective, w 1, are looked at: the rest, nearly every corner there is, would pay for reading its neighbors.
bool flat_with(uint record, vec4 p) {
    const vec4 other = transformed[record * 9u];
    return other.z == p.z && other.xy != p.xy;
}
bool flat_face(uint record, vec4 p) {
    const uint end = uint(transformed.length()) / 9u;
    const bool next = record + 1u < end && flat_with(record + 1u, p);
    const bool last = record >= 1u && flat_with(record - 1u, p);
    if (next && last) return true;
    if (next) return record + 2u < end && flat_with(record + 2u, p);
    return last && record >= 2u && flat_with(record - 2u, p);
}

// Whether a corner of a draw of quads (pc.flags bit 23: records four by four from pc.line_width), drawn without
// perspective, is one of an upright rectangle's: each of the four at one of two columns and one of two rows.
bool on_upright_quad(uint record, vec4 p, out vec4 quad) {
    quad = vec4(0.0);
    if ((pc.flags & 0x1c0000u) != 0u || !(p.w == 1.0 || isinf(p.w))) return false;
    const uint base = uint(pc.line_width), first = (base + (record - base) / 4u * 4u) * 9u;
    vec2 low = vec2(1e9), high = vec2(-1e9);
    for (uint k = 0u; k < 4u; ++k) {
        const vec2 xy = trunc(transformed[first + k * 9u].xy * 16.0) / 16.0;
        low = min(low, xy);
        high = max(high, xy);
    }
    for (uint k = 0u; k < 4u; ++k) {
        const vec2 xy = trunc(transformed[first + k * 9u].xy * 16.0) / 16.0;
        if ((xy.x != low.x && xy.x != high.x) || (xy.y != low.y && xy.y != high.y)) return false;
    }
    quad = vec4(ceil(low - 0.5), ceil(high - 0.5));
    return true;
}

void main() {
    v_snap = vec2(0.0);
    screen_pass pass;
    pass.is = false;
    vec4 quad = vec4(0.0);
    const bool widened = (pc.flags & 64u) != 0u;
    const uint corner = uint(gl_VertexIndex) % 6u;
    const uvec2 segment = widened ? segments[uint(gl_VertexIndex) / 6u] : uvec2(0u);
    const bool far_end = corner == 2u || corner == 4u || corner == 5u;
#ifdef NVXX_CYLINDER_WRAP
    // A triangle draw with cylinder-wrapped coordinates goes unindexed, each corner of each triangle its own vertex,
    // its record from the indices.
    const uint record = indices[gl_VertexIndex];
#else
    const uint record = widened ? (far_end ? segment.y : segment.x) : uint(gl_VertexIndex);
#endif
    const uint at = (pc.vertex_base + record) * 9u;
    // Kelvin positions are in surface pixels (x, y) and depth units (z), divided; w restores the
    // clip-space position so the interpolation stays perspective-correct.
    const vec4 p = transformed[at];
    // A w past the reciprocal's range keeps its sign at the range's end, where the hardware's
    // clamped reciprocal stops; an RHW of 0 makes it infinite.
    float w = abs(p.w) > 1e-20 ? sign(p.w) * min(abs(p.w), uintBitsToFloat(0x5f800000u)) : 1e-20;
    // The rasteriser takes positions on a 1/16-pixel grid, dropping the rest, toward 0 either side of
    // it; pixel centres sit at the half. Xbox Direct3D's viewport offset is its integer pixel + 0.53125
    // (half a step over the centre) so the drop rounds: an edge at 0.53125 lands on pixel 0's centre
    // and covers it.
    vec2 xy = trunc(p.xy * 16.0) / 16.0;
    // A four-sample view, SQUARE_OFFSET_4, takes each pixel's samples at its corner and half a
    // pixel on, where Xbox Direct3D puts them: its viewport offset there is the integer
    // pixel + 0.03125, not + 0.53125, so a sample lands where a one-sample view of the same memory
    // has that sample's pixel centre.
    if ((pc.flags & 16384u) != 0u) xy += 0.25;
    // An edge through the surface's first pixel centres, Direct3D's 0 there, covers that row or
    // column whole at the card's size, the centre being on it.
    if (widened) {
        // A line is as wide as SET_LINE_WIDTH across its minor axis, as Kelvin's aliased lines are:
        // its ends cut square, not capped.
        const vec2 other = transformed[(pc.vertex_base + (far_end ? segment.x : segment.y)) * 9u].xy;
        const bool x_major = abs(other.x - p.x) >= abs(other.y - p.y);
        if ((pc.flags & 32u) != 0u) {
            if (x_major && xy.x == 0.5) xy.x = 0.0;
            if (!x_major && xy.y == 0.5) xy.y = 0.0;
        }
        const float toward = corner == 0u || corner == 3u || corner == 5u ? -1.0 : 1.0;
        if ((pc.flags & 256u) != 0u) {
            // A smoothed line, SET_LINE_SMOOTH_ENABLE, covers a rectangle as wide as SET_LINE_WIDTH
            // about it, and each pixel by how much of it lies inside.
            const vec2 along = (far_end ? xy - other : other - xy);
            const vec2 across = dot(along, along) > 1e-12 ? normalize(vec2(-along.y, along.x)) : vec2(0.0, 1.0);
            const float reach = 0.5 * pc.line_width + 1.0;
            xy += across * (toward * reach);
            v_line = toward * reach;
        } else {
            const float side = toward * 0.5 * pc.line_width;
            xy += x_major ? vec2(0.0, side) : vec2(side, 0.0);
            v_line = 0.0;
        }
    } else if ((pc.flags & 32u) != 0u) {
        const vec2 before = xy;
        // An upright rectangle in the screen's own pixels covers what it covers at the card's size, the pixels whose
        // centers lie in it: its edges go to those pixels'. Between an edge and the pixel's, finer pixels showed what the
        // card never does: Phantom Crash's panels overlap by two rows, the dark last rows of one coming out above the
        // next; Dynasty Warriors 5 stretches a 512x448 picture to 639 pixels, past whose end lies a gray column.
        if ((pc.flags & 0x1c0000u) != 0u) pass = find_pass();
        // An edge past the surface's end covers nothing more and stays: a copy of the whole picture keeps its coordinates to
        // the last bit (Silent Hill 2's pause copies its own last frame each frame).
        if ((pc.flags & 0x800000u) != 0u && (pass.is || on_upright_quad(record, p, quad)))
            xy = mix(xy, ceil(xy - 0.5), lessThan(xy, round(pc.surface_size)));
        xy = mix(xy, vec2(0.0), equal(xy, vec2(0.5)));
        // So does any edge of a fill drawn in the screen's own pixels (w of 1, or an RHW of 0), untextured or found so
        // (screen_shape_draw): on a pixel centre (k + 0.5) at the card's size it covers that pixel whole, a top or left
        // edge, or leaves it, a bottom or right one; finer pixels split it, and the fill pulled half a pixel away from a
        // neighbour whose edge lies between pixels. Grabbed by the Ghoulies' prompt panels are a fill with a one-pixel
        // line along the top and bottom (a dark row opened under the top line above 1x); Alter Echo's dialog box,
        // pieces at 163.5 and 164 side by side. A textured one's coordinates move back in nvxx_stage.glsl.
        if ((pc.flags & 0x200000u) != 0u && (p.w == 1.0 || isinf(p.w))) xy = mix(xy, xy - 0.5, equal(fract(xy), vec2(0.5)));
        v_snap = xy - before;
    }
    vec2 ndc = vec2(2.0 * xy.x / pc.surface_size.x - 1.0,
                    2.0 * xy.y / pc.surface_size.y - 1.0);
    // The rasteriser clips what lies in front of z = 0 or beyond the depth buffer's range, or, with
    // the clip range clamped, clamps it. A w-buffer's too: its depth is w, but z is still the near
    // and far planes.
    // The depth in the buffer's units over its whole range, rounded once: Vulkan lets a driver divide
    // to 2.5 ulps (a reciprocal times p.z), and in the top half of a 24-bit buffer one ulp is a whole
    // unit. The product's remainder, exact with a fused fma, corrects the quotient to the rounded one.
    const bool whole = pc.depth_scale >= 65535.0 && pc.depth_scale <= 16777215.0 && p.w == 1.0 &&
                       flat_face(pc.vertex_base + record, p);
    const float depth = whole ? floor(p.z) : p.z;
    precise float quotient = depth * pc.depth_rcp;
    precise float remainder = fma(-quotient, pc.depth_scale, depth);
    quotient = fma(remainder, pc.depth_rcp, quotient);
    float z = quotient + pc.depth_bias;
    // The clip range culls give or take a unit, and over the buffer's whole range the rasteriser's
    // clip stands for it: a depth within a unit past either end of the buffer lies on that end,
    // counted in the buffer's units.
    const float units = p.z + pc.depth_bias * pc.depth_scale;
    if (units > pc.depth_scale && units <= pc.depth_scale + 1.0) z = 1.0;
    else if (units < 0.0 && units >= -1.0) z = 0.0;
    float side = w < 0.0 ? -1.0 : 1.0;
    // A strip vertex behind the eye on the place of a corner in front of it, whose every triangle has no area in
    // the surface (two of its corners on one place: Counter-Terrorist Special Forces joins its text and HUD
    // strips so, w -2^127 beside +inf) shows nothing either way. Clipped with its own sign, its edge to that
    // corner would cross w = 0 at the clip-space origin, a point some GPUs draw out to the screen's edge: it is
    // drawn with w's sign positive, as that corner is. A join wholly behind the eye keeps its sign, as its twin
    // does. Only such a vertex reads its neighbours.
    if (side < 0.0 && (pc.flags & 131072u) != 0u) {
        const uint here = pc.vertex_base + record, end = uint(transformed.length()) / 9u;
        if (here >= 2u && here + 2u < end) {
            vec2 g[5];
            float gw[5];
            for (uint k = 0u; k < 5u; ++k) {
                const vec4 q = transformed[(here - 2u + k) * 9u];
                g[k] = trunc(q.xy * 16.0);
                gw[k] = q.w;
            }
            const bool first = g[0] == g[1] || g[0] == g[2] || g[1] == g[2];
            const bool middle = g[1] == g[2] || g[1] == g[3] || g[2] == g[3];
            const bool last = g[2] == g[3] || g[2] == g[4] || g[3] == g[4];
            bool ahead = false;
            for (uint k = 0u; k < 5u; ++k)
                ahead = ahead || (k != 2u && g[k] == g[2] && !(gw[k] < -1e-20));
            if (first && middle && last && ahead) side = 1.0;
        }
    }
    // Bit 29 (Intel): what is interpolated goes through the position's w, so each value goes with that w, 1/w too, and the
    // fragment stage's division by it takes the interpolated w out again. The w is 1 before the eye and -1 behind it, and
    // smaller for a corner far off the screen, almost on the eye's plane: the same point in moderate numbers. From a corner
    // a billion pixels out Intel's setup lost every digit of what it handed the pixels.
    const float out_by = max(abs(ndc.x), abs(ndc.y));
    if ((pc.flags & 0x20000000u) != 0u && out_by > 64.0) side /= out_by;
    gl_Position = vec4(ndc, z, 1.0) * side;
#ifdef NVXX_EYE_CUT
    // Every triangle cut a little before the eye's plane, NVIDIA's own clip there being wrong at times: Mercenaries' sky,
    // whose triangles reach from before the eye to behind it, filled half the menu with white, or a wedge along two of
    // the screen's 64-pixel columns, by what the GPU had drawn before. What lies past the cut would be a thousand
    // screens away.
    gl_ClipDistance[0] = gl_Position.w - 1.0 / 1024.0;
#endif
    // Where the rasteriser's clip by depth is off (range_by_pixel), the z the fragment stage culls by: gl_FragCoord.z may
    // come clamped to the buffer.
    if (!widened) v_line = (pc.flags & 0x400000u) != 0u ? z : 0.0;
#ifdef NVXX_STEREO
    if (gl_ViewIndex == 1 && pc.eye_shift != 0.0)
        gl_Position.x += side * pc.eye_shift * (w > 0.0 ? max(w - pc.convergence, -w) : w - pc.convergence) / w;
#endif
    // Without texture perspective (CONTROL0) everything runs straight across the screen.
    const float q = ((pc.flags & 0x4000000u) != 0u ? 1.0 : 1.0 / w) * ((pc.flags & 0x20000000u) != 0u ? side : 1.0);
    v_q = q;
#ifdef NVXX_W_PLANE
    v_plane = vec3(gl_Position.xy / gl_Position.w * w, w);
    // The rasteriser's clip by depth is off for a w-buffer's draws, which reach past the far plane; this is its near one.
    gl_ClipDistance[0] = (pc.flags & 0x400000u) != 0u ? gl_Position.z : 1.0;
#endif
    // Points take SET_POINT_SIZE, a POINT polygon mode's too, or with SET_POINT_PARAMS_ENABLE the
    // transform's size for the vertex.
    gl_PointSize = (pc.flags & 128u) != 0u ? max(1.0, transformed[at + 8u].x * pc.point_size) : pc.point_size;
    // A flat quad's first half has the quad's first vertex, whose color is the quad's last one's, three on
    // (NVxx::flat_quads::in_order; bit 28: the draw's first vertex is an odd one of the batch's).
    const uint flat_at = (pc.flags & 0x8000000u) != 0u && ((record ^ pc.flags >> 28) & 1u) == 0u ? at + 27u : at;
    v_diffuse_flat = transformed[flat_at + 1u];
    v_specular_flat = transformed[flat_at + 2u];
    // Such a rectangle's pixels, first and past the last, for its fragments (nvxx_stage.glsl), which read this color flat
    // shaded only.
    if ((pc.flags & 0x800010u) == 0x800000u) v_specular_flat = quad;
    v_diffuse = transformed[at + 1u] * q;
    v_specular = transformed[at + 2u] * q;
    v_fog = transformed[at + 3u] * q;
    const bool drawn_from_target = (pc.flags & 0x1c0000u) != 0u;
    if (drawn_from_target && pass.is) {
        v_tex0 = pass_coordinates(pass, at, xy, xy - v_snap, 0u);
        v_tex1 = pass_coordinates(pass, at, xy, xy - v_snap, 1u);
        v_tex2 = pass_coordinates(pass, at, xy, xy - v_snap, 2u);
        v_tex3 = pass_coordinates(pass, at, xy, xy - v_snap, 3u);
    } else {
        v_tex0 = transformed[at + 4u] * q;
        v_tex1 = transformed[at + 5u] * q;
        v_tex2 = transformed[at + 6u] * q;
        v_tex3 = transformed[at + 7u] * q;
    }
#ifdef NVXX_CYLINDER_WRAP
    {
        // SET_TEXTURE_ADDRESS's cylinder wrap: each wrapped coordinate within a half of the triangle's first corner's,
        // whole turns of the texture added or taken, so the triangle spans the short way round.
        const uint first = pc.wrap_first + (uint(gl_VertexIndex) - pc.wrap_first) / 3u * 3u;
        const uint from = (pc.vertex_base + indices[first]) * 9u;
        vec4 turns[4];
        for (uint s = 0u; s < 4u; ++s) {
            const uint axes = (pc.wrap >> (s * 4u)) & 15u;
            turns[s] = mix(vec4(0.0), round(transformed[from + 4u + s] - transformed[at + 4u + s]),
                           notEqual(uvec4(axes) & uvec4(1u, 2u, 4u, 8u), uvec4(0u)));
        }
        v_tex0 += turns[0] * q;
        v_tex1 += turns[1] * q;
        v_tex2 += turns[2] * q;
        v_tex3 += turns[3] * q;
    }
#endif
}
