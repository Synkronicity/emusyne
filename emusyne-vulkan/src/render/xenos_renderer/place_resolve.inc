// Where a resolve's destination [base, base + need) goes among the renderer's copies (the copies
// themselves, or draw()'s walk of them through a batch): carried on (chain), every copy it overlaps
// is taken out (into `joined`, oldest write first) and the region is their union with it; else a
// copy of its own from its base (one there before taken out too: the region reaches to its end, its
// bytes past the resolve's own extent carried over by encode_resolve). The region's [first, second).
template <typename V>
std::pair<u64, u64> place_resolve(std::map<u32, V> &copies, u32 base, u32 need, bool chain, std::vector<std::pair<u32, V>> &joined) {
    joined.clear();
    u64 lo = base, hi = u64{base} + need;
    for (auto it = copies.begin(); it != copies.end();) {
        // (Carried on, one that only touches its own range is joined too: capture's chain. Touching
        // the union grown from others does not join: no run of neighbours.)
        const u64 end = u64{it->first} + it->second.size;
        const bool overlaps = (it->first < hi && end > base) || (chain && (it->first == u64{base} + need || end == base));
        if ((chain && overlaps) || it->first == base) {
            // (Not carried on, a copy from the same base larger than the resolve: the region to its end too. Its tail is
            // carried over into the new copy, which had been only the resolve's size: the carry wrote past the buffer's
            // end and Metal lost the device, now and then, from Far Cry 3's menus on: 1280x704 depth over a 1280x720
            // picture, 160 KB beyond, 2026-12-14.)
            lo = std::min<u64>(lo, it->first), hi = std::max<u64>(hi, u64{it->first} + it->second.size);
            joined.emplace_back(it->first, std::move(it->second));
            it = copies.erase(it);
        } else ++it;
    }
    std::sort(joined.begin(), joined.end(), [](const auto &a, const auto &b) { return a.second.written < b.second.written; });
    return {lo, hi};
}

// Whether a memory export takes over the end of the kept copy at `base` (render_command::export_over): the copy goes on as what
// lies before the export's destination, which begins on a page of its own (core::leave_to_export).
bool export_cuts(const X::render_command &c, u32 base, u32 size) {
    const u64 end = u64{base} + size;
    return base < c.export_begin && end > c.export_begin && end <= u64{c.export_begin} + c.export_bytes &&
           std::ranges::any_of(c.rare().export_over, [&](const auto &o) { return o.first < end && o.second > c.export_begin; });
}
