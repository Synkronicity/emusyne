// A constant a texture fetch that runs reads, a texture's in all but its type (UCODE::fetched_as_texture's type 0), typed
// as one in the command: capture, its debugging aids and the renderer take it as the texture it is.
void type_texture_constants(u32 *fetch, const std::shared_ptr<const shader> &s, const u32 *file) {
    if (!s || !s->parsed) return;
    const u64 met = s->met(file + UCODE::BOOL_BASE);
    for (const auto &t : s->texture_reads) {
        if (!shader::runs(t.guard, met)) continue;
        u32 *const c = fetch + 6 * t.slot;
        if ((c[0] & 3) != 0 || !UCODE::fetched_as_texture(c)) continue;
        c[0] |= 2;
        report_unmodelled("xenos draw", "a texture fetch's constant of type 0, a texture's in all else: taken as a texture (Mass "
                                        "Effect 3's films, in colour on the console; the chip's own rule has no source)", 0);
    }
}

// A texture's key: its bytes', by its layout's hash (`seed`), its mip levels' with them; of the regions `map` gives ranges in,
// those ranges' alone (what else lies there changes nothing it shows).
static u64 texture_key(texture_index &idx, const u8 *ram, u64 ram_size, u32 address, u32 bytes, u64 seed, u32 mip_address, u32 mip_bytes, u32 mip_count,
                       const texel_map *map) {
    const auto part = [&](u32 at, u32 n, u64 part_seed, const std::vector<byte_range> *only) {
        return kept_region_key(idx, idx.run, ram, ram_size, at, n, only ? part_seed ^ map->salt : part_seed, "a texture", idx.log_kept, idx.hashed, nullptr, only);
    };
    u64 key = part(address, bytes, seed, map && !map->base.empty() ? &map->base : nullptr);
    if (!mip_count) return key;
    const u32 whole = map && !map->mips.empty() ? map->mips_from : mip_bytes;
    u64 mips = whole ? part(mip_address, whole, seed + 1, nullptr) : 0;
    if (whole < mip_bytes) mips = std::rotl(mips, 17) ^ part(mip_address + whole, mip_bytes - whole, seed + 2, &map->mips);
    return key ^ (mips * 0xC2B2AE3D27D4EB4Full + mip_count);
}

// A fetch constant whose texture was found to be the renderer's picture of a resolve, or its copy's bytes, while the pending
// resolves stand as they were (pending_list's version) and the CPU has taken back no page of it: a scene's draws read the same few
// shadow maps by the thousand, and each had gone through all of what tells one (6% of the command processor's time in Red Dead
// Redemption's town).
struct pictured_texture {
    std::array<u32, 6> words{};
    u32 dimension{};
    u32 address{}, bytes{};
    u64 version{};
    u32 link{}, view{}, copy{}; // as render_command's texture_links, texture_link_view and texture_pending
};
static pictured_texture &pictured_at(const u32 *words, u32 dimension) {
    static std::array<pictured_texture, 256> all;
    return all[((words[1] ^ words[2] * 0x9E3779B1u ^ words[0] >> 22 ^ dimension) * 0x85EBCA77u) >> 24];
}
