// A resolve's rectangle into RAM (`out`, its destination's first byte) from the GPU's encoding of
// its macro tiles: each 32x32-texel tile wholly inside the rectangle copied at once, the edges' texels
// one by one. With `check` (the CPU's conversion of the same, XBOX360_VERIFY_ENCODE), the texels are
// compared with it first: the count that differ.
u32 xenos_renderer::store_encoded(const readback &r, u8 *out, const u8 *check) {
    const auto *enc = static_cast<const u8 *>(r.encoded.mapped);
    vmaInvalidateAllocation(vk->allocator, r.encoded.allocation, 0, VK_WHOLE_SIZE);
    const u32 format = (r.info >> 7) & 0x3f;
    // The destination format's texel (the 16-bit formats two bytes, 8 one, 16:16:16:16 and 32:32 eight).
    const u32 log2b = X::texel_bytes_log2(format), texel = 1u << log2b, tile = 1024u << log2b;
    const u32 per_row = ((r.pitch + 31) & ~31u) >> 5;
    const size_t limit = size_t{r.extent}, from = r.encoded_from, end = from + r.encoded.size;
    const u32 x_end = r.rect_x + r.rect_w, y_end = r.rect_y + r.rect_h;
    u32 differ = 0;
    if (!r.rect_w || !r.rect_h) return 0;
    // XBOX360_ENCODE_SKIPS=1: each resolve whose rectangle's texels were not all stored (outside the
    // range read back, or past its extent), its first 300.
    static const bool count_skips = test_env("XBOX360_ENCODE_SKIPS") != nullptr;
    u64 skipped_range = 0, skipped_limit = 0;
    const auto report_skips = [&] {
        static u32 reported = 0;
        if (!count_skips || (!skipped_range && !skipped_limit) || reported >= 300) return;
        ++reported;
        std::fprintf(stderr, "[xenos renderer] encode skips: resolve into %08x format %u pitch %u rect (%u,%u) %ux%u extent %08x read %08zx+%08zx: "
                             "%llu texels outside the range read, %llu past the extent\n",
                     r.address, format, r.pitch, r.rect_x, r.rect_y, r.rect_w, r.rect_h, r.extent, from, static_cast<size_t>(r.encoded.size),
                     static_cast<unsigned long long>(skipped_range), static_cast<unsigned long long>(skipped_limit));
    };
    if (log2b < 2) {
        // One- and two-byte texels: a 32x32 tile's bytes interleave with its neighbours' (each spans
        // 2.5 or 3 KB), and a texel shares its 32-bit word, so each texel's bytes are merged into
        // RAM's word as the endian mode places them there (the CPU's conversion does the same).
        const u32 mode = r.info & 3;
        const auto swap = [&](u32 v) {
            switch (mode) {
                case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
                case 2: return std::byteswap(v);
                case 3: return (v << 16) | (v >> 16);
                default: return v;
            }
        };
        const u32 ones = (1u << (8u << log2b)) - 1;
        for (u32 y = r.rect_y; y < y_end; ++y)
            for (u32 x = r.rect_x; x < x_end; ++x) {
                const size_t t = size_t{X::tiled_offset_2d(x, y, r.pitch, log2b)} << log2b, w = t & ~size_t{3};
                if (w + 4 > limit) { ++skipped_limit; continue; }
                if (w < from || w + 4 > end) { ++skipped_range; continue; }
                const u32 mask = swap(ones << (8 * static_cast<u32>(t & 3)));
                u32 e, o;
                std::memcpy(&e, enc + (w - from), 4);
                std::memcpy(&o, out + w, 4);
                if (check) {
                    u32 c;
                    std::memcpy(&c, check + w, 4);
                    differ += ((c ^ e) & mask) != 0;
                }
                o = (o & ~mask) | (e & mask);
                std::memcpy(out + w, &o, 4);
            }
        jsm::g_ram_write_log.note(out, limit);
        report_skips();
        return differ;
    }
    for (u32 my = r.rect_y >> 5; my <= (y_end - 1) >> 5; ++my) {
        const u32 y0 = std::max(r.rect_y, my << 5), y1 = std::min(y_end, (my + 1) << 5);
        for (u32 mx = r.rect_x >> 5; mx <= (x_end - 1) >> 5; ++mx) {
            const u32 x0 = std::max(r.rect_x, mx << 5), x1 = std::min(x_end, (mx + 1) << 5);
            const size_t at = size_t{mx + my * per_row} * tile;
            if (x1 - x0 == 32 && y1 - y0 == 32 && at >= from && at + tile <= std::min(limit, end)) {
                if (check && std::memcmp(check + at, enc + (at - from), tile))
                    for (u32 k = 0; k < tile; k += texel) differ += std::memcmp(check + at + k, enc + (at - from) + k, texel) != 0;
                std::memcpy(out + at, enc + (at - from), tile);
                continue;
            }
            for (u32 y = y0; y < y1; ++y)
                for (u32 x = x0; x < x1; ++x) {
                    const size_t t = size_t{X::tiled_offset_2d(x, y, r.pitch, log2b)} << log2b;
                    if (t + texel > limit) { ++skipped_limit; continue; }
                    if (t < from || t + texel > end) { ++skipped_range; continue; }
                    if (check) differ += std::memcmp(check + t, enc + (t - from), texel) != 0;
                    std::memcpy(out + t, enc + (t - from), texel);
                }
        }
    }
    // A store from this host thread, which the layer's protection does not see: noted.
    jsm::g_ram_write_log.note(out, limit);
    report_skips();
    return differ;
}
