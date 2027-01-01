// The vertex indices a draw reaches, VGT_INDX_OFFSET added (xenos.vert adds it to every index):
// its indices' least and greatest, decoded as the renderer decodes them (24 bits, a reset index
// left out where restart is on), or those it generates. False where it reaches none.
// Its captured indices' least and greatest as stored (no offset added); least over greatest where it has none.
void index_extent(const render_command &out, u32 &least_out, u32 &most_out);
bool index_range(const render_command &out, u32 &lo, u32 &hi) {
    const u32 count = out.initiator >> 16, base = out.reg(CTX::VGT_INDX_OFFSET);
    if (!count) return false;
    if (out.indices < 0 && !out.index_key) {
        lo = base;
        hi = base + count - 1;
        return hi >= lo;
    }
    u32 least = out.index_least, most = out.index_most; // kept indices: their extent came with the key
    if (out.indices >= 0) index_extent(out, least, most);
    if (least > most) return false;
    lo = least + base;
    hi = most + base;
    return hi >= lo;
}

void index_extent(const render_command &out, u32 &least_out, u32 &most_out) {
    const u32 count = out.initiator >> 16;
    const auto &bytes = out.memory[static_cast<size_t>(out.indices)].bytes;
    const bool restart = (out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 21) & 1;
    const u32 reset = out.reg(CTX::VGT_MULTI_PRIM_IB_RESET_INDX) & 0xffffff;
    u32 least = ~0u, most = 0;
    const u32 reset_as = restart ? reset : 0xffffffffu;
    const u8 *p = bytes.data();
    switch (out.index_endian & 3) {
        case 1: index_bounds<1>(p, bytes.size(), out.index_32, count, reset_as, least, most); break;
        case 2: index_bounds<2>(p, bytes.size(), out.index_32, count, reset_as, least, most); break;
        case 3: index_bounds<3>(p, bytes.size(), out.index_32, count, reset_as, least, most); break;
        default: index_bounds<0>(p, bytes.size(), out.index_32, count, reset_as, least, most); break;
    }
    least_out = least, most_out = most;
}
