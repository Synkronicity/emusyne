void set_kept_bits(const std::atomic<u64> *bits) { kept_bitmap = bits; }
bool resolves_kept{};
void resolves_will_be_kept(bool kept) { resolves_kept = kept; }

// Textures drawn from while the kept resolves in them were in more than one of the renderer's copies, a gap between those: a
// 1600x1600 shadow atlas of four 800x800 quarters, each resolved by itself, where only two that do not touch were drawn anew
// (Red Dead Redemption loading its first town: the atlas put into RAM and its quarters started again, 16 MB a time, 469
// times, one after another for 7.8 s, and the game took its GPU for hung). A resolve at such a texture's base then takes the
// whole texture as its extent, so its copy and the other quarters' are one. For so many resolves, then found again.
namespace {
struct straddled_texture {
    u32 address{}, bytes{}, pitch{}, left{};
};
std::array<straddled_texture, 8> straddled{};
u32 straddled_next{};
bool straddle_on() {
    // XBOX360_STRADDLE=0: every one put into RAM, as before 2026-12-22.
    static const bool on = !(test_env("XBOX360_STRADDLE") && test_env("XBOX360_STRADDLE")[0] == '0');
    return on;
}
void note_straddled(u32 address, u32 bytes, u32 pitch) {
    const auto have = std::find_if(straddled.begin(), straddled.end(), [&](const straddled_texture &t) { return t.address == address && t.bytes == bytes; });
    (have != straddled.end() ? *have : straddled[straddled_next++ % straddled.size()]) = {address, bytes, pitch, 4096};
}
} // namespace
// Textures gathered from the renderer's copies and RAM (render_command::gathered), for the exit report.
std::atomic<u64> textures_gathered{};
bool any_page_kept(u64 begin, u64 end) {
    if (!kept_bitmap || end <= begin) return true;
    for (u64 page = begin >> 12; page <= (end - 1) >> 12;) {
        const u64 bits = kept_bitmap[page >> 6].load(std::memory_order_acquire) >> (page & 63);
        const u64 left = std::min<u64>(64 - (page & 63), ((end - 1) >> 12) - page + 1);
        if (left == 64 ? bits : bits & ((u64{1} << left) - 1)) return true;
        page += left;
    }
    return false;
}
// The resolve census's frames (XBOX360_RESOLVE_CENSUS): set by the command processor a draw at a time.
std::atomic<bool> texture_census_now{false};
