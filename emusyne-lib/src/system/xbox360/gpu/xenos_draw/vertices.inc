namespace {
// The vertex buffers a shader's fetches read: where every fetch is by the vertex's own index, only
// the words the draw's index range reaches (from the least index's fetch to the greatest's, four
// words past each fetch's offset), the rest left out (vertex_skip); else the whole buffer. A pixel
// shader's fetches (`ps`, by indices it computes) take their buffers whole.
// The counter's ticks now, for a capture's parts (render_command::capture_parts).
inline u64 part_ticks() {
    if constexpr (!CAPTURE_TIMES) return 0;
    u64 t;
    t = emu_rdtsc();
    return t;
}

struct part_timer {
    u32 &into;
    u64 from = part_ticks();
    ~part_timer() {
        if constexpr (CAPTURE_TIMES) into += static_cast<u32>(part_ticks() - from);
    }
};

// A buffer's key seen before (then no longer counted as seen once: it is about to be held); a first sight is noted.
bool seen_before(texture_index &idx, u64 key) {
    if (idx.buffers_seen_once.size() > (size_t{1} << 20)) idx.buffers_seen_once.clear();
    if (idx.buffers_seen_once.insert(key).second) return false;
    idx.buffers_seen_once.erase(key);
    return true;
}

// A buffer the renderer keeps from this draw on (its bytes ride with the draw's command); the least recently used dropped
// past the limit. Its entry.
texture_index::entry &hold_buffer(texture_index &idx, u64 key, u64 bytes) {
    auto &entry = idx.held_buffers.at(key);
    entry.bytes = bytes, entry.used = ++idx.use;
    idx.buffers_by_use.emplace(entry.used, key);
    idx.held_buffer_bytes += bytes;
    idx.buffers_added.push_back(key);
    if (!idx.buffers_dropped.empty())
        if (const auto again = std::find(idx.buffers_dropped.begin(), idx.buffers_dropped.end(), key); again != idx.buffers_dropped.end())
            idx.buffers_dropped.erase(again);
    while (idx.held_buffer_bytes > texture_index::BUFFER_LIMIT && idx.held_buffers.size() > 1 && !idx.buffers_by_use.empty()) {
        const auto [used, oldest] = idx.buffers_by_use.top();
        const auto *const it = idx.held_buffers.find(oldest);
        if (it && it->used == used && oldest == key) break;
        idx.buffers_by_use.pop();
        if (!it) continue; // taken back
        if (it->used != used) {
            idx.buffers_by_use.emplace(it->used, oldest);
            continue;
        }
        idx.held_buffer_bytes -= it->bytes;
        idx.held_buffers.erase(oldest);
        idx.buffers_dropped.push_back(oldest);
    }
    return entry;
}

// fetched_extent's answer for a draw (stream `g` at `base`, `words` long), kept while the write log vouches for what was scanned
// (texture_index::known_extent).
static bool draw_extent(texture_index *idx, const u8 *ram, u64 ram_size, u32 base, u32 words, u32 endian, const shader::vertex_read &g, bool is_signed,
                        u32 component, u32 lo, u32 hi, i64 &least, i64 &most) {
    const auto scan = [&] { return fetched_extent(ram + base, ram_size - base, words, endian, g.stride, g.offset, g.format, is_signed, component, lo, hi, least, most); };
    auto &log = jsm::g_ram_write_log;
    if (!idx || recent_keys_off() || !log.active()) return scan();
    if (!idx->session_open) {
        log.begin_session();
        idx->session_open = true;
    }
    // The words its elements lie in (those of the stream).
    const u64 first = std::min<u64>(u64{lo} * g.stride + g.offset, words), end = std::min<u64>(u64{hi} * g.stride + g.offset + 4, words);
    if (end <= first || !log.in_session()) return scan();
    const u32 at = base + static_cast<u32>(4 * first), n = static_cast<u32>(4 * (end - first));
    const u32 what[8] = {base, words, endian | (is_signed ? 4u : 0u) | component << 3, g.stride, g.offset, g.format, lo, hi};
    const u64 where = XXH3_64bits(what, sizeof what) | 1; // (never 0: an empty place's)
    if (idx->extents.empty()) idx->extents.resize(size_t{2} << texture_index::EXTENT_SETS_LOG2);
    texture_index::known_extent *const set = &idx->extents[2 * (where >> (64 - texture_index::EXTENT_SETS_LOG2))];
    const u64 changes = log.changes(ram + at, n); // (read before the question, as an answer kept with it needs)
    for (auto *r = set; r < set + 2; ++r) {
        if (r->where != where || r->forgotten != idx->forgotten) continue;
        if (r->changes != changes && !(r->stamp && log.unwritten(ram + at, n, r->stamp))) break;
        r->changes = changes;
        ++idx->extents_kept;
        least = r->least, most = r->most;
        return r->known;
    }
    // Watched before it is read: a store while it is scanned makes the next draw scan again. (Scanned just now: its pages are
    // asked about at the next draw.)
    const u64 stamp = coherence::source_check::log_watch(ram, ram_size, at, n);
    const bool known = scan();
    ++idx->extents_scanned;
    texture_index::known_extent *const r = set[1].where == where ? set + 1 : set;
    if (r == set && set[0].where != where) set[1] = set[0];
    *r = {where, ~u64{0}, stamp, least, most, idx->forgotten, known};
    return known;
}

// A float constant of the vertex shader's as the draw has it (render_command::take_constants), where it was taken for `s`.
static bool vertex_constant(const render_command &out, const shader &s, u32 index, u32 component, float &value) {
    if (out.taken_vs != &s) return false;
    u32 at = 0;
    for (const auto &[first, count] : s.constant_runs) {
        if (index >= first && index - first < count) {
            const size_t word = 4 * size_t{at + index - first} + component;
            if (word >= out.alu_vs) return false;
            __builtin_memcpy(&value, out.alu.data() + word, 4);
            return true;
        }
        at += count;
    }
    return false;
}

bool copy_vertices(const shader &s, u64 met, const shader *ps, u64 ps_met, const u8 *ram, u64 ram_size, render_command &out, char *why,
                   size_t why_size) {
    u32 lo = 0, hi = 0;
    if (!s.fetch_index_known || s.fetch_index_met != met) {
        fetch_indices(s.program, met, s.fetch_index, &s.index_terms);
        s.fetch_index_met = met, s.fetch_index_known = true;
    }
    // XBOX360_FETCH_FLAGS=0 (a test switch): a fetch by a comparison's result or by a fetched integer takes its buffer whole.
    // (Not quite as before the kinds: the draw's other slots are still ranged one by one, where one such fetch had made every
    // buffer of the draw whole.)
    static const bool flags = !(test_env("XBOX360_FETCH_FLAGS") && test_env("XBOX360_FETCH_FLAGS")[0] == '0');
    const bool ranged = index_range(out, lo, hi);
    // (A bit a slot; `first` and `end` those of the slots used alone: a draw has a few of the 96.)
    std::array<u64, 96> first, end;
    std::array<u32, 3> used{}, whole{};
    const auto use = [&](u32 slot) {
        u32 &bits = used[slot / 32];
        if (!(bits >> slot % 32 & 1)) bits |= 1u << slot % 32, first[slot] = ~0ull, end[slot] = 0;
    };
    const auto each = [&](const auto &f) {
        for (u32 w = 0; w < used.size(); ++w)
            for (u32 left = used[w]; left; left &= left - 1)
                if (!f(32 * w + static_cast<u32>(std::countr_zero(left)))) return false;
        return true;
    };
    // The extents found for this draw (fetched_extent): a shader's fetches by one component are several.
    struct extent {
        u16 from;
        u8 component;
        bool known;
        u64 least, most;
    };
    std::array<extent, 4> extents;
    u32 extent_count = 0;
    // The bounds of the fetches' terms for this draw (BY_TERM), worked out at the first.
    std::array<index_span, INDEX_TERMS> spans;
    bool spans_known = false;
    for (size_t n = 0; n < s.vertex_reads.size(); ++n) {
        const auto &f = s.vertex_reads[n];
        if (!shader::runs(f.guard, met)) continue;
        if (!vertex_format_known(f.format)) return fail(why, why_size, "a vertex fetch's format", f.format);
        if (f.exp_adjust) return fail(why, why_size, "a vertex fetch's exponent adjust", static_cast<u32>(f.exp_adjust));
        use(f.slot);
        // The elements this fetch can reach: the draw's own indices, 0 and 1, those an earlier fetch's component names, or
        // any (the slot whole).
        const fetch_index by = n < s.fetch_index.size() ? s.fetch_index[n] : fetch_index{};
        u64 from = 0, to = 0;
        bool known = false;
        if (by.kind == FETCH_BY_VERTEX) known = ranged, from = lo, to = hi;
        else if (by.kind == FETCH_BY_FLAG) known = flags, to = 1;
        else if (by.kind == FETCH_BY_SCALED && flags && ranged) {
            // Between its ends' products, one more either way (the product's rounding, the fetch's floor or round).
            float scale = 0;
            if (vertex_constant(out, s, by.from, by.component, scale) && std::isfinite(scale) && std::fabs(scale) <= 65536.0f) {
                const double a = static_cast<double>(lo) * scale, b = static_cast<double>(hi) * scale;
                const double least = std::floor(std::min(a, b)) - 1, most = std::ceil(std::max(a, b)) + 1;
                if (most >= 0 && most < 16777216.0) known = true, from = least > 0 ? static_cast<u64>(least) : 0, to = static_cast<u64>(most);
            }
        }
        else if (by.kind == FETCH_BY_TERM && flags && ranged && by.from < s.index_terms.size()) {
            if (!spans_known) {
                std::array<float, INDEX_TERMS> values{};
                for (size_t k = 0; k < s.index_terms.size(); ++k)
                    if (const index_term &t = s.index_terms[k]; t.what == index_term::op::CONSTANT && !vertex_constant(out, s, t.constant, t.component, values[k]))
                        values[k] = std::numeric_limits<float>::quiet_NaN();
                index_ranges(s.index_terms, values, lo, hi, spans);
                spans_known = true;
            }
            // (Either way the fetch makes a whole number of it.)
            if (const index_span &v = spans[by.from]; v.known && v.most >= 0 && v.most < 16777215.0 && v.least <= v.most)
                known = true, from = v.least > 0 ? static_cast<u64>(v.least) : 0, to = static_cast<u64>(std::ceil(v.most));
        }
        else if (by.kind == FETCH_BY_FETCHED && flags && ranged && by.from < s.vertex_reads.size() && by.from < s.vertex_steps.size()) {
            const extent *e = nullptr;
            for (u32 k = 0; k < extent_count && !e; ++k)
                if (extents[k].from == by.from && extents[k].component == by.component) e = &extents[k];
            extent found{by.from, by.component, false, 0, 0};
            if (!e) {
                // The earlier fetch's stream as RAM holds it (one a pending resolve or export still owes is not read here).
                const auto &g = s.vertex_reads[by.from];
                const u32 d0 = out.fetch[2 * g.slot], d1 = out.fetch[2 * g.slot + 1], base = d0 & ~3u, words = (d1 >> 2) & 0xffffff;
                i64 least = 0, most = 0;
                if ((d0 & 3) == 3 && u64{base} + 4ull * words <= ram_size && !overlaps_pending(base, 4 * words) &&
                    draw_extent(held_textures, ram, ram_size, base, words, d1 & 3, g, s.program.steps[s.vertex_steps[by.from]].vfetch.is_signed, by.component, lo, hi,
                                least, most) &&
                    least >= 0 && most < (i64{1} << 24))
                    found.known = true, found.least = static_cast<u64>(least), found.most = static_cast<u64>(most);
                if (extent_count < extents.size()) extents[extent_count++] = found;
                e = &found;
            }
            known = e->known, from = e->least, to = e->most;
        }
        if (!known) {
            whole[f.slot / 32] |= 1u << f.slot % 32;
            continue;
        }
        first[f.slot] = std::min(first[f.slot], from * f.stride + f.offset);
        end[f.slot] = std::max(end[f.slot], to * f.stride + f.offset + 4);
    }
    if (ps)
        for (const auto &f : ps->vertex_reads) {
            if (!shader::runs(f.guard, ps_met)) continue;
            if (!vertex_format_known(f.format)) return fail(why, why_size, "a pixel shader's vertex fetch's format", f.format);
            if (f.exp_adjust) return fail(why, why_size, "a pixel shader's vertex fetch's exponent adjust", static_cast<u32>(f.exp_adjust));
            use(f.slot), whole[f.slot / 32] |= 1u << f.slot % 32;
            report_unmodelled("xenos draw", "a vertex fetch in a pixel shader: its buffer whole, from the draw's vertex memory, by slot", f.slot);
        }
    // Where a stream is a pending memory export's, the renderer gathers the draw's streams before its turn (export_reads):
    // every one's bytes here, none by the key of a kept buffer an earlier command may still bring.
    bool reads_exports = false;
    if (unsettled_unkept)
        each([&](u32 slot) {
            const u64 at = out.fetch[2 * slot] & ~3u, to = at + (out.fetch[2 * slot + 1] & 0x3fffffcu);
            if (pending_covers(at, to))
                for (const auto &p : slims()) reads_exports |= p.exported && at < p.end && to > p.begin;
            return !reads_exports;
        });
    const auto part_of = [&](u32 slot, u32 &address, u32 &bytes) { // of its buffer, what the draw reaches: the words left out before it
        const u32 d0 = out.fetch[2 * slot], d1 = out.fetch[2 * slot + 1];
        const u64 words = (d1 >> 2) & 0xffffff;
        const bool part = !(whole[slot / 32] >> slot % 32 & 1);
        const u64 a = part ? std::min(first[slot], words) : 0, b = part ? std::min(end[slot], words) : words;
        address = (d0 & ~3u) + static_cast<u32>(4 * a), bytes = static_cast<u32>(4 * (b > a ? b - a : 0));
        return static_cast<u32>(a);
    };
    const auto seed_of = [](u32 bytes) { return XXH3_64bits(&bytes, sizeof bytes) ^ 0x5645525445584255ull; }; // "VERTEXBU"
    if (held_textures && std::popcount(used[0]) + std::popcount(used[1]) + std::popcount(used[2]) > 1)
        each([&](u32 slot) {
            u32 address, bytes;
            part_of(slot, address, bytes);
            region_ahead(*held_textures, address, bytes, seed_of(bytes));
            return true;
        });
    return each([&](u32 slot) {
        const u32 d0 = out.fetch[2 * slot];
        if ((d0 & 3) != 3) return fail(why, why_size, "a vertex fetch constant not of the vertex type", d0);
        u32 address, bytes;
        const u32 left_out = part_of(slot, address, bytes);
        out.vertex_slots[slot / 32] |= 1u << slot % 32;
        out.vertex_skip[slot] = left_out;
        if (overlaps_pending(address, bytes)) {
            // A memory export's: where one copy of the renderer's holds all of it, read there.
            if (out.what == render_command::kind::memory_export && gpu_memory_on() && in_one_copy(address, bytes)) {
                out.vertex_bytes[slot] = bytes;
                out.rare_to_set().export_streams.emplace_back(slot, address);
                return true;
            }
            if (note_export_reads(address, bytes, static_cast<i32>(slot), out)) {
                out.vertex_bytes[slot] = bytes;
                if (!copy_memory(ram, ram_size, address, bytes, out, out.vertices[slot], "a vertex buffer", why, why_size)) return false;
                return true;
            }
            out.needs_settle = true;
            out.needs_settle_why = "a vertex buffer in a pending resolve";
            out.needs_settle_begin = address, out.needs_settle_end = address + bytes;
            return false;
        }
        out.vertex_bytes[slot] = bytes;
        // Kept by the renderer (texture_index's held_buffers): copied only where it lacks them.
        if (texture_index *idx = held_textures; idx && bytes && !reads_exports) {
            if (u64{address} + bytes > ram_size) return fail(why, why_size, "a vertex buffer outside RAM", address);
            texture_index::recent_key *region = nullptr;
            const u64 key = kept_region_key(*idx, idx->buffer_run, ram, ram_size, address, bytes,
                                            seed_of(bytes), "a vertex buffer", idx->buffers_kept, idx->buffers_hashed, &region);
            if (auto *const have = idx->held_of(idx->held_buffers, key, region)) {
                out.vertex_keys[slot] = key;
                idx->touch_buffer(*have);
                return true;
            }
            if (!copy_memory(ram, ram_size, address, bytes, out, out.vertices[slot], "a vertex buffer", why, why_size)) return false;
            // First seen: copied, not kept (most never come back).
            if (!seen_before(*idx, key)) return true;
            out.vertex_keys[slot] = key;
            hold_buffer(*idx, key, bytes);
            return true;
        }
        if (!copy_memory(ram, ram_size, address, bytes, out, out.vertices[slot], "a vertex buffer", why, why_size))
            return false;
        return true;
    }) || out.needs_settle; // (stopped there to be captured again)
}
} // namespace
