struct push_block {
    float target[4];
    float scale[4];
    float offset[4];
    u32 control[4];
};

u32 gpu_swap(u32 v, u32 mode) {
    switch (mode & 3) {
        case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
        case 2: return std::byteswap(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

template<u32 Mode>
u32 swap_as(u32 v) {
    if constexpr (Mode == 1) return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
    else if constexpr (Mode == 2) return std::byteswap(v);
    else if constexpr (Mode == 3) return (v << 16) | (v >> 16);
    else return v;
}

// A draw's indices from their capture: swapped as `Mode` (VGT_DMA_SIZE's), 24 bits kept, `reset`
// (where the strip restarts; all ones where it does not, which no 24-bit index equals) made
// Vulkan's all-ones. A mode a loop, so they vectorize: a call per index had been a few per cent of
// the render worker's thread. A 16-bit index is half of the 32-bit word the swap applies to (8-in-32
// moves the halves too): the low half after the swap is the first. Past the capture: zeros.
template<u32 Mode>
void convert_indices(const u8 *bytes, size_t size, bool index_32, u32 count, u32 reset, u32 *out) {
    const auto put = [reset](u32 v) {
        v &= 0xffffff;
        return v == reset ? 0xffffffffu : v;
    };
    u32 i = 0;
    if (index_32) {
        const u32 whole = static_cast<u32>(std::min<size_t>(count, size / 4));
        for (; i < whole; ++i) {
            u32 v;
            std::memcpy(&v, bytes + 4 * static_cast<size_t>(i), 4);
            out[i] = put(swap_as<Mode>(v));
        }
        for (; i < count; ++i) out[i] = put(0);
        return;
    }
    const u32 pairs = static_cast<u32>(std::min<size_t>(count / 2, size / 4));
    for (u32 j = 0; j < pairs; ++j) {
        u32 w;
        std::memcpy(&w, bytes + 4 * static_cast<size_t>(j), 4);
        w = swap_as<Mode>(w);
        out[2 * j] = put(w & 0xffff);
        out[2 * j + 1] = put(w >> 16);
    }
    for (i = 2 * pairs; i < count; ++i) {
        u32 w = 0;
        if (4 * size_t{i / 2} < size) std::memcpy(&w, bytes + 4 * size_t{i / 2}, std::min<size_t>(4, size - 4 * size_t{i / 2}));
        w = swap_as<Mode>(w);
        out[i] = put((i & 1) ? w >> 16 : w & 0xffff);
    }
}
