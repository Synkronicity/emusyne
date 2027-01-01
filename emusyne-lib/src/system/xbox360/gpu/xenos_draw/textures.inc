namespace {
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

// The textures a shader's fetches read: 2D, 8, 8:8:8:8, DXT or 32-bit float, unsigned and normalised so far.
bool copy_textures(const shader &s, u64 met, const u8 *ram, u64 ram_size, render_command &out, char *why, size_t why_size) {
    // The index's epoch (0: none: no session of the write log, a dump noting what is read, XBOX360_TEXTURE_EPOCH=0).
    static const bool epochs = !recent_keys_off() && !(test_env("XBOX360_TEXTURE_EPOCH") && test_env("XBOX360_TEXTURE_EPOCH")[0] == '0');
    const auto epoch_now = [&]() -> u64 {
        if (!epochs || !held_textures || !jsm::g_ram_write_log.in_session() || g_reads || texture_census_now.load(std::memory_order_relaxed)) return 0;
        return held_textures->epoch_now(jsm::g_ram_write_log.changes(), unsettled_list ? unsettled_list->version_now() : 0);
    };
    u64 epoch = epoch_now();
    // The records its known textures' keys will be asked of (texture_key), all of them at once.
    if (held_textures && !held_textures->known.empty())
        for (const auto &t : s.texture_reads) {
            const u32 *const c = &out.fetch[6 * t.slot];
            const auto &known = held_textures->known_at(c, t.dimension);
            if (!known.bytes || known.map || (epoch && known.epoch == epoch) || __builtin_memcmp(known.words.data(), c, sizeof known.words)) continue;
            region_ahead(*held_textures, c[1] & ~0xfffu, known.bytes, known.seed);
            if (known.mip_count) region_ahead(*held_textures, c[5] & ~0xfffu, known.mip_bytes, known.seed + 1);
        }
    for (const auto &t : s.texture_reads) {
        if (!shader::runs(t.guard, met) || t.query >= 3) continue;
        const u32 slot = t.slot;
        const bool met_before = out.texture_slots >> slot & 1;
        out.texture_slots |= 1u << slot;
        if (met_before && (out.textures[slot] >= 0 || out.texture_links[slot] || out.texture_keys[slot] || out.texture_pending[slot])) continue;
        u32 *const c = &out.fetch[6 * slot];
        if ((c[0] & 3) != 2) {
            // A fetch from a slot whose constant is not a texture's (BioShock Infinite's first draws
            // after its logos: a vertex buffer's constant in the slot): the blank texture bound,
            // zeros, as what the chip fetches from such a constant has no source. The first one's
            // shader printed, to tell a fetch the program never reaches from one it does.
            static bool told = false;
            if (!told) {
                told = true;
                std::fprintf(stderr, "[xenos draw] a texture fetch from slot %u, whose constant is not a texture's (%08x %08x): the %s shader (%zu words):",
                             slot, c[0], c[1], s.pixel ? "pixel" : "vertex", s.words.size());
                for (size_t i = 0; i < s.words.size(); ++i) std::fprintf(stderr, "%s%08x", i % 12 ? " " : "\n[xenos draw]   ", s.words[i]);
                std::fprintf(stderr, "\n");
            }
            report_unmodelled("xenos draw", "a texture fetch from a fetch constant not of the texture type: the blank texture (zeros; what the chip fetches has no source)", c[0] & 3);
            continue;
        }
        // Known by its constant, its bytes RAM's as they were then, and held.
        texture_index::known_texture *const known = held_textures ? &held_textures->known_at(c, t.dimension) : nullptr;
        if (known && known->bytes && known->dimension == t.dimension && !__builtin_memcmp(known->words.data(), c, sizeof known->words) &&
            !texture_census_now.load(std::memory_order_relaxed)) {
            ++held_textures->known_asked;
            if (epoch && known->epoch == epoch && epoch == held_textures->epoch) {
                ++held_textures->known_stood;
                out.texture_keys[slot] = known->held->key;
                known->held->used = ++held_textures->use;
                continue;
            }
            const u32 address = c[1] & ~0xfffu, mip_address = c[5] & ~0xfffu;
            if (!overlaps_pending(address, known->bytes) && !(known->mip_count && overlaps_pending(mip_address, known->mip_bytes))) {
                texture_index &idx = *held_textures;
                if (!epoch || epoch != idx.epoch) epoch = epoch_now(); // (before the log is asked)
                const u64 asked = idx.key_calls, stood = idx.key_recent;
                const u64 key = texture_key(idx, ram, ram_size, address, known->bytes, known->seed, mip_address, known->mip_bytes, known->mip_count,
                                            known->map ? &idx.texel_maps[known->map - 1] : nullptr);
                if (!(known->held && known->held->key == key)) known->held = idx.held.find(key);
                if (known->held) {
                    out.texture_keys[slot] = key;
                    known->held->used = ++idx.use;
                    // (Every region's key vouched for by the log since `epoch` was read: not one hashed just now.)
                    known->epoch = idx.key_calls - asked == idx.key_recent - stood ? epoch : 0;
                    continue;
                }
            }
        }
        if (const u32 plain = texture_plain_format(c[1] & 0x3f); plain != (c[1] & 0x3f)) [[unlikely]] {
            report_unmodelled("xenos draw", "a texture in a format with another's texels (8_A, 8_B, 8:8:8:8_A): read as 8 or 8:8:8:8 (inferred)", c[1] & 0x3f);
            c[1] = (c[1] & ~0x3fu) | plain;
        }
        // XBOX360_KNOWN_PICTURES=0 (a test switch): each asked anew.
        static const bool known_pictures = !(test_env("XBOX360_KNOWN_PICTURES") && test_env("XBOX360_KNOWN_PICTURES")[0] == '0');
        pictured_texture *const picture = known_pictures && unsettled_list && !texture_census_now.load(std::memory_order_relaxed) ? &pictured_at(c, t.dimension) : nullptr;
        if (picture && picture->version == unsettled_list->version_now() && picture->dimension == t.dimension &&
            !__builtin_memcmp(picture->words.data(), c, sizeof picture->words) && !partly_taken(picture->address, picture->bytes)) {
            out.texture_links[slot] = picture->link, out.texture_link_view[slot] = picture->view, out.texture_pending[slot] = picture->copy;
            continue;
        }
        const std::array<u32, 6> asked{c[0], c[1], c[2], c[3], c[4], c[5]}; // (a 1D texture's are rewritten below)
        const auto pictured = [&](u32 address, u32 bytes) {
            if (picture) *picture = {asked, t.dimension, address, bytes, unsettled_list->version_now(), out.texture_links[slot], out.texture_link_view[slot], out.texture_pending[slot]};
        };
        if ((c[0] >> 2) & 0xff) {
            if (!texture_float_texels(c[1] & 0x3f) && !texture_float_vector(c[1] & 0x3f) && !texture_normalised(c[1] & 0x3f) && !texture_signed_bytes(c))
                report_unmodelled("xenos draw", "a texture's biased or gamma components, or signed ones beside others: from its 8-bit unsigned texels after "
                                            "filtering (gamma by Xenos's piecewise-linear curve)", (c[0] >> 2) & 0xff);
        }
        const u32 format = c[1] & 0x3f;
        if (format != TF_8_8_8_8 && format != TF_8 && format != TF_8_8 && !texture_as16(format) && !texture_packed16(format) && !texture_float_texels(format) && !texture_float_vector(format) &&
            !texture_normalised(format) && !texture_compressed(format))
            return fail(why, why_size, "a texture's format", format);
        if (texture_depth(format))
            report_unmodelled("xenos draw", "a depth texture (24:8): its depth as one red float, the stencil not read", format);
        if (texture_half_expand(format))
            report_unmodelled("xenos draw", "a 16-bit _EXPAND texture: its texels as halves, as 16:16 or 16:16:16:16 float (Xenia's host formats; "
                                            "what the expansion changes in filtering has no source)", format);
        // A normalised format's integer number format (Far Cry 3's): its stored values unscaled, by sign.
        if ((c[3] & 1) && texture_normalised(format))
            report_unmodelled("xenos draw", "a 16-bit or packed texture's integer number format: its stored values as floats, filtered as those", c[3]);
        if (texture_normalised(format) && ((c[0] >> 2) & 0xff) && (((c[0] >> 2) & 0xaa) & (((c[0] >> 2) & 0x55) << 1)))
            report_unmodelled("xenos draw", "a 16-bit or 2:10:10:10 texture's gamma components: read as unsigned", c[0]);
        if ((c[3] & 1) && !texture_float_texels(format) && !texture_float_vector(format))
            report_unmodelled("xenos draw", "a texture's integer number format: its 8-bit components' stored values (xenos_texel_signs)");
        // The exponent adjust (dword 3 bits 13-18, signed): what is fetched times 2^n, by the shader
        // (xenos_texel_signs) where the renderer's decode has not applied it. A float format's too
        // (inferred: whether the chip scales floats has no source).
        if (((c[3] >> 13) & 0x3f) && (texture_float_texels(format) || texture_float_vector(format)))
            report_unmodelled("xenos draw", "a float texture's exponent adjust: its values times 2^n as the others' (inferred)", c[3]);
        // The fetch constant's own swizzle (dword 3 bits 1-12, three bits a component: 0-3 X-W, 4 zero,
        // 5 one; Xenia's TextureSwizzle) maps Direct3D's formats (A8, L8, the ARGB orders) onto the
        // texels: applied by the renderer's views (xenos_renderer::swizzled_view).
        // 2D, or a cube map (its six faces one after another: face_stride).
        // A 1D texture (its width dword 2 bits 0-23; Fable II's): rewritten in the captured constant as
        // a 2D one a row tall, the renderer's alike (the shader's 1D fetches sample its row's middle).
        if (((c[5] >> 9) & 3) == 0) {
            const u32 width = (c[2] & 0xffffff) + 1;
            if (width > 8192) return fail(why, why_size, "a 1D texture wider than 8,192 texels", c[2]);
            c[2] = (c[2] & ~0x3ffffffu) | (width - 1);
            c[5] = (c[5] & ~(3u << 9)) | (1u << 9);
        }
        const u32 dimension = (c[5] >> 9) & 3;
        // A stacked texture (a 2D array, dword 1 bit 10): its layers 2D surfaces one after another from
        // 4 KB boundaries, as a cube's faces; fetched as a 3D texture (tfetch3D), its W the layer,
        // normalised as a 3D texture's, filtered between layers by the volume filters (Xenia's
        // notes). BioShock Infinite's colour grading: 16 layers of 16x16, each resolved from a 16x16
        // block of one 512x16 target.
        const bool stacked = dimension == 1 && ((c[1] >> 10) & 1);
        if (stacked && t.dimension != 2) return fail(why, why_size, "a stacked texture fetched other than as 3D", c[1]);
        if ((dimension == 2 || stacked) && (c[4] & 1) != ((c[4] >> 1) & 1))
            report_unmodelled("xenos draw", "a 3D or stacked texture's volume filters, magnifying and minifying, differing: "
                                            "between layers by the minifying one", c[4]);
        // Clamp modes (Xenia's ClampMode): 0-2 and 6 (clamp to border, its colour dword 5 bits 0-1) the
        // host's own; 3 and 5 (mirror clamp to edge, to half way) as mirrored repeat, 4 (clamp to half
        // way) as clamp to edge, 7 (mirror clamp to border) as clamp to border (reported).
        for (u32 clamp : {(c[0] >> 10) & 7, (c[0] >> 13) & 7, dimension == 2 ? (c[0] >> 16) & 7 : 0})
            if (clamp == 3 || clamp == 4 || clamp == 5 || clamp == 7)
                report_unmodelled("xenos draw", "a texture's clamp mode the host lacks (mirror clamp, half way): the nearest host mode", clamp);
        if (((c[3] >> 19) & 3) > 1 || ((c[3] >> 21) & 3) > 1) return fail(why, why_size, "a texture's filters other than point and linear", c[3]);
        const u32 address = c[1] & ~0xfffu, pitch = ((c[0] >> 22) & 0x1ff) * 32;
        // A 3D texture's size: 11, 11 and 10 bits (width, height, depth); 2D and cube: 13 and 13.
        const u32 width = dimension == 2 ? (c[2] & 0x7ff) + 1 : (c[2] & 0x1fff) + 1;
        const u32 height = dimension == 2 ? ((c[2] >> 11) & 0x7ff) + 1 : ((c[2] >> 13) & 0x1fff) + 1;
        const u32 depth = dimension == 2 ? ((c[2] >> 22) & 0x3ff) + 1 : stacked ? ((c[2] >> 26) & 0x3f) + 1 : 1;
        if (!pitch || width > pitch) return fail(why, why_size, "a texture wider than its pitch", c[0]);
        const bool tiled = c[0] >> 31;
        // A small texture with a packed tail (its smaller side 16 texels or less): its base at its place
        // in the tail (xenos_texture.h packed_place), the rows above it copied too.
        u32 base_x = 0, base_y = 0;
        if ((dimension == 1 || dimension == 3) && ((c[5] >> 11) & 1) && packed_place(width, height, 0, texture_compressed(format) ? 4 : 1, base_x, base_y)) {
            report_unmodelled("xenos draw", "a texture with packed mips small enough to sit in its tail: its base at its place there, "
                                            "its other levels not read (the base's own surface)");
        }
        const u32 face = surface_bytes(format, pitch, height + base_y, tiled);
        // A 3D texture: copied as its slices rounded up to four, each a 2D surface (the XDK's 3D tiling
        // groups slices by four), so the copy spans it whatever its true layout; the renderer reads
        // each slice as a 2D surface, which the 3D tiling is not.
        // A tiled 3D texture of 32-bit texels and slices up to 32x32: the renderer reads it by the 3D layout
        // (xenos_tiling.h tiled_offset_3d_32); its copy, slices rounded up to four at 4 KB each, spans it.
        if (dimension == 2 && tiled && !(texel_bytes_log2(format) == 2 && !texture_compressed(format) && pitch == 32 && width <= 32 && height <= 32))
            report_unmodelled("xenos draw", "a tiled 3D texture of another shape than 32-bit texels in 32x32 slices: each slice read as a "
                                            "2D surface, one after another from 4 KB boundaries (its 3D tiling not known)", depth);
        const u32 slices = dimension == 3 ? 6 : dimension == 2 ? ((depth + 3) & ~3u) : depth;
        // A cube's faces, a stacked texture's layers and a linear 3D texture's slices a slice stride apart
        // (rows rounded to 32 blocks); a tiled 3D texture's slices from 4 KB boundaries (below).
        const u32 slice_gap = dimension == 2 ? volume_stride(format, pitch, height, tiled) : slice_stride(format, pitch, height, tiled);
        const u32 bytes = (slices - 1) * slice_gap + face;
        // XBOX360_RESOLVE_CENSUS: each texture its frames' draws read, and how (link: the resolve's
        // picture; pending: decoded from its GPU copy; overlay: RAM's bytes with the copy's over them;
        // settle: waited for; ram: no pending resolve overlaps it).
        const auto census = [&](const char *path) {
            if (!texture_census_now.load(std::memory_order_relaxed)) return;
            if (census_at == ~0u) {
                if (!census_dests.contains(address)) return;
                char token[64];
                std::snprintf(token, sizeof token, "%x:%c", address >> 12, path[0]);
                census_tokens.emplace_back(token);
                return;
            }
            if (census_at) {
                if (address != census_at) return;
                char token[64];
                std::snprintf(token, sizeof token, "%c%s%ux%u", path[0], width == 640 && height == 360 ? "" : "@", width, height);
                census_tokens.emplace_back(width == 640 && height == 360 ? std::string(1, path[0]) : std::string(token));
                return;
            }
            u32 serials = 0;
            u64 newest = 0;
            for (const auto &p : unsettled)
                if (u64{address} < p.end && u64{address} + bytes > p.begin) ++serials, newest = std::max(newest, p.serial);
            std::fprintf(stderr, "[xenos texture census] slot %u at %08x format %u %ux%u pitch %u%s endian %u bytes %08x: %s (%u pending over it, newest %llu)\n",
                         slot, address, format, width, height, pitch, tiled ? " tiled" : "", (c[1] >> 6) & 3, bytes, path, serials,
                         static_cast<unsigned long long>(newest));
        };
        bool pends = overlaps_pending(address, bytes);
        if (!pends) census("ram");
        // Its bytes in more than one place, the renderer's copies and RAM: put together there (render_command::gathered), nothing
        // copied back. (Where the copies were more than one, or the CPU had taken a page of them, the copies had gone into RAM
        // whole and begun again at the next resolve: Red Dead Redemption's shadow atlas, 16 MB some 450 times, one after another
        // for over 6 s, and the game took its GPU for hung.) XBOX360_GATHER=0 (a test switch): so still.
        static const bool gathers = !(test_env("XBOX360_GATHER") && test_env("XBOX360_GATHER")[0] == '0');
        static std::vector<std::pair<u32, u32>> parts;
        const auto gather = [&]() -> int { // 1: done, 0: it is RAM's alone, -1: not to be done so
            texture_index *const idx = held_textures;
            if (!gathers || !idx || !gpu_memory_on() || texture_gpu_kind(format) < 0 || u64{address} + bytes > ram_size ||
                !gather_parts(address, static_cast<u32>(bytes), parts)) return -1;
            if (parts.empty()) return 0;
            const u32 faces = slices, stride = faces > 1 ? slice_gap : 0;
            const u64 layout_words[3] = {u64{c[1] & 0xff} | u64{pitch} << 8 | u64{tiled} << 40 | u64{faces} << 41, u64{width} << 32 | height,
                                         stride | texture_decode_bits(c) << 32};
            const u64 seed = XXH3_64bits(layout_words, sizeof layout_words) ^ 0x676174686572ull;
            u64 key = kept_region_key(*idx, idx->run, ram, ram_size, address, static_cast<u32>(bytes), seed, "a gathered texture", idx->log_kept, idx->hashed);
            for (const auto &p : slims())
                if (u64{address} < p.end && u64{address} + bytes > p.begin) {
                    const u64 w[3] = {key, p.serial, u64{p.begin} << 32 | p.end};
                    key = XXH3_64bits(w, sizeof w);
                }
            key = XXH3_64bits_withSeed(parts.data(), parts.size() * sizeof parts[0], key) | 1;
            out.texture_keys[slot] = key;
            if (auto *const have = idx->held.find(key)) {
                have->used = ++idx->use;
                return 1;
            }
            note_read(address, static_cast<u32>(bytes));
            // (An address no other copy has: its bytes are not that range's.)
            memory_copy rest{address | 1, {}};
            u32 at = address;
            for (const auto &[from, to] : parts) rest.bytes.insert(rest.bytes.end(), ram + at, ram + from), at = to;
            rest.bytes.insert(rest.bytes.end(), ram + at, ram + address + bytes);
            out.textures[slot] = static_cast<i32>(out.memory.size());
            out.memory.push_back(std::move(rest));
            for (const auto &[from, to] : parts) out.gathered.push_back({slot, from, to});
            out.texture_pending[slot] = address + 1;
            out.texture_overlay_begin[slot] = address, out.texture_overlay_end[slot] = static_cast<u32>(address + bytes);
            hold_decoded(*idx, key, u64{width} * height * faces * host_texel_bytes(c));
            ++textures_gathered;
            return 1;
        };
        if (pends && partly_taken(address, static_cast<u32>(bytes))) {
            const int done = gather();
            if (done > 0) {
                census("gathered");
                continue;
            }
            if (!done) pends = false;
        }
        if (pends && partly_taken(address, bytes)) {
            // Some of its pages are RAM's, the rest the copy's: all in RAM first.
            census("partly taken");
            out.needs_settle = true;
            out.needs_settle_begin = address, out.needs_settle_end = static_cast<u32>(std::min<u64>(u64{address} + bytes, 0xffffffffu));
            out.needs_settle_why = "a texture some of whose pages the CPU took back";
            return true;
        }
        if (pends) {
            // A resolve's whole surface, read as it was written (8:8:8:8, 2D, tiled, the same pitch,
            // size and byte order, from its origin): the renderer's picture of it. Else the bytes,
            // once the resolves are in RAM.
            // A depth resolve's picture stands for a 24:8 texture of its bytes: 24:8 where the depth target is 24-bit
            // unsigned normalised, 24:8 float where it is 20e4 (the picture holds each texel as that format decodes it).
            // An 8:8:8:8 one is read at 16 bits a component too: the same values, each byte times 257 of 65535
            // (XBOX360_AS16_LINKS=0: those are decoded from the bytes). Not one whose bytes are not its picture's
            // (pending_surface::unlike): such a texture stays the bytes'.
            static const bool as16_links = !(test_env("XBOX360_AS16_LINKS") && test_env("XBOX360_AS16_LINKS")[0] == '0');
            // Nor one read as signed: a picture's texels are unsigned (texture_signed_bytes).
            const auto pictured_as = [&, as_signed = texture_signed_bytes(c)](const pending_surface &p) {
                if (as_signed) return false;
                if (p.depth) return format == (p.depth == 2 ? TF_24_8_FLOAT : TF_24_8);
                if (p.is_float) return format == TF_32_FLOAT;
                return format == TF_8_8_8_8 || (as16_links && !p.unlike && format == TF_8_8_8_8_AS_16_16_16_16);
            };
            const pending_surface *link = nullptr;
            const auto &pending = slims(); // (the same order and indices as unsettled's)
            // What the list answers about this texture's range (pending_list::about: kept between draws). By value: a
            // later ask may take its place.
            const pending_list::answer here = unsettled_list->about(address, bytes);
            const auto links = [&](const pending_surface &p) {
                // (No rectangles: something else was resolved, or exported, over its bytes since.)
                return p.picture && p.rects_n && pictured_as(p) && dimension == 1 && !stacked && tiled && pitch == p.pitch &&
                       !p.rect_x && !p.rect_y && width == p.rect_w && height == p.rect_h && ((c[1] >> 6) & 3) == p.endian;
            };
            if (!here.more) {
                for (u32 k = 0; k < here.starts_n; ++k)
                    if (links(unsettled[here.starts[k]])) link = &unsettled[here.starts[k]];
            } else {
                for (size_t i = 0; i < pending.size(); ++i)
                    if (pending[i].begin == address && links(unsettled[i])) link = &unsettled[i];
            }
            // A strip read by itself: decoded from its bytes now, with a picture of its own from its next resolve on.
            for (u32 k = 0; k < here.starts_n && !link; ++k)
                if (const pending_surface &p = unsettled[here.starts[k]]; p.spared && pictured_as(p) && dimension == 1 && !stacked && tiled && pitch == p.pitch &&
                                                                          width <= p.pitch && height <= p.height && ((c[1] >> 6) & 3) == p.endian)
                    out.strip_wanted = address + 1;
            // Composed (XBOX360_COMPOSED_LINKS=0: none): the newest resolve into this address holds a picture of the whole
            // surface, and the rectangles it stands for cover the texture's texels from the origin (the same pitch, tiled,
            // 2D); its bytes in the same order of 32, or an 8:8:8:8 texture's in the other (8in32 against none).
            bool reversed = false;
            static const bool composed_links = [] {
                const char *v = test_env("XBOX360_COMPOSED_LINKS");
                return !v || v[0] != '0';
            }();
            if (!link && composed_links && dimension == 1 && !stacked && tiled) {
                const pending_surface *q = nullptr;
                if (!here.more) {
                    if (here.starts_n) q = &unsettled[here.starts[here.starts_n - 1]];
                } else {
                    for (size_t i = pending.size(); i-- > 0 && !q;)
                        if (pending[i].begin == address) q = &unsettled[i];
                }
                const u32 texture_endian = (c[1] >> 6) & 3;
                // XBOX360_REVERSED_LINKS=1: also an 8:8:8:8 texture reading the bytes in the other order of 32 (its view's
                // components reversed). Off: no game seen needing it, the reversal not checked against a decode.
                static const bool reversed_links = test_env("XBOX360_REVERSED_LINKS") && test_env("XBOX360_REVERSED_LINKS")[0] == '1';
                const bool order = q && (texture_endian == q->endian ||
                                         (reversed_links && !q->is_float && !q->depth &&
                                          ((texture_endian == 2 && q->endian == 0) || (texture_endian == 0 && q->endian == 2))));
                if (q && q->picture && q->rects_n && order && pictured_as(*q) && pitch == q->pitch &&
                    width <= q->pitch && height <= q->height) {
                    // (Else one resolved in part over what another surface left there: XBOX360_PART_LINKS=0: made from the bytes.)
                    static const bool part_links = !(test_env("XBOX360_PART_LINKS") && test_env("XBOX360_PART_LINKS")[0] == '0');
                    if (rects_cover(*q, width, height) || (part_links && rest_is_anothers(unsettled, *q))) {
                        link = q;
                        reversed = texture_endian != q->endian;
                    }
                }
                // XBOX360_LINK_WHY=address: each texture there not linked, with the newest resolve into it (its first 200).
                static const u32 why_at = test_env("XBOX360_LINK_WHY") ? static_cast<u32>(std::strtoul(test_env("XBOX360_LINK_WHY"), nullptr, 16)) : 0;
                static u32 why_lines = 0;
                if (!link && why_at == address && why_lines < 200) {
                    ++why_lines;
                    std::fprintf(stderr, "[xenos link why] %08x format %u %ux%u pitch %u endian %u: ", address, format, width, height, pitch, texture_endian);
                    if (!q) std::fprintf(stderr, "no pending resolve begins there\n");
                    else {
                        std::fprintf(stderr, "newest picture %d float %d pitch %u height %u endian %u swap %d rects %u:", int(q->picture), int(q->is_float), q->pitch,
                                     q->height, q->endian, int(q->swap), q->rects_n);
                        for (u32 i = 0; i < q->rects_n; ++i) std::fprintf(stderr, " (%u,%u %ux%u)", q->rects[i][0], q->rects[i][1], q->rects[i][2], q->rects[i][3]);
                        u32 others = 0;
                        for (const auto &p : unsettled)
                            if (u64{address} < p.end && u64{address} + bytes > p.begin) ++others;
                        std::fprintf(stderr, "; %u pending over it\n", others);
                    }
                }
            }
            // XBOX360_LINK_CENSUS=1: each kind of texture read from a pending resolve that its
            // picture does not stand for (decoded from the GPU copy, or settled), at its 1st, 100th
            // and 10,000th time: its layout and the resolve's it overlaps.
            static const bool link_census = test_env("XBOX360_LINK_CENSUS") != nullptr;
            if (link_census && !link) {
                static std::map<std::string, u64> seen;
                const pending_surface *near = nullptr;
                for (const auto &p : unsettled)
                    if (u64{address} < p.end && u64{address} + bytes > p.begin) near = &p;
                char key[320];
                std::snprintf(key, sizeof key,
                              "format %u dim %u%s %ux%u pitch %u%s endian %u offset %d; resolve %ux%u at (%u,%u) pitch %u endian %u picture %d float %d",
                              format, dimension, stacked ? " stacked" : "", width, height, pitch, tiled ? " tiled" : "", (c[1] >> 6) & 3,
                              near ? static_cast<i32>(address - near->begin) : 0, near ? near->rect_w : 0, near ? near->rect_h : 0,
                              near ? near->rect_x : 0, near ? near->rect_y : 0, near ? near->pitch : 0, near ? near->endian : 0,
                              near ? int(near->picture) : -1, near ? int(near->is_float) : -1);
                const u64 n = ++seen[key];
                if (n == 1 || n == 100 || n == 10000) std::fprintf(stderr, "[xenos link] %llu: %s\n", static_cast<unsigned long long>(n), key);
            }
            // XBOX360_NO_PENDING_AT=address[,address...] (a debugging aid): a texture there never decoded from a GPU
            // copy (settled and read from RAM instead), to tell that path's decode from the rest.
            static const std::vector<u32> no_pending_at = [] {
                std::vector<u32> v;
                for (const char *e = test_env("XBOX360_NO_PENDING_AT"); e && *e;) {
                    char *end{};
                    v.push_back(static_cast<u32>(std::strtoul(e, &end, 16)));
                    e = *end == ',' ? end + 1 : end;
                    if (end == e && *e != ',') break;
                }
                return v;
            }();
            if (!link && gpu_memory_on() && std::find(no_pending_at.begin(), no_pending_at.end(), address) == no_pending_at.end()) {
                // Every pending resolve it overlaps kept in one of the renderer's GPU copies (one
                // region), its bytes within the range that region's pending resolves span: decoded
                // there from what the resolves wrote.
                const u32 region = here.region;
                const bool one = here.one;
                const u64 lo = here.lo, hi = here.hi;
                if (one && region && texture_gpu_kind(format) >= 0) {
                    out.texture_pending[slot] = address + 1;
                    if (lo <= address && u64{address} + bytes <= hi) {
                        census("pending");
                        if (dimension && !out.strip_wanted) pictured(address, bytes);
                        continue;
                    }
                    census("overlay");
                    // Running past that range (rows past the resolves' extent, or earlier resolves'
                    // strips retired since): the rest is in RAM. Its bytes as they are, the range's
                    // laid over them from the copy.
                    out.texture_overlay_begin[slot] = static_cast<u32>(std::max<u64>(lo, address));
                    out.texture_overlay_end[slot] = static_cast<u32>(std::min<u64>(hi, u64{address} + bytes));
                    // Keyed as a texture is (XBOX360_OVERLAY_KEYS=0: not, copied for each draw as before
                    // 2026-12-14): by its bytes in RAM (the write log's key), the pending resolves over it
                    // (each a serial: what the copy's range holds) and the range. The renderer keeps its
                    // decode under the key (texture_cache): a draw naming a key the index holds binds that,
                    // copied and decoded only when one of those changes. Far Cry 3 renders one 64x64 cell of a
                    // 1024x1024 atlas a frame; each of ~50 draws a frame reading the atlas had copied its 4 MB,
                    // the renderer uploading and decoding it again (2.6 GB a second).
                    static const bool overlay_keys = [] {
                        const char *v = test_env("XBOX360_OVERLAY_KEYS");
                        return !v || v[0] != '0';
                    }();
                    if (texture_index *idx = held_textures; idx && overlay_keys) {
                        const u32 faces = slices, stride = faces > 1 ? slice_gap : 0;
                        const u64 layout_words[3] = {u64{c[1] & 0xff} | u64{pitch} << 8 | u64{tiled} << 40 | u64{faces} << 41,
                                                     u64{width} << 32 | height, stride | texture_decode_bits(c) << 32};
                        const u64 seed = XXH3_64bits(layout_words, sizeof layout_words) ^ 0x6f7665726c6179ull;
                        u64 key = kept_region_key(*idx, idx->run, ram, ram_size, address, bytes, seed, "an overlaid texture", idx->log_kept,
                                                  idx->hashed);
                        for (const auto &p : pending)
                            if (u64{address} < p.end && u64{address} + bytes > p.begin) {
                                const u64 w[3] = {key, p.serial, u64{p.begin} << 32 | p.end};
                                key = XXH3_64bits(w, sizeof w);
                            }
                        {
                            const u64 w[2] = {key, u64{out.texture_overlay_begin[slot]} << 32 | out.texture_overlay_end[slot]};
                            key = XXH3_64bits(w, sizeof w) | 1;
                        }
                        out.texture_keys[slot] = key;
                        if (auto *const have = idx->held.find(key)) {
                            // Held: bound by its key alone.
                            have->used = ++idx->use;
                            out.texture_pending[slot] = 0;
                            out.texture_overlay_begin[slot] = out.texture_overlay_end[slot] = 0;
                            continue;
                        }
                        if (!copy_memory(ram, ram_size, address, bytes, out, out.textures[slot], "an overlaid texture", why, why_size)) return false;
                        hold_decoded(*idx, key, u64{width} * height * faces * host_texel_bytes(c));
                        continue;
                    }
                    if (!copy_memory(ram, ram_size, address, bytes, out, out.textures[slot], "an overlaid texture", why, why_size)) return false;
                    continue;
                }
            }
            if (!link && gather() > 0) {
                census("gathered");
                continue;
            }
            if (!link) {
                census("settle");
                if (resolves_kept && !here.one && dimension == 1 && !stacked && tiled && straddle_on()) note_straddled(address, static_cast<u32>(bytes), pitch);
                out.needs_settle = true;
                out.needs_settle_begin = address, out.needs_settle_end = static_cast<u32>(std::min<u64>(u64{address} + bytes, 0xffffffffu));
                static char detail[256];
                const pending_surface *near = nullptr;
                for (const auto &p : unsettled)
                    if (u64{address} < p.end && u64{address} + bytes > p.begin) near = &p;
                std::snprintf(detail, sizeof detail,
                              "a texture in a pending resolve, not its whole surface (texture %08x format %u dim %u %ux%u pitch %u%s "
                              "endian %u; resolve %08x %ux%u at (%u,%u) pitch %u endian %u picture %d)",
                              address, format, dimension, width, height, pitch, tiled ? " tiled" : "", (c[1] >> 6) & 3,
                              near ? near->begin : 0, near ? near->rect_w : 0, near ? near->rect_h : 0, near ? near->rect_x : 0,
                              near ? near->rect_y : 0, near ? near->pitch : 0, near ? near->endian : 0, near ? int(near->picture) : -1);
                out.needs_settle_why = detail;
                return true;
            }
            census(reversed ? "link reversed" : "link");
            out.texture_links[slot] = address + 1;
            out.texture_link_view[slot] = (width & 0x3fff) | (height & 0x3fff) << 14 | (reversed ? 1u << 31 : 0u);
            if (!out.strip_wanted) pictured(address, bytes);
            continue;
        }
        // Its mip levels (a 2D, cube or stacked texture's, those stored on their own and a packed tail's;
        // not a 3D texture's): their bytes from the mip address, copied beside the base's,
        // the renderer's image given those levels. None where they lie in a pending resolve, or
        // with XBOX360_MIPS=0 (the base alone, as before 2026-12-09).
        static const bool mips_off = [] {
            const char *v = test_env("XBOX360_MIPS");
            return v && v[0] == '0';
        }();
        const u32 mip_address = c[5] & ~0xfffu;
        u32 mip_count = 0, mip_bytes = 0;
        bool mips_left = false; // it has some, not to be read now
        mip_level levels[MAX_MIP_LEVELS];
        if (!mips_off && (dimension == 1 || dimension == 3) && mip_address && ((c[4] >> 6) & 0xf)) {
            const u32 layers = dimension == 3 ? 6 : depth;
            mip_count = mip_levels(format, width, height, tiled, (c[5] >> 11) & 1, (c[4] >> 6) & 0xf, levels, layers);
            if (mip_count) mip_bytes = levels[mip_count - 1].offset + levels[mip_count - 1].bytes * layers;
            if (mip_count && (u64{mip_address} + mip_bytes > ram_size || overlaps_pending(mip_address, mip_bytes))) mip_count = mip_bytes = 0, mips_left = true;
        }
        // XBOX360_TEXTURE_LOG=1 (a debugging aid): each texture a draw binds, the first time its
        // address, format and size are seen: what XBOX360_DEBUG_ONE_TEXTURE's addresses pick from.
        static const bool texture_log = test_env("XBOX360_TEXTURE_LOG") != nullptr;
        if (texture_log) {
            static std::set<std::tuple<u32, u32, u32, u32>> seen;
            if (seen.emplace(address, format, width, height).second)
                std::fprintf(stderr, "[xenos draw] texture %08x format %02x %ux%u pitch %u%s dimension %u%s endian %u signs %02x swizzle %03x "
                                     "exp %d filters %02x aniso %u mips %08x..%u (%u levels)%s; dwords %08x %08x %08x %08x %08x %08x; in the %s shader's slot %u\n",
                             address, format, width, height, pitch, tiled ? " tiled" : "", dimension, stacked ? " stacked" : "", c[1] & 3,
                             (c[0] >> 2) & 0xff, (c[3] >> 1) & 0xfff, static_cast<i32>(c[3] << 13) >> 26, (c[3] >> 19) & 0x3f,
                             (c[3] >> 25) & 7, mip_address, (c[4] >> 6) & 0xf, mip_count, ((c[5] >> 11) & 1) ? " packed" : "", c[0], c[1],
                             c[2], c[3], c[4], c[5], s.pixel ? "pixel" : "vertex", slot);
        }
        if (texture_index *idx = held_textures) {
            // Its key, as the renderer's cache keys it (xenos_renderer::draw): its layout (format and
            // endian, pitch, tiling, size, faces and their stride, its mip levels) and its bytes (its
            // mips' too), hashed where they lie.
            if (u64{address} + bytes > ram_size) return fail(why, why_size, "a texture outside RAM", address);
            const u32 faces = slices, stride = faces > 1 ? slice_gap : 0;
            const u64 layout_words[3] = {u64{c[1] & 0xff} | u64{pitch} << 8 | u64{tiled} << 40 | u64{faces} << 41 | u64{mip_count} << 52,
                                         u64{width} << 32 | height, stride | texture_decode_bits(c) << 32};
            const u64 seed = XXH3_64bits(layout_words, sizeof layout_words);
            // Which of its bytes its texels come from, by its shape (a 3D texture's: all). XBOX360_TEXEL_KEYS=0 (a test switch): all.
            static const bool by_texels = !(test_env("XBOX360_TEXEL_KEYS") && test_env("XBOX360_TEXEL_KEYS")[0] == '0');
            u32 map = 0;
            if (by_texels && dimension != 2) {
                const u64 words[2] = {seed, u64{base_x} | u64{base_y} << 16 | u64{(c[5] >> 11) & 1} << 32 | u64{(c[4] >> 6) & 0xf} << 33};
                const u64 shape = XXH3_64bits(words, sizeof words);
                if (idx->texel_map_of.size() > 65536) idx->texel_map_of.clear(), idx->texel_maps.clear(), std::fill(idx->known.begin(), idx->known.end(), texture_index::known_texture{});
                const auto [found, is_new] = idx->texel_map_of.try_emplace(shape, 0u);
                if (is_new) {
                    texel_map made = map_texels(format, pitch, width, height, base_x, base_y, tiled, faces, slice_gap, bytes, levels, mip_count, mip_bytes);
                    made.salt = shape;
                    if (!made.base.empty() || !made.mips.empty()) idx->texel_maps.push_back(std::move(made)), found->second = static_cast<u32>(idx->texel_maps.size());
                }
                map = found->second;
            }
            // Its bytes hashed, or its last hash kept where the RAM write log saw no store to them.
            const u64 key = texture_key(*idx, ram, ram_size, address, bytes, seed, mip_address, mip_bytes, mip_count, map ? &idx->texel_maps[map - 1] : nullptr);
            out.texture_keys[slot] = key;
            if (known && !mips_left) {
                std::copy_n(c, 6, known->words.begin());
                known->bytes = bytes, known->mip_bytes = mip_bytes, known->seed = seed, known->held = nullptr, known->epoch = 0;
                known->dimension = static_cast<u8>(t.dimension), known->mip_count = static_cast<u8>(mip_count), known->map = map;
            }
            if (auto *const have = idx->held.find(key)) {
                have->used = ++idx->use;
                continue;
            }
            if (!copy_memory(ram, ram_size, address, bytes, out, out.textures[slot], "a texture (new key)", why, why_size)) return false;
            if (mip_count && !copy_memory(ram, ram_size, mip_address, mip_bytes, out, out.texture_mips[slot], "a texture's mips", why, why_size))
                return false;
            // The renderer's from this draw on; the least recently used dropped past the limit.
            const u32 bc = idx->blocks ? texture_bc(format) : 0;
            const u64 decoded = (u64{width} * height * faces * host_texel_bytes(c) * (mip_count ? 4 : 3) / 3) >> (!bc ? 0 : bc == 1 || bc == 4 ? 3 : 2);
            idx->hold(key, decoded);
            ++idx->textures_copied, idx->texture_bytes_copied += bytes + mip_bytes;
            continue;
        }
        if (!copy_memory(ram, ram_size, address, bytes, out, out.textures[slot], "a texture", why, why_size)) return false;
        if (mip_count && !copy_memory(ram, ram_size, mip_address, mip_bytes, out, out.texture_mips[slot], "a texture's mips", why, why_size))
            return false;
    }
    return true;
}
} // namespace
