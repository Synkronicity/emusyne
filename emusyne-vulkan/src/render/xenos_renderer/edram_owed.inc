void xenos_renderer::owe_tiles(target &surface, target &owner, const pixel_rect &r, bool held) {
    for (const u32 k : view_tiles) {
        if (!edram_owed[k]) ++edram_owed_tiles;
        edram_owed[k] = surface.key;
        edram_owed_held[k] = held;
    }
    const auto [at, fresh] = owed_rects.try_emplace(surface.key, r);
    if (!fresh) at->second = {std::min(at->second.x0, r.x0), std::min(at->second.y0, r.y0), std::max(at->second.x1, r.x1), std::max(at->second.y1, r.y1)};
    // (Neither's next sync by its synced rectangle alone: the owner's meets the tiles, the surface's does not hold them.)
    owner.synced_at = 0;
    surface.synced_at = 0;
    ++owed_marked;
}

// The trip a view's resolve left owed (edram_owed): the surface takes its owed tiles, by the copy the resolve would have
// made (those it holds already, as they are), and whoever needs them next has them from it.
template <typename F>
void xenos_renderer::settle_owed(VkCommandBuffer cb, u64 surface, F &&end_pass) {
    const auto found = targets.find(surface);
    const auto rect = owed_rects.find(surface);
    if (found == targets.end() || rect == owed_rects.end()) {
        for (u32 k = 0; k < EDRAM_TILES; ++k)
            if (edram_owed[k] == surface) forget_owed(k);
        if (rect != owed_rects.end()) owed_rects.erase(rect);
        return;
    }
    target &s = found->second;
    const pixel_rect r = rect->second;
    owed_rects.erase(rect);
    const u32 tw = tile_width(s.msaa, wide_target(s.depth, s.format)), th = tile_height(s.msaa), per_row = (s.pitch + tw - 1) / tw;
    if (!per_row) return;
    // The rectangle's other tiles are not the surface's to take: its own for the walk, then their owners' again.
    std::vector<std::pair<u32, u64>> aside;
    bool carry = false;
    u64 marked = 0;
    for (u32 ty = static_cast<u32>(r.y0) / th; ty * th < static_cast<u32>(r.y1); ++ty)
        for (u32 tx = static_cast<u32>(r.x0) / tw; tx * tw < static_cast<u32>(r.x1) && tx < per_row; ++tx) {
            const u32 k = (s.base + ty * per_row + tx) % EDRAM_TILES;
            const u64 from = edram_owner[k];
            if (edram_owed[k] != surface) {
                if (from != s.key) aside.emplace_back(k, from), edram_owner[k] = s.key;
                continue;
            }
            forget_owed(k);
            if (from == s.key) continue;
            if (!edram_owed_held[k]) {
                carry = true;
                continue;
            }
            if (from && from != FILLED && from != marked) {
                if (const auto lost = targets.find(from); lost != targets.end()) lost->second.synced_at = 0;
                marked = from;
            }
            edram_owner[k] = s.key;
        }
    if (carry) {
        const u32 cause = sync_cause;
        sync_cause = 7;
        settling_owed = true;
        s.synced_at = 0;
        edram_sync(cb, s, r.x0, r.y0, r.x1, r.y1, end_pass, pixel_rect{});
        settling_owed = false;
        sync_cause = cause;
        ++owed_carried;
    }
    for (const auto &[k, owner] : aside) edram_owner[k] = owner;
    s.synced_at = 0;
    s.mirror_of = 0;
    ++owed_settled;
}
