// LOAD_ALU_CONSTANT from memory exports of the GPU's still to land: where the newest over it wrote all of it, the constants left
// to come (constant_from). Rise of the Tomb Raider works out its ambient light so (harmonics, 128 bytes an object, ~300 objects,
// four exports, each adding to the last's), then loads each object's before its draws: read before they had landed, the ice and
// snow came out cyan, blue and yellow; waited for, ~14 ms of a picture's 45 (2026-12-16).
bool core::load_coming(u32 address, u32 first, u32 words) {
    static const bool off = test_env("XBOX360_EXPORT_READS") && test_env("XBOX360_EXPORT_READS")[0] == '0';
    const u64 b = address & 0x1ffffffcu, e = b + 4ull * words;
    // (While a dump runs they are waited for: it writes each draw's constants as the register file has them, and its replay had
    // drawn with older ones.)
    if (off || dumper || pending.empty() || !pending.any_exported() || !words || first + words > 0x800 || e > port.ram_size || !pending.covers(b, e)) return false;
    const pending_surface *home = nullptr;
    const auto &slim = pending.slims();
    for (size_t n = slim.size(); n-- > 0 && !home;)
        if (b < slim[n].end && e > slim[n].begin) home = &pending[n];
    if (!home || !home->exported || home->begin > b || home->end < e) return false;
    if (renderer.retired_serial && home->serial <= renderer.retired_serial(renderer.context)) return false; // in RAM (land_pending lets it go)
    for (u32 n = 0; n < words; ++n) {
        const u32 w = first + n;
        constants_coming += !constant_from[w];
        constant_from[w] = static_cast<u32>(b) + 4 * n + 1;
        constant_serial[w] = home->serial;
        constant_rows_coming[w >> 8] |= u64{1} << ((w >> 2) & 63);
    }
    return true;
}

void core::constant_written(u32 word) {
    if (!constant_from[word]) return;
    constant_from[word] = 0;
    --constants_coming;
    const u32 row = word & ~3u;
    if (!(constant_from[row] | constant_from[row + 1] | constant_from[row + 2] | constant_from[row + 3])) constant_rows_coming[word >> 8] &= ~(u64{1} << ((word >> 2) & 63));
}

// Those whose exports have landed (up to serial `retired`): RAM's now.
void core::constants_landed(u64 retired) {
    if (!constants_coming) return;
    for (u32 k = 0; k < 8; ++k)
        for (u64 rows = constant_rows_coming[k]; rows; rows &= rows - 1) {
            const u32 row = (k * 64 + static_cast<u32>(std::countr_zero(rows))) * 4;
            for (u32 w = row; w < row + 4; ++w) {
                if (!constant_from[w] || constant_serial[w] > retired) continue;
                u32 v;
                std::memcpy(&v, port.ram + (constant_from[w] - 1), 4);
                file[0x4000 + w] = __builtin_bswap32(v);
                constant_written(w);
            }
        }
}

void core::note_constant_reads(render_command &c) const {
    const auto from = [&](u32 base, u32 rows) {
        for (u32 k = base / 256; k < (base + 4 * rows + 255) / 256; ++k)
            for (u64 some = constant_rows_coming[k]; some; some &= some - 1) {
                const u32 row = (k * 64 + static_cast<u32>(std::countr_zero(some))) * 4;
                if (row >= base + 4 * rows) return;
                for (u32 w = row; w < row + 4; ++w) {
                    if (!constant_from[w]) continue;
                    if (!c.rare().constant_reads.empty())
                        if (auto &last = c.rare_to_set().constant_reads.back(); last.to + last.words == w && last.address + 4 * last.words == constant_from[w] - 1 && last.serial == constant_serial[w]) {
                            ++last.words;
                            continue;
                        }
                    c.rare_to_set().constant_reads.push_back({w, 1, constant_from[w] - 1, constant_serial[w]});
                }
            }
    };
    if (c.vs) from(0, c.vs->constants);
    if (c.ps) from(0x400, c.ps->constants);
}

// Constants the CPU is to work with itself (a memory export it makes, or tries): any still to come waited for.
bool core::constants_here(const shader *vs, const char *reason, char *why, size_t why_size) {
    if (!constants_coming || !vs) return true;
    render_command c;
    c.vs = std::shared_ptr<const shader>(std::shared_ptr<const shader>(), vs);
    note_constant_reads(c);
    return c.rare().constant_reads.empty() || settle_pending(reason, why, why_size);
}
