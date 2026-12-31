// The vertex fetch and its helpers, shared by the vertex skeleton (xenos.vert) and the memory export
// skeleton (xenos_export.comp): the including file declares xenos_vertex_memory (set 0, binding 0)
// and includes xenos_ops.glsl first.

// Chosen between, not branched to (mix with a bool), here and in xenos_ops.glsl's texture fetches: each is inlined at
// every fetch, and a driver's compiler takes long over the blocks (AMD's: seconds for a shader of many fetches).
// 0 as it is, 1 8 in 16, 2 8 in 32 (both the others), 3 16 in 32.
uint xenos_swap(const uint v, const uint mode) {
    const uint bytes = mix(v, ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu), any(equal(uvec2(mode), uvec2(1u, 2u))));
    return mix(bytes, (bytes << 16) | (bytes >> 16), mode >= 2u);
}

uint xenos_vertex_word(const uint at, const uint endian) {
    const uint count = uint(xenos_vertex_memory.words.length());
    return mix(0u, xenos_swap(xenos_vertex_memory.words[min(at, count - 1u)], endian), at < count);
}

// A stream's word by its place in the stream: 0 past its fetch constant's size, as the CPU's interpreter reads it
// (xenos_export.cpp vertex_word). The streams of many draws lie one after another in the vertex memory: past one's end is
// another's. (Rise of the Tomb Raider gives a character's parts with no blend shape a stream of one element for theirs; its
// other vertices had read whatever came next, and the part was thrown across its shadow maps, another way each picture.)
uint xenos_stream_word(const uint base, const uint at, const uint size, const uint endian) {
    return mix(0u, xenos_vertex_word(base + at, endian), at < size);
}

// Packed integer components, each `bits` wide (under 32), x from the word's low bits up as the
// format names them from the high end (2:10:10:10 is w:z:y:x): unsigned, or signed (flags bit 1,
// sign-extended); normalised over 2^b - 1 (signed: 2^(b-1) - 1, clamped at -1) unless flags bit 2
// (integer).
vec4 xenos_packed(const uvec4 u, const uvec4 bits, const uint flags) {
    const bvec4 whole = bvec4((flags & 4u) != 0u);
    const vec4 s = vec4(ivec4(u << (uvec4(32u) - bits)) >> ivec4(uvec4(32u) - bits)), v = vec4(u);
    return mix(mix(v / vec4((uvec4(1u) << bits) - uvec4(1u)), v, whole),
               mix(max(s / vec4((uvec4(1u) << (bits - uvec4(1u))) - uvec4(1u)), vec4(-1.0)), s, whole), bvec4((flags & 2u) != 0u));
}

// A whole 32-bit component: unsigned or signed, normalised unless integer.
float xenos_int32(const uint w, const uint flags) {
    const bool whole = (flags & 4u) != 0u;
    const float s = float(int(w)), v = float(w);
    return mix(mix(v / 4294967295.0, v, whole), mix(max(s / 2147483647.0, -1.0), s, whole), (flags & 2u) != 0u);
}

// A vertex fetch: slot's buffer, the vertex `index` (bit 0 of flags: rounded, else floored), its
// words at offset + index * stride. Flags bit 1: signed, bit 2: integer (not normalised). Formats:
// Xenia's VertexFormat numbering (documentation only); missing components read (0, 0, 0, 1). A function a format,
// which the translator calls by the fetch's (xenos_shader_spirv.cpp): the 15 in one, inlined at each fetch, were
// ~1,500 operations and 13 reads of the vertex memory for the one to four it needs.
struct xenos_stream {
    uint base, at, size, endian;
};
xenos_stream xenos_stream_at(const float index, const uint slot, const uint offset, const uint stride, const uint flags) {
    const float i = floor(mix(index, index + 0.5, (flags & 1u) != 0u));
    const uint d1 = xenos_constants.fetch[2u * slot + 1u];
    return xenos_stream(xenos_constants.vertex_base[slot], uint(int(i)) * stride + offset, (d1 >> 2) & 0xffffffu, d1 & 3u);
}
uint xenos_word(const xenos_stream s, const uint n) { return xenos_stream_word(s.base, s.at + n, s.size, s.endian); }
#define XENOS_FETCH(name) vec4 name(const float index, const uint slot, const uint offset, const uint stride, const uint flags)
#define XENOS_STREAM const xenos_stream s = xenos_stream_at(index, slot, offset, stride, flags); const uint w0 = xenos_word(s, 0u)

XENOS_FETCH(xenos_vertex_fetch_36) { XENOS_STREAM; return vec4(uintBitsToFloat(w0), 0.0, 0.0, 1.0); }
XENOS_FETCH(xenos_vertex_fetch_37) { XENOS_STREAM; return vec4(uintBitsToFloat(w0), uintBitsToFloat(xenos_word(s, 1u)), 0.0, 1.0); }
XENOS_FETCH(xenos_vertex_fetch_57) {
    XENOS_STREAM;
    return vec4(uintBitsToFloat(w0), uintBitsToFloat(xenos_word(s, 1u)), uintBitsToFloat(xenos_word(s, 2u)), 1.0);
}
XENOS_FETCH(xenos_vertex_fetch_38) {
    XENOS_STREAM;
    return vec4(uintBitsToFloat(w0), uintBitsToFloat(xenos_word(s, 1u)), uintBitsToFloat(xenos_word(s, 2u)), uintBitsToFloat(xenos_word(s, 3u)));
}
// 2:10:10:10 (7), 10:11:11 (16, z the high 10 bits), 11:11:10 (17, x the low 10 bits).
XENOS_FETCH(xenos_vertex_fetch_7) {
    XENOS_STREAM;
    return xenos_packed(uvec4(w0 & 0x3ffu, (w0 >> 10) & 0x3ffu, (w0 >> 20) & 0x3ffu, w0 >> 30), uvec4(10u, 10u, 10u, 2u), flags);
}
XENOS_FETCH(xenos_vertex_fetch_16) {
    XENOS_STREAM;
    return vec4(xenos_packed(uvec4(w0 & 0x7ffu, (w0 >> 11) & 0x7ffu, w0 >> 22, 0u), uvec4(11u, 11u, 10u, 1u), flags).xyz, 1.0);
}
XENOS_FETCH(xenos_vertex_fetch_17) {
    XENOS_STREAM;
    return vec4(xenos_packed(uvec4(w0 & 0x3ffu, (w0 >> 10) & 0x7ffu, w0 >> 21, 0u), uvec4(10u, 11u, 11u, 1u), flags).xyz, 1.0);
}
// 16:16 (25) and 16:16:16:16 (26), x the low half of the first word.
XENOS_FETCH(xenos_vertex_fetch_25) { XENOS_STREAM; return vec4(xenos_packed(uvec4(w0 & 0xffffu, w0 >> 16, 0u, 0u), uvec4(16u), flags).xy, 0.0, 1.0); }
XENOS_FETCH(xenos_vertex_fetch_26) {
    XENOS_STREAM;
    const uint w1 = xenos_word(s, 1u);
    return xenos_packed(uvec4(w0 & 0xffffu, w0 >> 16, w1 & 0xffffu, w1 >> 16), uvec4(16u), flags);
}
// Half floats: 16:16 (31), 16:16:16:16 (32).
XENOS_FETCH(xenos_vertex_fetch_31) { XENOS_STREAM; return vec4(unpackHalf2x16(w0), 0.0, 1.0); }
XENOS_FETCH(xenos_vertex_fetch_32) { XENOS_STREAM; return vec4(unpackHalf2x16(w0), unpackHalf2x16(xenos_word(s, 1u))); }
// Whole 32-bit integers: 32 (33), 32:32 (34), 32:32:32:32 (35).
XENOS_FETCH(xenos_vertex_fetch_33) { XENOS_STREAM; return vec4(xenos_int32(w0, flags), 0.0, 0.0, 1.0); }
XENOS_FETCH(xenos_vertex_fetch_34) { XENOS_STREAM; return vec4(xenos_int32(w0, flags), xenos_int32(xenos_word(s, 1u), flags), 0.0, 1.0); }
XENOS_FETCH(xenos_vertex_fetch_35) {
    XENOS_STREAM;
    return vec4(xenos_int32(w0, flags), xenos_int32(xenos_word(s, 1u), flags), xenos_int32(xenos_word(s, 2u), flags), xenos_int32(xenos_word(s, 3u), flags));
}
// 8:8:8:8, x in the low byte.
XENOS_FETCH(xenos_vertex_fetch_6) {
    XENOS_STREAM;
    const uvec4 u = uvec4(w0 & 0xffu, (w0 >> 8) & 0xffu, (w0 >> 16) & 0xffu, w0 >> 24);
    const bvec4 whole = bvec4((flags & 4u) != 0u);
    const vec4 t = vec4(ivec4(u << 24) >> 24), v = vec4(u);
    return mix(mix(v / 255.0, v, whole), mix(max(t / 127.0, vec4(-1.0)), t, whole), bvec4((flags & 2u) != 0u));
}

// A fetch whose format, address and destination swizzle the draw gives (UCODE::open_layout has the table's words): every format's
// arithmetic at once, the fetch's kept. `old`: its destination register, for the components it keeps. The same results as its own
// function's above, but a normalised component may differ in the last bit (divided by a number the compiler does not know).
vec4 xenos_vertex_fetch_open(const float index, const uint rank, const vec4 old) {
    const uvec4 a = xenos_constants.open_layout[2u * rank];
    const vec4 most = uintBitsToFloat(xenos_constants.open_layout[2u * rank + 1u]);
    const bvec4 how = notEqual(uvec4(a.y) & uvec4(1u << 15, 1u << 16, 1u << 17, 1u << 18), uvec4(0u)); // rounded, signed, half floats, floats
    const bvec4 more = notEqual(uvec4(a.y) & uvec4(1u << 19, 1u << 20, 1u << 21, 0u), uvec4(0u));       // a word a component, half a word, not normalised
    const uint slot = (a.y >> 8) & 127u, d1 = xenos_constants.fetch[2u * slot + 1u];
    const uint base = xenos_constants.vertex_base[slot], size = (d1 >> 2) & 0xffffffu, endian = d1 & 3u;
    const uint at = uint(int(floor(mix(index, index + 0.5, how.x)))) * (a.y & 255u) + a.x;
    // (Only the words the format holds are read: one, two for half a word a component, four for a word each.)
    uvec4 w = uvec4(xenos_stream_word(base, at, size, endian), 0u, 0u, 0u);
    if (more.x || more.y) w.y = xenos_stream_word(base, at + 1u, size, endian);
    if (more.x) w.z = xenos_stream_word(base, at + 2u, size, endian), w.w = xenos_stream_word(base, at + 3u, size, endian);
    const uvec4 word = mix(mix(w.xxxx, w.xxyy, bvec4(more.y)), w, bvec4(more.x));
    const uvec4 left = word << ((uvec4(a.z) >> uvec4(0u, 5u, 10u, 15u)) & 31u), down = (uvec4(a.w) >> uvec4(0u, 5u, 10u, 15u)) & 31u, bits = left >> down;
    const vec4 whole = mix(vec4(bits), vec4(ivec4(left) >> ivec4(down)), bvec4(how.y));
    const vec4 part = mix(max(whole / most, vec4(-1.0)), whole, bvec4(more.z));
    const vec4 halves = vec4(unpackHalf2x16(bits.x).x, unpackHalf2x16(bits.y).x, unpackHalf2x16(bits.z).x, unpackHalf2x16(bits.w).x);
    const vec4 v = mix(mix(part, halves, bvec4(how.z)), uintBitsToFloat(word), bvec4(how.w));
    const uvec4 from = (uvec4(a.z) >> uvec4(20u, 23u, 26u, 29u)) & 7u;
    vec4 r = mix(old, vec4(0.0), equal(from, uvec4(4u)));
    r = mix(r, vec4(1.0), equal(from, uvec4(5u)));
    r = mix(r, v.xxxx, equal(from, uvec4(0u)));
    r = mix(r, v.yyyy, equal(from, uvec4(1u)));
    r = mix(r, v.zzzz, equal(from, uvec4(2u)));
    return mix(r, v.wwww, equal(from, uvec4(3u)));
}

// All of a program's fetches side by side by one loop: written at each fetch, that was most of the program, and AMD's Windows driver
// took 425 ms to compile one of Rise of the Tomb Raider's at the mean. What each gives stands in an array of the size the program
// needs. The number of rounds is the table's: a driver would write a known number out one after another again.
#ifdef XENOS_OPENS_LAYOUTS
#define XENOS_OPEN_RUN(size)                                                                                       \
    vec4 x_open_##size[size];                                                                                       \
    void xenos_open_run_##size(const vec4 indices, const uint first) {                                              \
        const uint last = first + ((xenos_constants.open_layout[2u * first].y >> 24) & 63u);                        \
        for (uint n = first; n < last; ++n)                                                                         \
            x_open_##size[n] = xenos_vertex_fetch_open(indices[(xenos_constants.open_layout[2u * n].y >> 22) & 3u], n, vec4(0.0)); \
    }                                                                                                               \
    vec4 xenos_open_got_##size(const uint rank) { return x_open_##size[rank]; }
XENOS_OPEN_RUN(8)
XENOS_OPEN_RUN(16)
XENOS_OPEN_RUN(32)
XENOS_OPEN_RUN(64)
// Where the register held something before: the components the fetch keeps.
vec4 xenos_open_kept(const uint rank, const vec4 got, const vec4 old) {
    const uvec4 from = (uvec4(xenos_constants.open_layout[2u * rank].z) >> uvec4(20u, 23u, 26u, 29u)) & 7u;
    return mix(got, old, equal(from, uvec4(7u)));
}
vec4 xenos_open_every(const float index) {
    xenos_open_run_8(vec4(index), 0u), xenos_open_run_16(vec4(index), 0u), xenos_open_run_32(vec4(index), 0u), xenos_open_run_64(vec4(index), 0u);
    return xenos_open_got_8(0u) + xenos_open_got_16(0u) + xenos_open_got_64(0u) + xenos_open_kept(0u, xenos_open_got_32(0u), vec4(0.0));
}
#endif

// By a format known only as it runs (the interpreter's; and what keeps each function in the skeletons).
vec4 xenos_vertex_fetch(const float index, const uint slot, const uint offset, const uint stride, const uint format,
                        const uint flags) {
#define XENOS_IF(n, fetch) if (format == n) return fetch(index, slot, offset, stride, flags)
    XENOS_IF(36u, xenos_vertex_fetch_36);
    XENOS_IF(37u, xenos_vertex_fetch_37);
    XENOS_IF(57u, xenos_vertex_fetch_57);
    XENOS_IF(38u, xenos_vertex_fetch_38);
    XENOS_IF(7u, xenos_vertex_fetch_7);
    XENOS_IF(16u, xenos_vertex_fetch_16);
    XENOS_IF(17u, xenos_vertex_fetch_17);
    XENOS_IF(25u, xenos_vertex_fetch_25);
    XENOS_IF(26u, xenos_vertex_fetch_26);
    XENOS_IF(31u, xenos_vertex_fetch_31);
    XENOS_IF(32u, xenos_vertex_fetch_32);
    XENOS_IF(33u, xenos_vertex_fetch_33);
    XENOS_IF(34u, xenos_vertex_fetch_34);
    XENOS_IF(35u, xenos_vertex_fetch_35);
    return xenos_vertex_fetch_6(index, slot, offset, stride, flags);
}
