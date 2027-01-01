template<u32 Mode>
u32 swap_as(u32 v) {
    if constexpr (Mode == 1) return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
    else if constexpr (Mode == 2) return std::byteswap(v);
    else if constexpr (Mode == 3) return (v << 16) | (v >> 16);
    else return v;
}

// index_range's scan, a swap mode a loop so it vectorizes: `reset` all ones where the strip does
// not restart (no 24-bit index equals it), a reset index left out of both bounds.
template<u32 Mode>
void index_bounds(const u8 *p, size_t size, bool index_32, u32 count, u32 reset, u32 &least_out, u32 &most_out) {
    u32 least = ~0u, most = 0;
    const size_t whole = size / 4;
    const auto low = [reset](u32 v) { return v == reset ? ~0u : v; };
    const auto high = [reset](u32 v) { return v == reset ? 0u : v; };
    if (index_32) {
        const size_t n = std::min<size_t>(count, whole);
        for (size_t i = 0; i < n; ++i) {
            u32 v;
            std::memcpy(&v, p + 4 * i, 4);
            v = swap_as<Mode>(v) & 0xffffff;
            least = std::min(least, low(v));
            most = std::max(most, high(v));
        }
    } else {
        const size_t pairs = std::min<size_t>(count / 2, whole);
        for (size_t j = 0; j < pairs; ++j) {
            u32 w;
            std::memcpy(&w, p + 4 * j, 4);
            w = swap_as<Mode>(w);
            const u32 a = w & 0xffff, b = w >> 16;
            least = std::min(least, std::min(low(a), low(b)));
            most = std::max(most, std::max(high(a), high(b)));
        }
        // A last index alone (an odd count), or a word the capture cut short.
        const u32 i = static_cast<u32>(2 * pairs);
        if (i < count && 4 * pairs < size) {
            u32 w = 0;
            std::memcpy(&w, p + 4 * pairs, std::min<size_t>(4, size - 4 * pairs));
            w = swap_as<Mode>(w);
            least = std::min(least, low(w & 0xffff));
            most = std::max(most, high(w & 0xffff));
            if (i + 1 < count) {
                least = std::min(least, low(w >> 16));
                most = std::max(most, high(w >> 16));
            }
        }
    }
    least_out = least;
    most_out = most;
}
