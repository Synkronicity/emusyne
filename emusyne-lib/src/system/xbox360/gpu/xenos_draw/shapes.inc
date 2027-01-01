// Shapes that the host has not (VGT_DRAW_INITIATOR's primitive type, Xenia's PrimitiveType), drawn as those it has. Inferred from what
// Direct3D and OpenGL draw of them; each said once in the log.

// A draw's initiator with its type among those the renderer draws, or as it was. A quad strip's corners 0 1 3 2 are a triangle strip's
// 0 1 2 and 1 3 2, turned the same way; a polygon's are a fan's. A last quad or rectangle that lacks corners is not drawn.
u32 plain_shape(u32 initiator) {
    constexpr u32 TRIANGLE_FAN = 5, TRIANGLE_STRIP = 6, RECTANGLE_LIST = 8, QUAD_LIST = 13, QUAD_STRIP = 14, POLYGON = 15;
    const u32 prim = initiator & 0x3f;
    u32 count = initiator >> 16, as = prim;
    switch (prim) {
        case RECTANGLE_LIST: count -= count % 3; break;
        case QUAD_LIST: count -= count % 4; break;
        case QUAD_STRIP: as = TRIANGLE_STRIP, count &= ~1u; break;
        case POLYGON: as = TRIANGLE_FAN; break;
        default: break;
    }
    return count << 16 | (initiator & 0xffc0) | as;
}

// A line loop's indices as a line strip's: each run (the reset index ends one; above 24 bits: none does) closed with its first.
std::vector<u32> closed_loops(std::span<const u32> in, u32 reset) {
    std::vector<u32> out;
    out.reserve(in.size() + 1);
    for (size_t at = 0; at < in.size();) {
        size_t end = at;
        while (end < in.size() && in[end] != reset) ++end;
        if (end - at > 1) {
            if (!out.empty()) out.push_back(reset);
            out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(at), in.begin() + static_cast<std::ptrdiff_t>(end));
            out.push_back(in[at]);
        }
        at = end + 1;
    }
    return out;
}

// The nth index of a buffer in memory: words swapped as VGT_DMA_SIZE says, of two 16-bit ones the low half first, 24 bits used.
u32 index_at(std::span<const u8> bytes, u32 n, bool wide, u32 endian) {
    const size_t at = wide ? 4 * size_t{n} : 2 * size_t{n & ~1u};
    u32 w = 0;
    if (at < bytes.size()) std::memcpy(&w, bytes.data() + at, std::min<size_t>(4, bytes.size() - at));
    w = swap(w, endian);
    return (wide ? w : n & 1 ? w >> 16 : w & 0xffff) & 0xffffff;
}

namespace {
// A captured line loop (12) as a line strip (3) of indices made here, which are in no guest memory.
bool close_line_loop(render_command &out, char *why, size_t why_size) {
    const u32 count = out.initiator >> 16;
    std::vector<u32> from(count);
    for (u32 i = 0; i < count; ++i) from[i] = out.indices < 0 ? i : index_at(out.memory[static_cast<size_t>(out.indices)].bytes, i, out.index_32, out.index_endian);
    const bool restart = out.indices >= 0 && ((out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 21) & 1);
    const std::vector<u32> made = closed_loops(from, restart ? out.reg(CTX::VGT_MULTI_PRIM_IB_RESET_INDX) & 0xffffff : ~0u);
    if (made.size() > 0xffff) return fail(why, why_size, "a line loop of more than 65,534 corners", out.initiator);
    memory_copy &m = out.memory.emplace_back();
    m.address = ~0u;
    m.bytes.resize(4 * made.size());
    if (!made.empty()) std::memcpy(m.bytes.data(), made.data(), m.bytes.size());
    out.indices = static_cast<i32>(out.memory.size() - 1);
    out.index_32 = true;
    out.index_endian = 0;
    out.initiator = static_cast<u32>(made.size()) << 16 | (out.initiator & 0xffc0) | 3;
    return true;
}
} // namespace
