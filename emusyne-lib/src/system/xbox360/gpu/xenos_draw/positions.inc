namespace {
// The draw being captured: the register file and its indices' base and size (capture's, for capture_draw).
const u32 *capture_file = nullptr;
u32 capture_dma_base = 0, capture_dma_size = 0;

// Whether no sample of any pixel lies within 1/16 of a pixel of an upright edge at `at`.
bool clear_of_samples(const render_command &out, float at) {
    const float centre = out.reg(CTX::PA_SU_VTX_CNTL) & 1 ? 0.5f : 0.0f, reach = (out.reg(CTX::RB_SURFACE_INFO) >> 16) & 3 ? 0.375f : 0.0f;
    for (const float r : {-reach, reach})
        if (std::ceil(at - centre + r - 0.0625f) != std::ceil(at - centre + r + 0.0625f)) return false;
    return true;
}

// A corner of a rectangle in clip space (W 1) on the screen, off the rasteriser's 1/16-pixel steps or outside the clip volume:
// taken where no sample lies near its edge. A game whose pixels have their centres at whole numbers (PA_SU_VTX_CNTL bit 0)
// draws its full-screen passes half a pixel up and to the left, edges between the pixels: -0.5 to 639.5. The renderer moves
// such a draw by the half pixel, so its own clip volume holds the corner. No sample within 1/16 of the edge: neither the snap to
// the grid nor a last bit's difference in the GPU's sums moves the edge across one. (Not on a coarser grid: QUANT_MODE 1-4.)
bool between_samples(const render_command &out, float at, float scale, float offset) {
    const u32 grid = (out.reg(CTX::PA_SU_VTX_CNTL) >> 3) & 7;
    if (grid >= 1 && grid <= 4) return false;
    const bool half = !(out.reg(CTX::PA_SU_VTX_CNTL) & 1);
    const float lo = offset - std::fabs(scale), hi = offset + std::fabs(scale), moved = half ? at + 0.5f : at;
    if (lo != std::floor(lo) || hi != std::floor(hi) || !(moved >= lo - 0.0625f && moved <= hi + 0.0625f)) return false;
    return clear_of_samples(out, at);
}

// A list of 2 to 64 rectangles that may write every pixel it reaches: no colour masked or blended, no depth compared. (Only
// such a one is looked at: its corners are made on the CPU.)
bool rectangle_columns(const render_command &out) {
    const u32 n = out.initiator >> 16, depth = out.reg(CTX::RB_DEPTHCONTROL);
    return (out.initiator & 0x3f) == 8 && n >= 6 && n <= 192 && n % 3 == 0 && (!(depth & 2) || ((depth >> 4) & 7) == 7) && (out.reg(CTX::RB_MODECONTROL) & 7) == 4 &&
           (out.reg(CTX::RB_COLOR_MASK) & 0xf) == 0xf && (out.reg(CTX::blend_control(0)) & 0x1fff1fff) == 0x00010001;
}

// A single rectangle in clip space whose vertex shader makes its position by arithmetic (from the vertex's index and
// constants: a game's own full-screen passes without a vertex buffer): the shader run on the CPU for its three vertices
// (xenos_export.h), where the position is made by operations a CPU and a GPU give the same result for (sums, products,
// comparisons, picks, rounding to whole numbers; no division, root, power or dot product) from constants, fetched vertex
// data and the index alone: nothing a texture fetch brings in, no predicate, loop or relative address. Only a rectangle
// whose corners are the viewport's own (x and y each -1 or 1, W 1, z within 0 to 1), or within a pixel of them and between the
// samples (between_samples): a last bit's difference in the GPU's sums moves no edge across a sample.
// Or several side by side (rectangle_columns) that make one such rectangle: a depth put back into EDRAM as a colour is drawn
// as columns 40 pixels wide, each EDRAM tile's halves being the other way round for depth. Their outer edges as a single
// one's. An inner edge is two rectangles' own, and may lie on samples: on the 1/16-pixel grid (PA_SU_VTX_CNTL's), to which every vertex is snapped
// (xenos_vertex_main.glsl's xenos_window), both come to one point, or to two with no sample between them, whatever the last bit
// of each one's sum on the GPU. Off the grid it must be clear of the samples.
bool computed_positions(const shader &s, u64 met, const render_command &out, const u8 *ram, u64 ram_size, std::vector<float> &xs, std::vector<float> &ys) {
    static const bool off = test_env("XBOX360_COVER_RUN") && test_env("XBOX360_COVER_RUN")[0] == '0';
    const u32 vte = out.reg(CTX::PA_CL_VTE_CNTL);
    const u32 vertices_n = out.initiator >> 16;
    if (off || !capture_file || !s.parsed || s.program.pixel || (vte & 0x100) || (vte & 0xf) != 0xf || (out.initiator & 0x3f) != 8 ||
        (vertices_n != 3 && !rectangle_columns(out)) || out.indices >= 0 || out.index_key)
        return false;
    const auto &steps = s.program.steps;
    // What the position rests on, from the program's end back: each register's lanes, and the previous scalar result.
    std::array<u8, 128> needed{};
    bool ps_needed = false, exported = false;
    const auto vector_exact = [](u32 op) { return op <= UCODE::V_CND_GT; };
    const auto scalar_exact = [](u32 op) { return op == 0 || op == 2 || (op >= 5 && op <= 13) || op == 25 || (op >= 42 && op <= 47); };
    const auto take = [&](const UCODE::alu::source &src, u8 lanes) {
        if (!src.temporary) return !src.relative && !src.loop_relative;
        if (src.index >= needed.size()) return false;
        needed[src.index] |= lanes;
        return true;
    };
    for (size_t i = steps.size(); i-- > 0;) {
        const auto &st = steps[i];
        if (!UCODE::runs(st, met)) continue;
        if (st.predicated || st.saved) return false;
        switch (st.what) {
            case UCODE::step::kind::export_end: break;
            case UCODE::step::kind::texture_fetch: {
                u8 written = 0;
                for (u32 l = 0; l < 4; ++l) written |= st.tfetch.dst_swizzle[l] != UCODE::KEEP ? 1u << l : 0u;
                if (st.tfetch.dst_reg >= needed.size() || (needed[st.tfetch.dst_reg] & written)) return false;
            } break;
            case UCODE::step::kind::vertex_fetch: {
                u8 written = 0;
                for (u32 l = 0; l < 4; ++l) written |= st.vfetch.dst_swizzle[l] != UCODE::KEEP ? 1u << l : 0u;
                if (st.vfetch.dst_reg >= needed.size() || st.vfetch.src_reg >= needed.size()) return false;
                if (needed[st.vfetch.dst_reg] & written) {
                    needed[st.vfetch.dst_reg] &= static_cast<u8>(~written);
                    needed[st.vfetch.src_reg] |= static_cast<u8>(1u << (st.vfetch.src_component & 3));
                }
            } break;
            case UCODE::step::kind::alu: {
                const auto &a = st.op;
                if (UCODE::sets_address(a.vector_op, a.scalar_op)) return false;
                bool vector_used = false, scalar_used = false;
                // (An export's component in both masks is the constant 1, neither operation's: Far Cry 3's full-screen passes
                // give their W so.)
                const u8 scalar_lanes = static_cast<u8>(a.scalar_mask & 0xf & (a.exporting ? ~a.vector_mask : ~0u)),
                         vector_lanes = static_cast<u8>(a.vector_mask & 0xf & ~a.scalar_mask);
                if (a.exporting) {
                    if (a.vector_dest == 63) return false; // a point size
                    if (a.vector_dest == 62) vector_used = vector_lanes != 0, scalar_used = scalar_lanes != 0, exported = true;
                } else {
                    if (a.vector_dest >= needed.size() || a.scalar_dest >= needed.size()) return false;
                    vector_used = (needed[a.vector_dest] & vector_lanes) != 0, scalar_used = (needed[a.scalar_dest] & scalar_lanes) != 0;
                    needed[a.vector_dest] &= static_cast<u8>(~vector_lanes);
                    needed[a.scalar_dest] &= static_cast<u8>(~scalar_lanes);
                }
                if (a.scalar_op == UCODE::S_RETAIN_PREV) {
                    ps_needed = ps_needed || scalar_used; // the previous scalar result, as it is
                } else if (scalar_used || ps_needed) {
                    if (!scalar_exact(a.scalar_op)) return false;
                    ps_needed = false;
                    const int operands = UCODE::scalar_operands(a.scalar_op);
                    if (operands < 0 || (operands >= 1 && !take(a.scalar_a, static_cast<u8>(1u << (a.scalar_a.component & 3)))) ||
                        (operands >= 2 && !take(a.scalar_b, static_cast<u8>(1u << (a.scalar_b.component & 3)))))
                        return false;
                }
                if (vector_used) {
                    if (!vector_exact(a.vector_op)) return false;
                    const u32 sources = UCODE::vector_sources(a.vector_op);
                    if (!sources) return false;
                    for (u32 k = 0; k < sources; ++k) {
                        u8 lanes = 0;
                        for (u32 l = 0; l < 4; ++l) lanes |= static_cast<u8>(1u << (a.src[k].swizzle[l] & 3));
                        if (!take(a.src[k], lanes)) return false;
                    }
                }
            } break;
            default: return false; // loops, saved predicates
        }
    }
    if (!exported || ps_needed) return false;
    export_run er;
    er.vs = &s.program;
    er.met = met;
    er.file = capture_file;
    er.ram = const_cast<u8 *>(ram); // a probe writes nothing
    er.ram_size = ram_size;
    er.initiator = out.initiator;
    er.dma_base = capture_dma_base;
    er.dma_size = capture_dma_size;
    std::vector<std::array<float, 4>> positions;
    er.probe = &positions;
    er.probe_most = vertices_n;
    er.no_textures = true;
    std::vector<std::pair<u32, u32>> written;
    u64 vertices = 0;
    char failed[160] = {};
    if (!run_memory_exports(er, written, vertices, failed, sizeof failed) || positions.size() != vertices_n) return false;
    const float x_scale = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE)), x_offset = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE + 1));
    const float y_scale = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE + 2)), y_offset = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE + 3));
    if (vertices_n != 3) {
        // The columns as one rectangle's three corners.
        std::vector<std::pair<float, float>> spans;
        float top = 0.0f, bottom = 0.0f;
        for (size_t i = 0; i < positions.size(); i += 3) {
            const auto &a = positions[i], &b = positions[i + 1], &c = positions[i + 2];
            for (const auto *p : {&a, &b, &c})
                if (!((*p)[2] == positions[0][2] && (*p)[3] == 1.0f)) return false;
            const auto right_angle = [](const auto &k, const auto &l, const auto &m) {
                return (k[0] == l[0] && k[1] == m[1]) || (k[0] == m[0] && k[1] == l[1]);
            };
            if (!right_angle(a, b, c) && !right_angle(b, a, c) && !right_angle(c, a, b)) return false;
            const auto [x0, x1] = std::minmax({a[0], b[0], c[0]});
            const auto [y0, y1] = std::minmax({a[1], b[1], c[1]});
            if (!(x0 < x1 && y0 < y1) || (i && (y0 != top || y1 != bottom))) return false;
            top = y0, bottom = y1;
            spans.emplace_back(x0, x1);
        }
        std::sort(spans.begin(), spans.end());
        const u32 grid = (out.reg(CTX::PA_SU_VTX_CNTL) >> 3) & 7; // QUANT_MODE: 1/16 pixel, 1/8 to 1; 5-7 finer
        const float steps = grid <= 4 ? static_cast<float>(16u >> grid) : 16.0f;
        for (size_t i = 1; i < spans.size(); ++i) {
            const float edge = spans[i].first * x_scale + x_offset;
            const bool on_grid = edge * steps == std::floor(edge * steps);
            if (spans[i].first != spans[i - 1].second || (!on_grid && (steps != 16.0f || !clear_of_samples(out, edge)))) return false;
        }
        const float z = positions[0][2];
        positions = {{spans.front().first, top, z, 1.0f}, {spans.back().second, top, z, 1.0f}, {spans.front().first, bottom, z, 1.0f}};
    }
    for (const auto &p : positions) {
        if (!(p[2] >= 0.0f && p[2] <= 1.0f && p[3] == 1.0f)) return false;
        const float sx = p[0] * x_scale, sy = p[1] * y_scale;
        const float x = sx + x_offset, y = sy + y_offset;
        if (!(x > -16384.0f && x < 16384.0f && y > -16384.0f && y < 16384.0f)) return false;
        const auto own = [](float v, float at) { return (v == -1.0f || v == 1.0f) && at * 16.0f == std::floor(at * 16.0f); };
        const auto near_own = [&](float v, float at, float scale, float offset) {
            return std::fabs(std::fabs(v * scale) - std::fabs(scale)) <= 1.0f && between_samples(out, at, scale, offset);
        };
        if (!(own(p[0], x) || near_own(p[0], x, x_scale, x_offset)) || !(own(p[1], y) || near_own(p[1], y, y_scale, y_offset))) return false;
        xs.push_back(x);
        ys.push_back(y);
    }
    return true;
}

// The screen positions of a draw with no viewport transform (PA_CL_VTE_CNTL: not divided by W), where its vertex shader
// hands on x and y as it fetched them. False where it does not, or where they cannot be read.
// `clip_space`: a single rectangle's whose positions are divided by W and go through the viewport's scale and offset
// (a game's own full-screen passes), where the shader hands on a fetched x, y and z with a W of 1: their screen
// positions by that transform. Only those the clip volume holds whole (x and y within -1 to 1, z within 0 to 1:
// nothing clipped away under either convention for z) and that fall on the rasteriser's 1/16-pixel steps (none
// rounded onto another pixel's side), or that lie between the samples (between_samples).
bool fetched_positions(const shader &s, u64 met, const render_command &out, const u8 *ram, u64 ram_size, std::vector<float> &xs, std::vector<float> &ys,
                       bool &clip_space) {
    const u32 vte = out.reg(CTX::PA_CL_VTE_CNTL);
    const u32 prim = out.initiator & 0x3f;
    clip_space = !(vte & 0x100);
    if (clip_space ? (vte & 0xf) != 0xf || prim != 8 || (out.initiator >> 16) != 3 : (vte & 0x3f) != 0) return false; // (columns: computed_positions)
    if (prim == 1 || !s.parsed || !fetches_by_vertex_index(s.program, met)) return false;
    const auto &steps = s.program.steps;
    size_t at = steps.size();
    for (size_t i = 0; i < steps.size(); ++i) {
        const auto &st = steps[i];
        if (st.what == UCODE::step::kind::loop_start) return false;
        if (st.what != UCODE::step::kind::alu || !st.op.exporting || !UCODE::runs(st, met)) continue;
        if (st.op.vector_dest == 63) return false; // a point size
        if (st.op.vector_dest != 62) continue;
        if (at != steps.size()) return false;
        at = i;
    }
    if (at == steps.size()) return false;
    const auto &a = steps[at].op;
    const auto &p = a.src[0], &q = a.src[1];
    if (a.vector_op != UCODE::V_MAX || (a.vector_mask & 3) != 3 || (a.scalar_mask & 3) || a.vector_clamp || !p.temporary || !q.temporary ||
        p.index != q.index || p.negate || q.negate || p.absolute || q.absolute || p.relative || q.relative || p.swizzle[0] != 0 ||
        p.swizzle[1] != 1 || q.swizzle[0] != 0 || q.swizzle[1] != 1)
        return false;
    // (Clip space: z and W handed on too.)
    if (clip_space && ((a.vector_mask & 0xc) != 0xc || (a.scalar_mask & 0xc) || p.swizzle[2] != 2 || p.swizzle[3] != 3 || q.swizzle[2] != 2 || q.swizzle[3] != 3)) return false;
    // The fetch that last set its x and y, and nothing else setting them before the export.
    const u32 reg = p.index;
    const u32 lanes = clip_space ? 0xf : 3;
    const UCODE::vertex_fetch *f = nullptr;
    for (size_t i = 0; i < at; ++i) {
        const auto &st = steps[i];
        if (!UCODE::runs(st, met)) continue;
        if (st.what == UCODE::step::kind::vertex_fetch && st.vfetch.dst_reg == reg) {
            const auto &v = st.vfetch;
            if (v.dst_swizzle[0] == UCODE::KEEP && v.dst_swizzle[1] == UCODE::KEEP) {
                if (clip_space && (v.dst_swizzle[2] != UCODE::KEEP || v.dst_swizzle[3] != UCODE::KEEP)) return false;
                continue;
            }
            if (v.dst_swizzle[0] != 0 || v.dst_swizzle[1] != 1 || st.predicated || st.saved) return false;
            // (Clip space: its z fetched with them, its W the constant 1.)
            if (clip_space && (v.dst_swizzle[2] != 2 || v.dst_swizzle[3] != UCODE::ONE)) return false;
            f = &v;
        } else if (st.what == UCODE::step::kind::texture_fetch && st.tfetch.dst_reg == reg) {
            if (st.tfetch.dst_swizzle[0] != UCODE::KEEP || st.tfetch.dst_swizzle[1] != UCODE::KEEP) return false;
            if (clip_space && (st.tfetch.dst_swizzle[2] != UCODE::KEEP || st.tfetch.dst_swizzle[3] != UCODE::KEEP)) return false;
        } else if (st.what == UCODE::step::kind::alu && !st.op.exporting) {
            if ((st.op.vector_dest == reg && (st.op.vector_mask & lanes)) || (st.op.scalar_dest == reg && (st.op.scalar_mask & lanes))) return false;
        }
    }
    if (!f || (f->format != VF_32_32_FLOAT && f->format != VF_32_32_32_FLOAT && f->format != VF_32_32_32_32_FLOAT)) return false;
    if (clip_space && f->format == VF_32_32_FLOAT) return false;
    const i32 m = out.vertices[f->slot];
    u32 lo = 0, hi = 0;
    if ((m < 0 && !out.vertex_keys[f->slot]) || !index_range(out, lo, hi) || hi - lo > 65536) return false;
    // Rectangles (a list of three corners each) not generated in order: their fourth corner is not
    // among the vertices.
    if (prim == 8 && (out.indices >= 0 || out.index_key)) return false;
    // Its copy's bytes, or a kept buffer's as RAM holds them now (the bytes its key was made from).
    std::span<const u8> bytes;
    if (m >= 0) bytes = out.memory[static_cast<size_t>(m)].bytes;
    else {
        const u32 at = (out.fetch[2 * f->slot] & ~3u) + 4 * out.vertex_skip[f->slot], n = out.vertex_bytes[f->slot];
        if (u64{at} + n > ram_size) return false;
        bytes = std::span<const u8>(ram + at, n);
    }
    const u32 endian = out.fetch[2 * f->slot + 1] & 3, skip = out.vertex_skip[f->slot];
    xs.reserve(hi - lo + 1);
    ys.reserve(hi - lo + 1);
    const float x_scale = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE)), x_offset = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE + 1));
    const float y_scale = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE + 2)), y_offset = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE + 3));
    for (u64 v = lo; v <= hi; ++v) {
        const u64 w = v * f->stride + f->offset;
        if (w < skip || 4 * (w - skip) + (clip_space ? 12 : 8) > bytes.size()) return false;
        u32 xw, yw;
        std::memcpy(&xw, bytes.data() + 4 * (w - skip), 4);
        std::memcpy(&yw, bytes.data() + 4 * (w - skip) + 4, 4);
        float x = std::bit_cast<float>(swap(xw, endian)), y = std::bit_cast<float>(swap(yw, endian));
        if (clip_space) {
            u32 zw;
            std::memcpy(&zw, bytes.data() + 4 * (w - skip) + 8, 4);
            const float z = std::bit_cast<float>(swap(zw, endian));
            if (!(z >= 0.0f && z <= 1.0f)) return false;
            const bool x_within = x >= -1.0f && x <= 1.0f, y_within = y >= -1.0f && y <= 1.0f;
            const float sx = x * x_scale, sy = y * y_scale;
            x = sx + x_offset, y = sy + y_offset;
            if (!(x > -16384.0f && x < 16384.0f && y > -16384.0f && y < 16384.0f)) return false;
            if (!(x_within && x * 16.0f == std::floor(x * 16.0f)) && !between_samples(out, x, x_scale, x_offset)) return false;
            if (!(y_within && y * 16.0f == std::floor(y * 16.0f)) && !between_samples(out, y, y_scale, y_offset)) return false;
        }
        if (!(x > -16384.0f && x < 16384.0f && y > -16384.0f && y < 16384.0f)) return false;
        xs.push_back(x);
        ys.push_back(y);
    }
    return true;
}

// Either: the positions as fetched, else (a single rectangle in clip space) as the shader computes them.
bool screen_positions(const shader &s, u64 met, const render_command &out, const u8 *ram, u64 ram_size, std::vector<float> &xs, std::vector<float> &ys,
                      bool &clip_space) {
    if (fetched_positions(s, met, out, ram, ram_size, xs, ys, clip_space)) return true;
    xs.clear(), ys.clear();
    return clip_space && computed_positions(s, met, out, ram, ram_size, xs, ys);
}

// Its vertices moved by the window offset, where PA_SU_SC_MODE_CNTL says so.
void window_offset(const render_command &out, i32 &ox, i32 &oy) {
    ox = oy = 0;
    if ((out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 16) & 1) {
        const u32 off = out.reg(CTX::PA_SC_WINDOW_OFFSET);
        ox = static_cast<i32>(off << 17) >> 17;
        oy = static_cast<i32>(off << 1) >> 17;
    }
}

// A draw with no viewport transform (PA_CL_VTE_CNTL: screen-space positions, not divided by W)
// under Direct3D's unbounded window scissor (8192): the pixels its vertices reach, where the vertex
// shader passes a fetched 32-bit float position straight to its export (a max of one register with
// itself: Direct3D's screen-space quads). Its target, pass and EDRAM claim are bounded by it; the
// scissor alone had made BioShock Infinite's 128x128 targets 8192 rows tall, over every EDRAM tile.
// (Xenia estimates the same extent by running the vertex shader on the CPU.) False where it cannot
// say: the scissor bounds the draw then.
bool screen_extent(const render_command &out, const std::vector<float> &xs, const std::vector<float> &ys, u32 &x1, u32 &y1) {
    if (((out.reg(CTX::PA_SC_WINDOW_SCISSOR_BR) >> 16) & 0x7fff) < 8192) return false;
    const u32 prim = out.initiator & 0x3f;
    float mx = 0.0f, my = 0.0f;
    for (size_t i = 0; i < xs.size(); ++i) mx = std::max(mx, xs[i]), my = std::max(my, ys[i]);
    // A rectangle's fourth corner: its diagonal's ends less the third corner (the diagonal the
    // longest of the three sides between them).
    if (prim == 8)
        for (size_t i = 0; i + 2 < xs.size(); i += 3) {
            const auto d = [&](size_t a, size_t b) { return (xs[i + a] - xs[i + b]) * (xs[i + a] - xs[i + b]) + (ys[i + a] - ys[i + b]) * (ys[i + a] - ys[i + b]); };
            const float d01 = d(0, 1), d12 = d(1, 2), d02 = d(0, 2);
            const size_t c = d12 >= d01 && d12 >= d02 ? 0 : d02 >= d01 ? 1 : 2; // the corner off the diagonal
            const size_t a = c == 0 ? 1 : 0, b = c == 2 ? 1 : 2;
            mx = std::max(mx, xs[i + a] + xs[i + b] - xs[i + c]), my = std::max(my, ys[i + a] + ys[i + b] - ys[i + c]);
        }
    i32 ox, oy;
    window_offset(out, ox, oy);
    // One past the last pixel a sample at most mx reaches: a pixel's samples lie within 0.375 of its
    // centre, whichever half-pixel convention, so none of pixel ceil(mx + 0.375) is covered. Tight,
    // not a pixel over: a 4x-MSAA surface's EDRAM rows are 8 pixels, so a rectangle to 359.5 taken
    // as reaching 361 claimed a tile row past the surface (Dishonored's 640x360 4x depth clear over
    // its 8:8:8:8 colour target's first row of tiles, whose bits then came back as a red bar).
    x1 = static_cast<u32>(std::clamp(static_cast<i32>(std::ceil(mx + 0.375f)) + ox, 1, 16384));
    y1 = static_cast<u32>(std::clamp(static_cast<i32>(std::ceil(my + 0.375f)) + oy, 1, 16384));
    return true;
}

// The pixels a draw of one upright rectangle covers whole (render_command::cover_x0): a rectangle list's three corners, two
// of its sides along the axes. A pixel's samples lie within 0.375 of its centre (a single-sampled one's at it; the wider
// bound for all), its centre at its number or half past it by PA_SU_VTX_CNTL bit 0.
void rectangle_cover(const std::vector<float> &xs, const std::vector<float> &ys, render_command &out, bool &exact) {
    exact = false;
    if ((out.initiator & 0x3f) != 8 || xs.size() != 3) return;
    const auto upright = [&](size_t corner, size_t a, size_t b) {
        return (xs[corner] == xs[a] && ys[corner] == ys[b]) || (xs[corner] == xs[b] && ys[corner] == ys[a]);
    };
    if (!upright(0, 1, 2) && !upright(1, 0, 2) && !upright(2, 0, 1)) return;
    const auto [x0, x1] = std::minmax_element(xs.begin(), xs.end());
    const auto [y0, y1] = std::minmax_element(ys.begin(), ys.end());
    const float centre = out.reg(CTX::PA_SU_VTX_CNTL) & 1 ? 0.5f : 0.0f;
    const u32 msaa = (out.reg(CTX::RB_SURFACE_INFO) >> 16) & 3;
    const float reach = msaa ? 0.375f : 0.0f;
    i32 ox, oy;
    window_offset(out, ox, oy);
    out.cover_x0 = static_cast<i32>(std::ceil(*x0 - centre + reach)) + ox, out.cover_y0 = static_cast<i32>(std::ceil(*y0 - centre + reach)) + oy;
    // (A sample on the right or bottom edge is not the rectangle's.)
    out.cover_x1 = static_cast<i32>(std::ceil(*x1 - centre - reach)) + ox, out.cover_y1 = static_cast<i32>(std::ceil(*y1 - centre - reach)) + oy;
    if (out.cover_x1 <= out.cover_x0 || out.cover_y1 <= out.cover_y0) out.cover_x0 = out.cover_y0 = out.cover_x1 = out.cover_y1 = 0;
    // (No pixel partly in it: every one a sample reaches has all of them in.)
    exact = out.cover_x1 > out.cover_x0 && std::ceil(*x0 - centre - reach) == std::ceil(*x0 - centre + reach) && std::ceil(*y0 - centre - reach) == std::ceil(*y0 - centre + reach) &&
            std::ceil(*x1 - centre - reach) == std::ceil(*x1 - centre + reach) && std::ceil(*y1 - centre - reach) == std::ceil(*y1 - centre + reach);
}

// The vertex fetch whose first `components` an export of the vertex shader's hands on as they are (a max of the register with
// itself, 32-bit floats, no other step writing it between); null where it is anything else. `what`: 62 the position, 0-15.
const UCODE::vertex_fetch *handed_on(const shader &s, u64 met, u32 what, u32 components) {
    const auto &steps = s.program.steps;
    const u32 mask = (1u << components) - 1;
    size_t at = steps.size();
    for (size_t i = 0; i < steps.size(); ++i) {
        const auto &st = steps[i];
        if (st.what == UCODE::step::kind::loop_start) return nullptr;
        if (st.what != UCODE::step::kind::alu || !st.op.exporting || !UCODE::runs(st, met) || st.op.vector_dest != what) continue;
        if (at != steps.size()) return nullptr;
        at = i;
    }
    if (at == steps.size()) return nullptr;
    const auto &a = steps[at].op;
    const auto &p = a.src[0], &q = a.src[1];
    if (a.vector_op != UCODE::V_MAX || (a.vector_mask & mask) != mask || (a.scalar_mask & mask) || a.vector_clamp || steps[at].predicated || steps[at].saved ||
        !p.temporary || !q.temporary || p.index != q.index || p.negate || q.negate || p.absolute || q.absolute || p.relative || q.relative)
        return nullptr;
    for (u32 k = 0; k < components; ++k)
        if (p.swizzle[k] != k || q.swizzle[k] != k) return nullptr;
    const u32 reg = p.index;
    const UCODE::vertex_fetch *f = nullptr;
    for (size_t i = 0; i < at; ++i) {
        const auto &st = steps[i];
        if (!UCODE::runs(st, met)) continue;
        if (st.what == UCODE::step::kind::vertex_fetch && st.vfetch.dst_reg == reg) {
            for (u32 k = 0; k < components; ++k)
                if (st.vfetch.dst_swizzle[k] != k) return nullptr;
            if (st.predicated || st.saved) return nullptr;
            f = &st.vfetch;
        } else if (st.what == UCODE::step::kind::texture_fetch && st.tfetch.dst_reg == reg) {
            return nullptr;
        } else if (st.what == UCODE::step::kind::alu && !st.op.exporting) {
            if ((st.op.vector_dest == reg && st.op.vector_mask) || (st.op.scalar_dest == reg && st.op.scalar_mask)) return nullptr;
        }
    }
    const u32 has = !f ? 0 : f->format == VF_32_32_32_32_FLOAT ? 4 : f->format == VF_32_32_32_FLOAT ? 3 : f->format == VF_32_32_FLOAT ? 2 : 0;
    return has >= components ? f : nullptr;
}

// Those components at the draw's three vertices, where they are the same at each. (screen_positions has found it a draw whose
// vertices are fetched by their index, not indexed.)
bool same_at_each(const render_command &out, const UCODE::vertex_fetch &f, u32 components, const u8 *ram, u64 ram_size, std::array<float, 4> &value) {
    const i32 m = out.vertices[f.slot];
    u32 lo = 0, hi = 0;
    if ((m < 0 && !out.vertex_keys[f.slot]) || !index_range(out, lo, hi) || hi - lo != 2) return false;
    std::span<const u8> bytes;
    if (m >= 0) bytes = out.memory[static_cast<size_t>(m)].bytes;
    else {
        const u32 at = (out.fetch[2 * f.slot] & ~3u) + 4 * out.vertex_skip[f.slot], n = out.vertex_bytes[f.slot];
        if (u64{at} + n > ram_size) return false;
        bytes = std::span<const u8>(ram + at, n);
    }
    const u32 endian = out.fetch[2 * f.slot + 1] & 3, skip = out.vertex_skip[f.slot];
    std::array<u32, 4> first{};
    for (u64 v = lo; v <= hi; ++v) {
        const u64 w = v * f.stride + f.offset;
        if (w < skip || 4 * (w - skip + components) > bytes.size()) return false;
        for (u32 k = 0; k < components; ++k) {
            u32 word;
            std::memcpy(&word, bytes.data() + 4 * (w - skip + k), 4);
            word = swap(word, endian);
            if (v == lo) first[k] = word;
            else if (first[k] != word) return false;
        }
    }
    for (u32 k = 0; k < components; ++k) value[k] = std::bit_cast<float>(first[k]);
    return true;
}

// render_command::flat, of a draw whose rectangle covers whole pixels alone.
void flat_rectangle(render_command &out, const u8 *ram, u64 ram_size) {
    std::array<float, 4> v{};
    if (const auto *f = handed_on(*out.vs, out.vs_met, 62, 3)) {
        // Its depth: the third component alone need be the same.
        UCODE::vertex_fetch z = *f;
        z.offset += 2;
        // Outside 0 to 1 it is brought to the nearer where nothing is clipped (Rise of the Tomb Raider's clears of its colour through
        // the depth: -3.7e-9).
        const bool unclipped = (out.reg(CTX::PA_CL_CLIP_CNTL) >> 16) & 1;
        if (same_at_each(out, z, 1, ram, ram_size, v) && ((v[0] >= 0.0f && v[0] <= 1.0f) || (unclipped && std::isfinite(v[0]))))
            out.flat |= render_command::FLAT_DEPTH, out.flat_z = std::clamp(v[0], 0.0f, 1.0f);
    }
    // Its colour: the pixel shader one step, an interpolator to its first output.
    const UCODE::step *only = nullptr;
    for (const auto &st : out.ps->program.steps) {
        if (!UCODE::runs(st, out.ps_met)) continue;
        if (st.what != UCODE::step::kind::alu) return;
        const auto &a = st.op;
        if (!a.exporting && !a.vector_mask && !a.scalar_mask && a.scalar_op == UCODE::S_RETAIN_PREV) continue; // a nop
        if (only) return;
        only = &st;
    }
    if (!only || !only->op.exporting || only->op.vector_dest != 0 || only->op.vector_mask != 0xf || only->op.scalar_mask || only->op.vector_clamp ||
        only->predicated || only->saved || only->op.vector_op != UCODE::V_MAX || only->op.scalar_op != UCODE::S_RETAIN_PREV)
        return;
    const auto &p = only->op.src[0], &q = only->op.src[1];
    const std::array<u8, 4> as_is{0, 1, 2, 3};
    if (!p.temporary || !q.temporary || p.index != q.index || p.negate || q.negate || p.absolute || q.absolute || p.relative || q.relative ||
        p.swizzle != as_is || q.swizzle != as_is || p.index > ((out.reg(CTX::SQ_PROGRAM_CNTL) >> 8) & 0x3f) || p.index > 15)
        return;
    // (The generated parameters may stand in that register.)
    if (((out.reg(CTX::SQ_PROGRAM_CNTL) >> 18) & 1) && ((out.reg(CTX::SQ_CONTEXT_MISC) >> 8) & 0xff) == p.index) return;
    if (const auto *f = handed_on(*out.vs, out.vs_met, p.index, 4); f && same_at_each(out, *f, 4, ram, ram_size, out.flat_color)) out.flat |= render_command::FLAT_COLOR;
}
} // namespace
