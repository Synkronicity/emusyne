void xenos_renderer::words_cleared(target &t, i32 x0, i32 y0, i32 x1, i32 y1) {
    const i32 tw = static_cast<i32>(tile_width(t.msaa, false)), th = static_cast<i32>(tile_height(t.msaa)), per_row = (static_cast<i32>(t.pitch) + tw - 1) / tw;
    const i32 w = static_cast<i32>(t.width), h = static_cast<i32>(t.height);
    for (i32 ty = std::max(0, (y0 + th - 1) / th); ty * th < h && std::min(ty * th + th, h) <= y1; ++ty)
        for (i32 tx = std::max(0, (x0 + tw - 1) / tw); tx < per_row && tx * tw < w && std::min(tx * tw + tw, w) <= x1; ++tx)
            t.word_tile((t.base + static_cast<u32>(ty * per_row + tx)) % EDRAM_TILES, false);
}

bool xenos_renderer::depth_rounds(const X::render_command &c, const target *zt) const {
    if (!zt || !zt->words()) return false;
    const u32 dc = c.reg(CTX::RB_DEPTHCONTROL), test = (dc >> 4) & 7;
    const bool equal = test == 2 || test == 5;
    if (!(dc & 2) || !(equal || ((dc & 4) && zt->words_equal(batch_number))) || c.flat) return false;
    if (zt->samples == VK_SAMPLE_COUNT_1_BIT) return !equal || zt->unrounded_at <= zt->words_at || ((dc & 4) && zt->words_equal(batch_number));
    report_unmodelled("xenos renderer", "a draw testing for equal depth, or writing depth, among depths that came back from EDRAM's words in a multisampled "
                                        "target: its own not rounded as those are (it would take a run of the pixel shader for each sample)", zt->msaa);
    return false;
}
