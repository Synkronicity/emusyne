// xenos_ops.glsl's fetch_fast: each texture slot's fetch constant worked out once a draw rather than at
// each fetch (xenos_fetch_result, xenos_lod): y the scale its exponent adjust gives; z the LOD bias (dword 4 bits 12-21,
// signed, 1/32nds); w what else is to be done with a sample (fetch_code); x what its coordinates are moved by
// (fetch_nudge), 0 and not read but on NVIDIA's and Intel's GPUs.
// A set of formats (0-63) as a bit each: 32 slots a draw ask which sets theirs is in.
template <u32... FORMATS>
constexpr bool format_in(u32 format) { return ((u64{1} << FORMATS) | ...) >> (format & 63) & 1; }
// Whether the texels are decoded with their signs already, or carry a sign and value of their own; and the first with their exponent
// adjust too, but for those that stay as they are (X::texture_ten_words, texture_sixteen_words).
bool fetch_decoded(u32 format) { return format_in<24, 25, 26, 7, 54, 16, 17, 55, 56>(format); }
bool fetch_float(u32 format) { return format_in<22, 23, 27, 28, 29, 30, 31, 32, 36, 37, 38>(format); }
float fetch_scale(const u32 *w) {
    const i32 adjust = static_cast<i32>(w[3] << 13) >> 26;
    return !adjust || (fetch_decoded(w[1] & 0x3f) && !X::texture_ten_words(w) && !X::texture_sixteen_words(w)) ? 1.0f : std::ldexp(1.0f, adjust);
}
// What a decode multiplies by: the exponent adjust, where the shader is not the one to (fetch_scale).
float decode_scale(const u32 *w) { return X::texture_ten_words(w) || X::texture_sixteen_words(w) ? 1.0f : std::ldexp(1.0f, static_cast<i32>(w[3] << 13) >> 26); }
// Which of the image's components each of the format's four is.
std::array<u32, 4> fetch_channels(u32 format) {
    if (format <= 2 || format_in<8, 9, 22, 23, 24, 27, 30, 33, 36, 58, 59>(format)) return {0, 0, 0, 0};
    if (format_in<10, 25, 28, 31, 34, 37, 49, 60>(format)) return {0, 1, 1, 1};
    if (format_in<4, 5, 16, 17, 55, 56, 57>(format)) return {0, 1, 2, 2};
    return {0, 1, 2, 3};
}
// The constant's swizzle over the image's own components, three bits each: 0-3 a component, 4 zero, 5 one.
constexpr u32 ORDER_IDENTITY = 0 | 1 << 3 | 2 << 6 | 3 << 9;
u32 fetch_order(const u32 *w) {
    const auto channel = fetch_channels(w[1] & 0x3f);
    u32 order = 0;
    for (u32 i = 0; i < 4; ++i) {
        const u32 sel = (w[3] >> (1 + 3 * i)) & 7;
        order |= (sel < 4 ? channel[sel] : sel == 5 ? 5u : 4u) << (3 * i);
    }
    return order;
}
// What is left for the shader to do with a sample of what a slot's fetch constant `w` names, in its swizzle's order (the image
// view gives that: ordered_view): xenos_ops.glsl's xenos_texel_signs has the bits. 0: the scale alone.
u32 fetch_code(const u32 *w) {
    const u32 format = w[1] & 0x3f, order = fetch_order(w);
    const bool signless = fetch_decoded(format) || fetch_float(format);
    u32 code = signless ? 0 : (w[3] & 1) << 8, fixed = 0, ones = 0;
    for (u32 i = 0; i < 4; ++i) {
        const u32 from = (order >> (3 * i)) & 7, sel = (w[3] >> (1 + 3 * i)) & 7;
        if (from >= 4) fixed |= 1u << (9 + i), ones |= from == 5;
        else if (!signless) code |= ((w[0] >> (2 + 2 * sel)) & 3) << (2 * i);
    }
    return !code && (!ones || fetch_scale(w) == 1.0f) ? 0 : code | fixed;
}
// Whether xenos_result_common has it: no integers, no component signed (1), none the swizzle makes 1 under a scale.
bool fetch_common(u32 code, const u32 *w) { return !(code & 0x100) && !(code & ~(code >> 1) & 0x55) && (!(code & 0x1e00) || fetch_scale(w) == 1.0f); }
// What a sample of it is at most (xenos_shader_generator's FETCH_ values; 0: not known): the formats the renderer holds as
// normalised texels or decodes to finite floats, depth, and half floats (the chip's have no infinity or NaN: the shader keeps
// them so). 32-bit floats may be anything.
u16 fetch_bound(const u32 *w) {
    const u32 format = w[1] & 0x3f;
    if ((static_cast<i32>(w[3] << 13) >> 26) > 0) return 0; // scaled up
    if (X::texture_depth(format)) return xenos_shader_generator::FETCH_UNIT;
    if (format_in<24, 25, 26, 27, 28, 29, 30, 31, 32>(format) && fetch_float(format)) return xenos_shader_generator::FETCH_HALF;
    if (fetch_float(format)) return 0;
    // Integer texels; and those decoded with their signs, which the shader is not told of.
    const bool signs = fetch_decoded(format) && ((w[0] >> 2) & 0xff);
    return (w[3] & 1) || signs ? xenos_shader_generator::FETCH_FINITE : xenos_shader_generator::FETCH_UNIT;
}
// What a point-sampled texture's coordinates are moved by where the skeletons are the nudged ones (NVIDIA's and Intel's GPUs:
// setup): 1.5/1024 of a texel of its longer side (0 where it filters; a fetch's own filters are in the constant by then,
// apply_fetch_filters. A 32-bit float texture that a device cannot filter is sampled nearest and not moved). A pass that reads a
// surface one texel a pixel often asks exactly between two texels, and each GPU's own rounding of the coordinate chose one: an M4
// the later, a Quadro T2000 and an Intel UHD the earlier (Rise of the Tomb Raider's lights a texel off, dark lines along its
// edges). With this they take the later. The distance and the way are from Xenia's notes (Halo 3's lighting and an arcade game's
// logo blocky on NVIDIA's Pascal without it), less than the 1/256 of a texel a GPU's coordinates come in; what the console's chip
// does there has not been measured. The pixel shaders' not on every GPU: an addition a fetch, 0.3 percent of Rise's GPU time on a
// Steam Deck, and nothing wrong there. The memory exports' on every GPU: Rise works out each object's ambient light as a dot of a
// 40x40 surface and copies the dots into its table of constants so, and on AMD's GPUs the objects of columns 7, 14, 19, 23, 28, 33
// and 38 had their neighbours' light, others in each picture as the game's list changed: rocks and snow flickered between a few
// lights. The vertex shaders' on every GPU too, the interpreter's with them: Rise's lens flares each read whether their light is
// seen from a table a texel a light, by its number, and in one of 19 lights AMD's GPUs gave 3, 6, 7, 11, 12, 14 and 17 the answer
// of the light before: the sun shone through a cave's rock whenever one of its flares came after a seen one in the game's list.
// (The interpreter's pixel skeletons have no such move: on the GPUs whose pixel shaders have it a draw interpreted while its
// pipeline is built reads the other texel for that moment.)
float fetch_nudge(const u32 *w) {
    if (((w[3] >> 19) & 3) || ((w[3] >> 21) & 3)) return 0.0f;
    const u32 dimension = (w[5] >> 9) & 3;
    const u32 longer = dimension == 0 ? (w[2] & 0xffffff) + 1 : dimension == 2 ? std::max(w[2] & 0x7ff, (w[2] >> 11) & 0x7ff) + 1
                                                              : std::max(w[2] & 0x1fff, (w[2] >> 13) & 0x1fff) + 1;
    return 1.5f / 1024.0f / static_cast<float>(longer);
}
// (`nudged`: the slots whose shaders' skeleton moves them.)
void fetch_fast_of(const u32 *fetch, u8 *to, u32 slots, u32 nudged) {
    for (; slots; slots &= slots - 1) {
        const u32 slot = static_cast<u32>(std::countr_zero(slots));
        const u32 *w = fetch + 6 * slot;
        const float bias = static_cast<float>(static_cast<i32>(w[4] << 10) >> 22) / 32.0f;
        const u32 v[4] = {(nudged >> slot) & 1 ? std::bit_cast<u32>(fetch_nudge(w)) : 0, std::bit_cast<u32>(fetch_scale(w)), std::bit_cast<u32>(bias), fetch_code(w)};
        std::memcpy(to + 16 * slot, v, sizeof v);
    }
}
