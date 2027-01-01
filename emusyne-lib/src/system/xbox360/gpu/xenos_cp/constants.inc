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
