namespace {
template<u32 Mode>
u32 swap_as(u32 v) {
    if constexpr (Mode == 1) return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
    else if constexpr (Mode == 2) return std::byteswap(v);
    else if constexpr (Mode == 3) return (v << 16) | (v >> 16);
    else return v;
}

// index_range's scan, a swap mode a loop so it vectorizes: `reset` all ones where the strip does
// not restart (no 24-bit index equals it), a reset index left out of both bounds.
template<u32 Mode>
void index_bounds(const u8 *p, size_t size, bool index_32, u32 count, u32 reset, u32 &least_out, u32 &most_out) {
    u32 least = ~0u, most = 0;
    const size_t whole = size / 4;
    const auto low = [reset](u32 v) { return v == reset ? ~0u : v; };
    const auto high = [reset](u32 v) { return v == reset ? 0u : v; };
    if (index_32) {
        const size_t n = std::min<size_t>(count, whole);
        for (size_t i = 0; i < n; ++i) {
            u32 v;
            std::memcpy(&v, p + 4 * i, 4);
            v = swap_as<Mode>(v) & 0xffffff;
            least = std::min(least, low(v));
            most = std::max(most, high(v));
        }
    } else {
        const size_t pairs = std::min<size_t>(count / 2, whole);
        for (size_t j = 0; j < pairs; ++j) {
            u32 w;
            std::memcpy(&w, p + 4 * j, 4);
            w = swap_as<Mode>(w);
            const u32 a = w & 0xffff, b = w >> 16;
            least = std::min(least, std::min(low(a), low(b)));
            most = std::max(most, std::max(high(a), high(b)));
        }
        // A last index alone (an odd count), or a word the capture cut short.
        const u32 i = static_cast<u32>(2 * pairs);
        if (i < count && 4 * pairs < size) {
            u32 w = 0;
            std::memcpy(&w, p + 4 * pairs, std::min<size_t>(4, size - 4 * pairs));
            w = swap_as<Mode>(w);
            least = std::min(least, low(w & 0xffff));
            most = std::max(most, high(w & 0xffff));
            if (i + 1 < count) {
                least = std::min(least, low(w >> 16));
                most = std::max(most, high(w >> 16));
            }
        }
    }
    least_out = least;
    most_out = most;
}

bool vertex_format_known(u32 f) {
    // Xenia's VertexFormat numbers (xenos.vert's xenos_vertex_fetch decodes each): 8:8:8:8, the
    // packed 2:10:10:10, 10:11:11 and 11:11:10, 16:16 and 16:16:16:16 (integer and half float), the
    // whole 32-bit integers, and the 32-bit floats.
    switch (f) {
        case VF_8_8_8_8: case 7: case 16: case 17: case 25: case 26: case 31: case 32: case 33: case 34: case 35:
        case VF_32_FLOAT: case VF_32_32_FLOAT: case VF_32_32_32_32_FLOAT: case VF_32_32_32_FLOAT: return true;
        default: return false;
    }
}

// Whether every vertex fetch's index is the vertex's own: r0.x as the vertex shader starts
// (xenos_shader_spirv.cpp), nothing written to it before the fetch, and no fetch in a loop (a later
// iteration's may follow a write). Then a draw's fetches reach only its index range of each buffer.
bool fetches_by_vertex_index(const UCODE::program &p, u64 met) {
    bool intact = true;
    u32 depth = 0;
    for (const auto &st : p.steps) {
        if (!UCODE::runs(st, met)) continue;
        switch (st.what) {
            case UCODE::step::kind::vertex_fetch:
                if (!intact || depth || st.vfetch.src_reg != 0 || st.vfetch.src_component != 0) return false;
                if (st.vfetch.dst_reg == 0 && st.vfetch.dst_swizzle[0] != UCODE::KEEP) intact = false;
                break;
            case UCODE::step::kind::texture_fetch:
                if (st.tfetch.dst_reg == 0 && st.tfetch.dst_swizzle[0] != UCODE::KEEP) intact = false;
                break;
            case UCODE::step::kind::alu:
                if (!st.op.exporting && ((st.op.vector_dest == 0 && (st.op.vector_mask & 1)) || (st.op.scalar_dest == 0 && (st.op.scalar_mask & 1))))
                    intact = false;
                break;
            case UCODE::step::kind::loop_start: ++depth; break;
            case UCODE::step::kind::loop_end: --depth; break;
            case UCODE::step::kind::export_end:
            case UCODE::step::kind::save_predicate: break;
        }
    }
    return true;
}
} // namespace

// A format's components (0: not known here), and whether it holds whole numbers a fetch may read as integers.
static constexpr u32 fetch_components(u32 format) {
    switch (format) {
        case 33: case 36: return 1;
        case 25: case 31: case 34: case 37: return 2;
        case 16: case 17: case 57: return 3;
        case 6: case 7: case 26: case 32: case 35: case 38: return 4;
        default: return 0;
    }
}

static constexpr bool fetch_whole_numbers(u32 format) { return format == 6 || format == 25 || format == 26 || (format >= 33 && format <= 35); }

void index_ranges(std::span<const index_term> terms, std::span<const float> constants, u32 lo, u32 hi, std::span<index_span> out) {
    using op = index_term::op;
    const double first = lo, last = hi;
    // (A float operation's rounding, the GPU's or the Xenos's: four times a float's.)
    const auto rounded = [](index_span v) {
        const double by = std::max(std::fabs(v.least), std::fabs(v.most)) * 0x1p-22;
        v.least -= by, v.most += by, v.rest_least -= by, v.rest_most += by;
        return v;
    };
    const auto flat = [](double least, double most) { return index_span{least, most, 0, least, most, true}; };
    // The tighter of a term's own bounds and those its line gives.
    const auto tight = [&](index_span v) {
        const double a = v.slope * first, b = v.slope * last;
        v.least = std::max(v.least, std::min(a, b) + v.rest_least), v.most = std::min(v.most, std::max(a, b) + v.rest_most);
        return v;
    };
    const auto minus = [](const index_span &v) { return index_span{-v.most, -v.least, -v.slope, -v.rest_most, -v.rest_least, v.known}; };
    const auto sum = [](const index_span &a, const index_span &b) {
        return index_span{a.least + b.least, a.most + b.most, a.slope + b.slope, a.rest_least + b.rest_least, a.rest_most + b.rest_most, true};
    };
    const auto times = [&](const index_span &a, const index_span &b) {
        const auto by = [](const index_span &v, double k) {
            return k >= 0 ? index_span{v.least * k, v.most * k, v.slope * k, v.rest_least * k, v.rest_most * k, true}
                          : index_span{v.most * k, v.least * k, v.slope * k, v.rest_most * k, v.rest_least * k, true};
        };
        if (a.least == a.most) return by(b, a.least);
        if (b.least == b.most) return by(a, b.least);
        const double p[4] = {a.least * b.least, a.least * b.most, a.most * b.least, a.most * b.most};
        return flat(*std::min_element(p, p + 4), *std::max_element(p, p + 4));
    };
    for (size_t n = 0; n < terms.size() && n < out.size(); ++n) {
        const index_term &t = terms[n];
        index_span v{};
        const auto in = [&](u32 k) {
            const auto &o = t.in[k];
            index_span x = o.at < n ? out[o.at] : index_span{};
            if (o.absolute && x.least < 0) x = x.most <= 0 ? minus(x) : index_span{0, std::max(-x.least, x.most), 0, 0, std::max(-x.least, x.most), x.known};
            return o.negate ? minus(x) : x;
        };
        const auto both = [&](u32 i, u32 j) { return in(i).known && in(j).known; };
        switch (t.what) {
            case op::INDEX: v = {first, last, 1, 0, 0, true}; break;
            case op::FLAG: v = flat(0, 1); break;
            case op::CONSTANT:
                if (n < constants.size() && std::isfinite(constants[n])) v = flat(constants[n], constants[n]);
                break;
            case op::ADD: if (both(0, 1)) v = rounded(sum(in(0), in(1))); break;
            case op::MUL: if (both(0, 1)) v = rounded(times(in(0), in(1))); break;
            case op::MAD: if (both(0, 1) && in(2).known) v = rounded(sum(rounded(times(in(0), in(1))), in(2))); break;
            case op::MAX: if (both(0, 1)) v = flat(std::max(in(0).least, in(1).least), std::max(in(0).most, in(1).most)); break;
            case op::MIN: if (both(0, 1)) v = flat(std::min(in(0).least, in(1).least), std::min(in(0).most, in(1).most)); break;
            case op::EITHER: if (both(1, 2)) v = flat(std::min(in(1).least, in(2).least), std::max(in(1).most, in(2).most)); break;
            case op::FLOOR: case op::TRUNC:
                if (v = in(0); v.known) {
                    const bool down = t.what == op::FLOOR || v.most >= 0, up = t.what == op::TRUNC && v.least < 0;
                    v.least = t.what == op::FLOOR ? std::floor(v.least) : std::trunc(v.least), v.most = t.what == op::FLOOR ? std::floor(v.most) : std::trunc(v.most);
                    v.rest_least -= down, v.rest_most += up;
                }
                break;
        }
        if (v.known) v = tight(v);
        if (v.known && t.clamp) v = flat(std::clamp(v.least, 0.0, 1.0), std::clamp(v.most, 0.0, 1.0));
        out[n] = v;
    }
}

void fetch_indices(const UCODE::program &p, u64 met, std::vector<fetch_index> &kinds, std::vector<index_term> *terms) {
    kinds.clear();
    // What each temporary's component holds, as far as a fetch's index goes.
    std::array<std::array<fetch_index, 4>, 64> held{};
    held[0][0] = {FETCH_BY_VERTEX, 0, 0};
    u32 depth = 0;
    // A write that may not happen (predicated, jumped over, or in a loop whose earlier turns a fetch may follow) leaves
    // the component known only where it held the same before.
    const auto write = [&](u32 r, u32 c, fetch_index to, bool sure) {
        if (r >= held.size()) return;
        fetch_index &h = held[r][c];
        h = (sure && !depth) || h == to ? to : fetch_index{};
    };
    const auto flag_vector = [](u32 op) { return op == UCODE::V_SEQ || op == UCODE::V_SGT || op == UCODE::V_SGE || op == UCODE::V_SNE; };
    const auto flag_scalar = [](u32 op) { return op >= 7 && op <= 10; }; // seqs, sgts, sges, snes
    constexpr fetch_index FLAG{FETCH_BY_FLAG, 0, 0};
    // A vector mul's component `c`: the vertex's own index times a constant's component, or not known.
    const auto scaled = [&](const UCODE::alu &op, u32 c) -> fetch_index {
        for (u32 k = 0; k < 2; ++k) {
            const auto &r = op.src[k], &q = op.src[1 - k]; // the temporary and the constant
            if (!r.temporary || q.temporary || r.negate || r.absolute || q.negate || q.absolute || q.relative || q.loop_relative) continue;
            if (r.index >= held.size() || q.index > 0xff || held[r.index][r.swizzle[c] & 3].kind != FETCH_BY_VERTEX) continue;
            return {FETCH_BY_SCALED, static_cast<u8>(q.swizzle[c] & 3), static_cast<u16>(q.index)};
        }
        return {};
    };
    // BY_TERM: the values made of the index, flags and constants, each once.
    using term_op = index_term::op;
    if (terms) *terms = {index_term{term_op::INDEX}, index_term{term_op::FLAG}};
    constexpr int NONE = -1;
    const auto term = [&](const index_term &t) -> int {
        if (const auto at = std::find(terms->begin(), terms->end(), t); at != terms->end()) return static_cast<int>(at - terms->begin());
        if (terms->size() >= INDEX_TERMS) return NONE;
        terms->push_back(t);
        return static_cast<int>(terms->size() - 1);
    };
    const auto constant = [&](u32 index, u32 component) {
        index_term t{term_op::CONSTANT};
        t.component = static_cast<u8>(component), t.constant = static_cast<u16>(index);
        return term(t);
    };
    const auto operand = [&](const UCODE::alu::source &s, u32 component) -> int {
        if (!s.temporary) return s.relative || s.loop_relative || s.index > 0xff ? NONE : constant(s.index, component);
        const fetch_index h = s.index < held.size() ? held[s.index][component] : fetch_index{};
        switch (h.kind) {
            case FETCH_BY_VERTEX: return 0;
            case FETCH_BY_FLAG: return 1;
            case FETCH_BY_TERM: return h.from;
            case FETCH_BY_SCALED:
                if (const int c = constant(h.from, h.component); c != NONE) {
                    index_term t{term_op::MUL};
                    t.in[1].at = static_cast<u8>(c);
                    return term(t);
                }
                return NONE;
            default: return NONE;
        }
    };
    // An operation's result: `component` picks each source's.
    const auto made = [&](term_op what, std::initializer_list<std::pair<const UCODE::alu::source *, u32>> of, bool clamp, bool less = false) -> fetch_index {
        if (!terms) return {};
        index_term t{what};
        t.clamp = clamp;
        u32 n = 0;
        for (const auto &[s, component] : of) {
            if (what == term_op::EITHER && !n) { // (the operand compared: only which of the others it picks)
                ++n;
                continue;
            }
            const int at = operand(*s, component);
            if (at == NONE) return {};
            t.in[n] = {static_cast<u8>(at), s->negate != (less && n == 1), s->absolute}, ++n;
        }
        const int at = term(t);
        return at == NONE ? fetch_index{} : fetch_index{FETCH_BY_TERM, 0, static_cast<u16>(at)};
    };
    const auto vector_result = [&](const UCODE::alu &op, u32 c) -> fetch_index {
        const auto &a = op.src[0], &b = op.src[1], &d = op.src[2];
        const std::pair<const UCODE::alu::source *, u32> x{&a, a.swizzle[c] & 3}, y{&b, b.swizzle[c] & 3}, z{&d, d.swizzle[c] & 3};
        switch (op.vector_op) {
            case UCODE::V_ADD: return made(term_op::ADD, {x, y}, op.vector_clamp);
            case UCODE::V_MUL: return made(term_op::MUL, {x, y}, op.vector_clamp);
            case UCODE::V_MAX: return made(term_op::MAX, {x, y}, op.vector_clamp);
            case UCODE::V_MIN: return made(term_op::MIN, {x, y}, op.vector_clamp);
            case UCODE::V_FRC: return FLAG;
            case UCODE::V_TRUNC: return made(term_op::TRUNC, {x}, op.vector_clamp);
            case UCODE::V_FLOOR: return made(term_op::FLOOR, {x}, op.vector_clamp);
            case UCODE::V_MAD: return made(term_op::MAD, {x, y, z}, op.vector_clamp);
            case UCODE::V_CND_EQ: case UCODE::V_CND_GE: case UCODE::V_CND_GT: return made(term_op::EITHER, {x, y, z}, op.vector_clamp);
            default: return {};
        }
    };
    const auto scalar_result = [&](const UCODE::alu &op) -> fetch_index {
        const std::pair<const UCODE::alu::source *, u32> x{&op.scalar_a, op.scalar_a.component & 3}, y{&op.scalar_b, op.scalar_b.component & 3};
        switch (op.scalar_op) { // (UCODE's numbers: adds, muls, maxs, mins, frcs, truncs, floors, subs, and with a constant)
            case 0: case 44: case 45: return made(term_op::ADD, {x, y}, op.scalar_clamp);
            case 2: case 42: case 43: return made(term_op::MUL, {x, y}, op.scalar_clamp);
            case 5: return made(term_op::MAX, {x, y}, op.scalar_clamp);
            case 6: return made(term_op::MIN, {x, y}, op.scalar_clamp);
            case 11: return FLAG;
            case 12: return made(term_op::TRUNC, {x}, op.scalar_clamp);
            case 13: return made(term_op::FLOOR, {x}, op.scalar_clamp);
            case 25: case 46: case 47: return made(term_op::ADD, {x, y}, op.scalar_clamp, true);
            default: return {};
        }
    };
    for (const auto &st : p.steps) {
        const bool runs = UCODE::runs(st, met);
        const bool sure = !st.predicated && !st.saved;
        if (st.what == UCODE::step::kind::vertex_fetch) {
            fetch_index mine{};
            if (runs) {
                const auto &f = st.vfetch;
                if (!depth && f.src_reg < held.size()) mine = held[f.src_reg][f.src_component & 3];
                const u32 count = fetch_components(f.format);
                const bool whole = fetch_whole_numbers(f.format);
                for (u32 c = 0; c < 4; ++c) {
                    const u8 from = f.dst_swizzle[c];
                    if (from == UCODE::KEEP) continue;
                    fetch_index to{};
                    if (from == UCODE::ZERO || from == UCODE::ONE || (from < 4 && count && from >= count)) to = FLAG;
                    else if (from < 4 && whole && !f.integer && !f.is_signed) to = FLAG;
                    else if (from < 4 && whole && f.integer && mine.kind == FETCH_BY_VERTEX && sure && !depth && kinds.size() < 0xffff)
                        to = {FETCH_BY_FETCHED, from, static_cast<u16>(kinds.size())};
                    write(f.dst_reg, c, to, sure);
                }
            }
            kinds.push_back(mine);
            continue;
        }
        if (!runs) continue;
        switch (st.what) {
            case UCODE::step::kind::texture_fetch:
                for (u32 c = 0; c < 4; ++c)
                    if (st.tfetch.dst_swizzle[c] != UCODE::KEEP) write(st.tfetch.dst_reg, c, {}, sure);
                break;
            case UCODE::step::kind::alu:
                if (st.op.exporting) break;
                {
                    // (Every component reads the registers as they were before the instruction.)
                    std::array<fetch_index, 4> to{};
                    for (u32 c = 0; c < 4; ++c) {
                        if (!((st.op.vector_mask >> c) & 1)) continue;
                        to[c] = flag_vector(st.op.vector_op) ? FLAG : st.op.vector_op == UCODE::V_MUL && !st.op.vector_clamp ? scaled(st.op, c) : fetch_index{};
                        if (to[c].kind == FETCH_BY_OTHER && terms) to[c] = vector_result(st.op, c);
                    }
                    const fetch_index scalar = flag_scalar(st.op.scalar_op) ? FLAG : terms && st.op.scalar_mask ? scalar_result(st.op) : fetch_index{};
                    for (u32 c = 0; c < 4; ++c)
                        if ((st.op.vector_mask >> c) & 1) write(st.op.vector_dest, c, to[c], sure);
                    for (u32 c = 0; c < 4; ++c)
                        if ((st.op.scalar_mask >> c) & 1) write(st.op.scalar_dest, c, scalar, sure);
                }
                break;
            case UCODE::step::kind::loop_start: ++depth; break;
            case UCODE::step::kind::loop_end: --depth; break;
            default: break;
        }
    }
    if (!terms) return;
    // Those the fetches need alone, in their order (an operation's come before it).
    std::vector<u8> needed(terms->size());
    for (const fetch_index &k : kinds)
        if (k.kind == FETCH_BY_TERM) needed[k.from] = 1;
    for (size_t n = terms->size(); n--;)
        if (needed[n])
            for (const auto &o : (*terms)[n].in) needed[o.at] = 1; // (an unused operand's names term 0, the index)
    std::vector<u8> now(terms->size());
    u32 left = 0;
    for (size_t n = 0; n < terms->size(); ++n) {
        if (!needed[n]) continue;
        index_term t = (*terms)[n];
        for (auto &o : t.in) o.at = now[o.at];
        now[n] = static_cast<u8>(left), (*terms)[left++] = t;
    }
    terms->resize(left);
    for (fetch_index &k : kinds)
        if (k.kind == FETCH_BY_TERM) k.from = now[k.from];
}

bool fetched_extent(const u8 *ram, u64 ram_bytes, u32 words, u32 endian, u32 stride, u32 offset, u32 format, bool is_signed, u32 component, u32 lo, u32 hi,
                    i64 &least, i64 &most) {
    if (!fetch_whole_numbers(format) || component >= fetch_components(format) || hi < lo || hi - lo > 65536) return false;
    // Its word of the element, the field's low bit there and its width.
    const u32 word = format == 26 ? component / 2 : format >= 33 ? component : 0;
    const u32 bits = format == 6 ? 8 : format >= 33 ? 32 : 16, shift = format == 6 ? 8 * component : format >= 33 ? 0 : 16 * (component & 1);
    least = INT64_MAX, most = INT64_MIN;
    for (u64 v = lo; v <= hi; ++v) {
        const u64 at = v * stride + offset + word;
        u32 w = 0; // (past the stream's size the fetch reads 0)
        if (at < words) {
            if (4 * at + 4 > ram_bytes) return false;
            std::memcpy(&w, ram + 4 * at, 4);
            w = swap(w, endian);
        }
        const u32 field = bits == 32 ? w : (w >> shift) & ((1u << bits) - 1);
        const i64 value = !is_signed ? i64{field} : bits == 32 ? i64{static_cast<i32>(field)} : i64{static_cast<i32>(field << (32 - bits)) >> (32 - bits)};
        least = std::min(least, value), most = std::max(most, value);
    }
    return true;
}

namespace {
// The vertex indices a draw reaches, VGT_INDX_OFFSET added (xenos.vert adds it to every index):
// its indices' least and greatest, decoded as the renderer decodes them (24 bits, a reset index
// left out where restart is on), or those it generates. False where it reaches none.
// Its captured indices' least and greatest as stored (no offset added); least over greatest where it has none.
void index_extent(const render_command &out, u32 &least_out, u32 &most_out);

bool index_range(const render_command &out, u32 &lo, u32 &hi) {
    const u32 count = out.initiator >> 16, base = out.reg(CTX::VGT_INDX_OFFSET);
    if (!count) return false;
    if (out.indices < 0 && !out.index_key) {
        lo = base;
        hi = base + count - 1;
        return hi >= lo;
    }
    u32 least = out.index_least, most = out.index_most; // kept indices: their extent came with the key
    if (out.indices >= 0) index_extent(out, least, most);
    if (least > most) return false;
    lo = least + base;
    hi = most + base;
    return hi >= lo;
}

void index_extent(const render_command &out, u32 &least_out, u32 &most_out) {
    const u32 count = out.initiator >> 16;
    const auto &bytes = out.memory[static_cast<size_t>(out.indices)].bytes;
    const bool restart = (out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 21) & 1;
    const u32 reset = out.reg(CTX::VGT_MULTI_PRIM_IB_RESET_INDX) & 0xffffff;
    u32 least = ~0u, most = 0;
    const u32 reset_as = restart ? reset : 0xffffffffu;
    const u8 *p = bytes.data();
    switch (out.index_endian & 3) {
        case 1: index_bounds<1>(p, bytes.size(), out.index_32, count, reset_as, least, most); break;
        case 2: index_bounds<2>(p, bytes.size(), out.index_32, count, reset_as, least, most); break;
        case 3: index_bounds<3>(p, bytes.size(), out.index_32, count, reset_as, least, most); break;
        default: index_bounds<0>(p, bytes.size(), out.index_32, count, reset_as, least, most); break;
    }
    least_out = least, most_out = most;
}
} // namespace
