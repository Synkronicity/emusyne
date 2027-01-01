// A draw packet's draw or resolve: a memory export first where its vertex shader makes one, then
// recorded (capture) and handed to the renderer as batches fill or a resolve needs.
bool core::draw_packet(u32 initiator, u32 dma_base, u32 dma_size, char *why, size_t why_size) {
    // A vertex shader that exports to memory: its exports made here, in the ring's order, after
    // the resolves and writes before them (xenos_export.h).
    // XBOX360_EXPORT_ON_CPU=1: every memory export made by the CPU, as before 2026-12-10;
    // XBOX360_EXPORT_VERIFY=1: by both, the GPU's compared with the CPU's when its batch retires.
    static const bool exports_on_cpu = test_env("XBOX360_EXPORT_ON_CPU") != nullptr;
    static const bool exports_verify = test_env("XBOX360_EXPORT_VERIFY") != nullptr;
    bool exported_on_gpu = false;
    if (constants_coming && loaded[0] && loaded[0]->parsed && loaded[0]->program.memory_export &&
        !constants_here(loaded[0].get(), "constants of a memory export's, themselves another's result", why, why_size))
        return false;
    if (loaded[0] && loaded[0]->parsed && loaded[0]->program.memory_export && !exports_on_cpu && async_resolves.load(std::memory_order_relaxed) &&
        !gpu_export(initiator, dma_base, dma_size, exports_verify, exported_on_gpu, why, why_size))
        return false;
    if (loaded[0] && loaded[0]->parsed && loaded[0]->program.memory_export && (!exported_on_gpu || exports_verify)) {
        // Only for the GPU's work whose results it reads or writes over (touch, below), not for every draw before it, whose
        // inputs were copied as they were recorded: Halo 3 updates its particles by ~40 such draws a picture, the first of
        // them waiting ~9 ms. XBOX360_EXPORT_SETTLE=1: for all of it, as before 2026-12-15.
        static const bool settle_all = test_env("XBOX360_EXPORT_SETTLE") != nullptr;
        const bool unsettled = jobs_unsettled;
        if ((settle_all || exports_verify) && jobs_unsettled && !settle_pending("a memory export", why, why_size)) return false;
        export_run er;
        er.vs = &loaded[0]->program;
        er.met = UCODE::guards_met(loaded[0]->program, std::span<const u32, UCODE::BOOL_COUNT>(file.data() + UCODE::BOOL_BASE, UCODE::BOOL_COUNT));
        er.file = file.data();
        er.ram = port.ram;
        er.ram_size = port.ram_size;
        er.initiator = initiator;
        er.dma_base = dma_base;
        er.dma_size = dma_size;
        // Its reads and writes are RAM's: kept resolves where it reads (its indices and streams)
        // and where each export writes put there first (export_run::touch).
        // A resolve or export of the GPU's still to land there is waited for.
        er.touch_context = this;
        er.touch = [](void *c, u32 at, u32 bytes, char *why, size_t why_size) {
            auto &self = *static_cast<core *>(c);
            for (const auto &p : self.pending)
                if (!p.kept && at < p.end && u64{at} + bytes > p.begin) {
                    if (!self.settle_pending("a memory export (over a pending resolve's destination)", why, why_size)) return false;
                    break;
                }
            if (self.keep_resolves)
                for (const auto &p : self.pending)
                    if (p.kept && at < p.end && u64{at} + bytes > p.begin && any_page_kept(std::max<u64>(at, p.begin), std::min<u64>(u64{at} + bytes, p.end)))
                        return self.release_kept(at & ~0xfffu, static_cast<u32>(std::min<u64>((u64{at} + bytes + 0xfff) & ~u64{0xfff}, 0xffffffffu)),
                                                 why, why_size, 2);
            return true;
        };
        std::vector<std::pair<u32, u32>> written;
        u64 vertices = 0;
        // XBOX360_EXPORT_LOG=from (a debugging aid): each memory export draw from that frame on, its frame, what it wrote,
        // the textures it read, and the kept resolves it put into RAM (their bytes), the first 3,000.
        static const u64 export_log_from = test_env("XBOX360_EXPORT_LOG") ? std::strtoull(test_env("XBOX360_EXPORT_LOG"), nullptr, 0) : ~0ull;
        const bool export_log = frame.load(std::memory_order_relaxed) >= export_log_from;
        static u32 export_logged = 0;
        const u64 released_before = kept_release_bytes.load(std::memory_order_relaxed);
        const bool waited = unsettled && !jobs_unsettled;
        static thread_local double touch_ms = 0;
        touch_ms = 0;
        if (export_log && er.touch) {
            // The releases' own time, measured around the touch.
            static auto inner = er.touch;
            inner = er.touch;
            er.touch = [](void *c, u32 at, u32 bytes, char *why, size_t why_size) {
                const auto t0 = std::chrono::steady_clock::now();
                const bool ok = inner(c, at, bytes, why, why_size);
                touch_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                return ok;
            };
        }
        const auto export_from = std::chrono::steady_clock::now();
        if (!run_memory_exports(er, written, vertices, why, why_size)) return false;
        if (export_to_verify) {
            // The destination as the CPU left it, for the renderer to compare with its own.
            render_command &v = *export_to_verify;
            v.rare_to_set().export_expected.assign(port.ram + v.export_begin, port.ram + v.export_begin + v.export_bytes);
            commands.push_back(std::move(v));
            export_to_verify.reset();
            batch_resolves = true;
            jobs_unsettled = true;
            if (++resolves_held >= 8 || batch_full()) flush_batch(5);
        }
        const double export_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - export_from).count();
        if (export_log && export_logged < 3000) {
            ++export_logged;
            u64 bytes = 0;
            for (const auto &w : written) bytes += w.second;
            std::fprintf(stderr, "[xenos export] frame %llu vs %016llx: %llu vertices, %llu bytes in %zu ranges from %08x; released %.2f MB of kept "
                                 "resolves; settled pending jobs first: %s; %.2f ms in all, %.2f ms of it releasing; streams",
                         static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), static_cast<unsigned long long>(loaded[0]->hash),
                         static_cast<unsigned long long>(vertices), static_cast<unsigned long long>(bytes), written.size(),
                         written.empty() ? 0u : written[0].first, (kept_release_bytes.load(std::memory_order_relaxed) - released_before) / 1048576.0,
                         waited ? "yes" : "no", export_ms, touch_ms);
            u64 done_slots = 0;
            for (const auto &st : loaded[0]->program.steps) {
                if (st.what != UCODE::step::kind::vertex_fetch || (done_slots >> st.vfetch.slot & 1)) continue;
                done_slots |= 1ull << st.vfetch.slot;
                std::fprintf(stderr, " %u at %08x (%u words)", st.vfetch.slot, file[0x4800 + 2 * st.vfetch.slot] & ~3u,
                             (file[0x4800 + 2 * st.vfetch.slot + 1] >> 2) & 0xffffff);
            }
            std::fprintf(stderr, "; textures");
            u32 texture_slots = 0;
            for (const auto &st : loaded[0]->program.steps) {
                if (st.what != UCODE::step::kind::texture_fetch || (texture_slots >> st.tfetch.slot & 1)) continue;
                texture_slots |= 1u << st.tfetch.slot;
                const u32 *k = file.data() + 0x4800 + 6 * st.tfetch.slot;
                std::fprintf(stderr, " %u at %08x (format %u, %ux%u)", st.tfetch.slot, k[1] & ~0xfffu, k[1] & 0x3f, (k[2] & 0x1fff) + 1, ((k[2] >> 13) & 0x1fff) + 1);
            }
            std::fprintf(stderr, "\n");
        }
        for (const auto &[at, bytes] : written) jsm::g_ram_write_log.note(port.ram + at, bytes);
        if (!jsm::g_ram_write_log.active() && !written.empty()) textures.forget_reads();
        report_unmodelled("xenos CP", "a vertex shader's memory export: run on the CPU as its draw is taken from the ring, after the resolves before it (xenos_export.h)");
        if (draw_trace && tracing.load(std::memory_order_relaxed)) {
            u64 bytes = 0;
            for (const auto &w : written) bytes += w.second;
            std::fprintf(stderr, "[xenos draw] memory export: %llu vertices, %llu bytes in %zu ranges, the first at %08x\n",
                         static_cast<unsigned long long>(vertices), static_cast<unsigned long long>(bytes), written.size(),
                         written.empty() ? 0u : written[0].first);
        }
    }
    // XBOX360_VS_PROBE=hash[,n]: a draw whose vertex shader has that hash (the draw trace's "vs") run
    // on the CPU (xenos_export.cpp's interpreter) for its first n vertices (6), each one's position
    // export and where the viewport puts it: an implementation apart from the host shader's.
    // XBOX360_VS_PROBE=all[,n]: every draw, its first n vertices (64), a line each: how many land
    // inside the clip volume, behind the eye (w <= 0), not finite, and how many distinct positions
    // (geometry collapsed to a point shows as 1), with their box on screen, and a line for each
    // texture its pixel shader fetches (the fetch constant's fields).
    // XBOX360_VS_PROBE_FRAMES=a,b: only in frames a to b-1.
    // XBOX360_PS_LIST=hash (a debugging aid): the first draw with that pixel shader lists its parsed
    // steps (texture fetches, ALU ops by number with their operands, guards and predicates) and the
    // values of the constants they read, once.
    // XBOX360_VS_LIST=hash: the same for a vertex shader (its constants c0 on, not c256 on).
    // ",all" after the hash: every draw with it, not the first alone (its draw number given).
    for (u32 which = 0; which < 2; ++which) {
        static const char *const list_envs[2] = {test_env("XBOX360_VS_LIST"), test_env("XBOX360_PS_LIST")};
        const char *list_env = list_envs[which];
        if (!list_env || !loaded[which] || !loaded[which]->parsed) continue;
        const u64 want = std::strtoull(list_env, nullptr, 16);
        static bool listed_by[2] = {};
        bool &listed = listed_by[which];
        const bool every = std::strstr(list_env, ",all") != nullptr;
        if ((!listed || every) && loaded[which]->hash == want) {
            listed = true;
            if (every) std::fprintf(stderr, "[xenos ps list] -- draw %llu\n", static_cast<unsigned long long>(draws_done.load(std::memory_order_relaxed)));
            const auto &prog = loaded[which]->program;
            const u64 met = UCODE::guards_met(prog, std::span<const u32, UCODE::BOOL_COUNT>(file.data() + UCODE::BOOL_BASE, UCODE::BOOL_COUNT));
            std::fprintf(stderr, "[xenos ps list] %s %016llx: %zu steps, guards met %08x\n", which ? "ps" : "vs", static_cast<unsigned long long>(want), prog.steps.size(), met);
            const auto src = [&](const UCODE::alu::source &o) {
                char b[64];
                std::snprintf(b, sizeof b, "%s%s%c%u%s.%c%c%c%c%s", o.negate ? "-" : "", o.absolute ? "|" : "", o.temporary ? 'r' : 'c', o.index,
                              o.relative ? "[a0]" : o.loop_relative ? "[aL]" : "", "xyzw"[o.swizzle[0] & 3], "xyzw"[o.swizzle[1] & 3],
                              "xyzw"[o.swizzle[2] & 3], "xyzw"[o.swizzle[3] & 3], o.absolute ? "|" : "");
                return std::string(b);
            };
            std::vector<u32> consts;
            for (size_t i = 0; i < prog.steps.size(); ++i) {
                const auto &st = prog.steps[i];
                char head[64];
                std::snprintf(head, sizeof head, "  %3zu%s%s%s", i, st.guard >= 0 ? ((met >> st.guard) & 1 ? " [g+]" : " [g-]") : "",
                              st.predicated ? (st.condition ? " (p)" : " (!p)") : "", st.saved ? " (saved)" : "");
                if (st.what == UCODE::step::kind::vertex_fetch) {
                    const auto &v = st.vfetch;
                    const u32 *k = file.data() + render_command::FETCH_BASE + 2 * v.slot;
                    std::fprintf(stderr, "[xenos ps list] %s vfetch r%u.%c%c%c%c <- slot %u (r%u.%c) offset %u stride %u format %u%s%s exp %d; constant %08x %08x\n",
                                 head, v.dst_reg, "xyzw01?_"[v.dst_swizzle[0] & 7], "xyzw01?_"[v.dst_swizzle[1] & 7], "xyzw01?_"[v.dst_swizzle[2] & 7],
                                 "xyzw01?_"[v.dst_swizzle[3] & 7], v.slot, v.src_reg, "xyzw"[v.src_component & 3], v.offset, v.stride, v.format,
                                 v.is_signed ? " signed" : "", v.integer ? " integer" : "", v.exp_adjust, k[0], k[1]);
                    continue;
                }
                if (st.what == UCODE::step::kind::texture_fetch) {
                    std::fprintf(stderr, "[xenos ps list] %s tfetch r%u <- slot %u (r%u.%c%c%c) dim %u\n", head, st.tfetch.dst_reg, st.tfetch.slot,
                                 st.tfetch.src_reg, "xyzw"[st.tfetch.src_swizzle[0] & 3], "xyzw"[st.tfetch.src_swizzle[1] & 3],
                                 "xyzw"[st.tfetch.src_swizzle[2] & 3], st.tfetch.dimension);
                } else if (st.what == UCODE::step::kind::alu) {
                    const auto &a = st.op;
                    for (const auto *o : {&a.src[0], &a.src[1], &a.src[2], &a.scalar_a, &a.scalar_b})
                        if (!o->temporary && std::find(consts.begin(), consts.end(), o->index) == consts.end()) consts.push_back(o->index);
                    std::fprintf(stderr, "[xenos ps list] %s alu v%u -> %s%u mask %x (%s, %s, %s) | s%u -> %u mask %x (%s, %s)%s\n", head, a.vector_op,
                                 a.exporting ? "e" : "r", a.vector_dest, a.vector_mask, src(a.src[0]).c_str(), src(a.src[1]).c_str(), src(a.src[2]).c_str(),
                                 a.scalar_op, a.scalar_dest, a.scalar_mask, src(a.scalar_a).c_str(), src(a.scalar_b).c_str(), a.exporting ? " export" : "");
                } else {
                    std::fprintf(stderr, "[xenos ps list] %s kind %u\n", head, static_cast<u32>(st.what));
                }
            }
            std::sort(consts.begin(), consts.end());
            for (u32 n : consts) {
                const auto f = [&](u32 k) { return std::bit_cast<float>(file[0x4000 + 4 * ((which ? 256 : 0) + n) + k]); };
                std::fprintf(stderr, "[xenos ps list]   c%u = %.9g %.9g %.9g %.9g\n", n, f(0), f(1), f(2), f(3));
            }
        }
    }
    static const char *probe_env = test_env("XBOX360_VS_PROBE");
    static const auto probe_frames = [] {
        const char *e = test_env("XBOX360_VS_PROBE_FRAMES");
        std::pair<u64, u64> r{0, ~0ull};
        if (e) {
            char *comma{};
            r.first = std::strtoull(e, &comma, 0);
            if (comma && *comma == ',') r.second = std::strtoull(comma + 1, nullptr, 0);
        }
        return r;
    }();
    const u64 frame_now = frame.load(std::memory_order_relaxed);
    if (probe_env && loaded[0] && loaded[0]->parsed && frame_now >= probe_frames.first && frame_now < probe_frames.second) {
        char *end{};
        static const bool probe_all = std::strncmp(probe_env, "all", 3) == 0;
        static const u64 probe_hash = probe_all ? 0 : std::strtoull(probe_env, &end, 16);
        static const char *const probe_rest = probe_all ? probe_env + 3 : end;
        static const u32 probe_most = probe_rest && *probe_rest == ',' ? static_cast<u32>(std::strtoul(probe_rest + 1, nullptr, 0))
                                                                      : (probe_all ? 64u : 6u);
        if (probe_all || loaded[0]->hash == probe_hash) {
            export_run er;
            er.vs = &loaded[0]->program;
            er.met = UCODE::guards_met(loaded[0]->program, std::span<const u32, UCODE::BOOL_COUNT>(file.data() + UCODE::BOOL_BASE, UCODE::BOOL_COUNT));
            er.file = file.data();
            er.ram = port.ram;
            er.ram_size = port.ram_size;
            er.initiator = initiator;
            er.dma_base = dma_base;
            er.dma_size = dma_size;
            std::vector<std::array<float, 4>> positions, interps;
            er.probe = &positions;
            if (!probe_all) er.probe_interp = &interps;
            er.probe_most = probe_most;
            std::vector<std::pair<u32, u32>> written;
            u64 vertices = 0;
            char failed[240] = {};
            const bool ok = run_memory_exports(er, written, vertices, failed, sizeof failed);
            const auto f = [&](u32 reg) { return std::bit_cast<float>(file[reg]); };
            if (probe_all) {
                // Divided by w where the VTE says the position is homogeneous (VTX_XY_FMT clear).
                const bool divide = !(file[CTX::PA_CL_VTE_CNTL] & 0x100);
                u32 inside = 0, behind = 0, odd = 0;
                float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, z0 = 1e30f, z1 = -1e30f;
                std::vector<std::array<u32, 4>> seen;
                for (const auto &p : positions) {
                    if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]) || !std::isfinite(p[3])) {
                        ++odd;
                        continue;
                    }
                    const std::array<u32, 4> key{std::bit_cast<u32>(p[0]), std::bit_cast<u32>(p[1]), std::bit_cast<u32>(p[2]), std::bit_cast<u32>(p[3])};
                    if (std::find(seen.begin(), seen.end(), key) == seen.end()) seen.push_back(key);
                    if (divide && p[3] <= 0.0f) {
                        ++behind;
                        continue;
                    }
                    const float w = divide ? p[3] : 1.0f;
                    if (std::fabs(p[0]) <= w && std::fabs(p[1]) <= w && p[2] >= 0.0f && p[2] <= w) ++inside;
                    const float sx = p[0] / w * f(CTX::PA_CL_VPORT_XSCALE) + f(CTX::PA_CL_VPORT_XSCALE + 1);
                    const float sy = p[1] / w * f(CTX::PA_CL_VPORT_XSCALE + 2) + f(CTX::PA_CL_VPORT_XSCALE + 3);
                    x0 = std::min(x0, sx), x1 = std::max(x1, sx), y0 = std::min(y0, sy), y1 = std::max(y1, sy);
                    z0 = std::min(z0, p[2] / w), z1 = std::max(z1, p[2] / w);
                }
                std::fprintf(stderr, "[xenos probe all] frame %llu draw %llu vs %016llx ps %016llx prim %u indices %u vte %08x colormask %08x depthcontrol %08x "
                             "surface %08x color0 %08x depth %08x blend0 %08x mode %08x program %08x su %08x: %s %zu sampled, "
                             "%u inside, %u behind, %u not finite, %zu distinct; screen x %g..%g y %g..%g; z %g..%g (of 0..1; its viewport's %g + %g), clip %08x; "
                             "indices at %08x size %08x hash %016llx, positions' hash %016llx%s\n",
                             static_cast<unsigned long long>(frame_now),
                             static_cast<unsigned long long>(draws_done.load(std::memory_order_relaxed)), static_cast<unsigned long long>(loaded[0]->hash),
                             static_cast<unsigned long long>(loaded[1] ? loaded[1]->hash : 0),
                             initiator & 0x3f, initiator >> 16, file[CTX::PA_CL_VTE_CNTL], file[CTX::RB_COLOR_MASK], file[CTX::RB_DEPTHCONTROL],
                             file[CTX::RB_SURFACE_INFO], file[CTX::color_info(0)], file[CTX::RB_DEPTH_INFO], file[CTX::RB_BLENDCONTROL0], file[CTX::RB_MODECONTROL],
                             file[CTX::SQ_PROGRAM_CNTL], file[CTX::PA_SU_SC_MODE_CNTL],
                             ok ? "ran," : failed, positions.size(), inside, behind, odd, seen.size(), x0, x1, y0, y1, z0, z1,
                             f(CTX::PA_CL_VPORT_XSCALE + 5), f(CTX::PA_CL_VPORT_XSCALE + 4), file[0x2204], dma_base, dma_size,
                             static_cast<unsigned long long>([&]() -> u64 {
                                 const u64 bytes = (initiator >> 16) * (((initiator >> 11) & 1) ? 4ull : 2ull), at = dma_base & ~1u;
                                 return ((initiator >> 6) & 3) == 0 && at + bytes <= port.ram_size ? XXH3_64bits(port.ram + at, bytes) : 0;
                             }()),
                             static_cast<unsigned long long>(XXH3_64bits(positions.data(), positions.size() * sizeof positions[0])),
                             loaded[1] && loaded[1]->parsed && loaded[1]->program.exports_depth ? "; the pixel shader exports depth" : "");
                // The pixel shader's textures: each fetch constant once (Xenia's field notes:
                // dword 0 signs 2-9, clamps 10-18; 1 format 0-5, address 12-31; 2 size; 3 exp_adjust
                // 13-18, filters mag 19-20, min 21-22, mip 23-24, aniso 25-27; 4 mip levels 2-9,
                // LOD bias 12-21; 5 dimension 9-10, packed mips 11, mip address 12-31).
                if (loaded[1] && loaded[1]->parsed) {
                    u32 done_slots = 0;
                    for (const auto &st : loaded[1]->program.steps) {
                        if (st.what != UCODE::step::kind::texture_fetch || (done_slots >> st.tfetch.slot & 1)) continue;
                        done_slots |= 1u << st.tfetch.slot;
                        const u32 *c = file.data() + 0x4800 + 6 * st.tfetch.slot;
                        const u32 dim = (c[5] >> 9) & 3;
                        const u32 w = dim == 0 ? (c[2] & 0xffffff) + 1 : (c[2] & 0x1fff) + 1, h = dim == 0 ? 1 : ((c[2] >> 13) & 0x1fff) + 1;
                        std::fprintf(stderr, "[xenos probe tex] draw %llu ps %016llx slot %u fetch-dim %u: format %u %ux%u dim %u tiled %u at %08x, "
                                     "signs %u%u%u%u exp %d, mag %u min %u mip %u aniso %u, levels %u-%u packed %u mips at %08x, "
                                     "bias %d, clamp %u/%u, swizzle %03x\n",
                                     static_cast<unsigned long long>(draws_done.load(std::memory_order_relaxed)),
                                     static_cast<unsigned long long>(loaded[1]->hash), st.tfetch.slot, st.tfetch.dimension, c[1] & 0x3f, w, h, dim,
                                     c[0] >> 31, c[1] & ~0xfffu, (c[0] >> 2) & 3, (c[0] >> 4) & 3, (c[0] >> 6) & 3, (c[0] >> 8) & 3,
                                     static_cast<int>(static_cast<i32>(c[3] << 13) >> 26), (c[3] >> 19) & 3, (c[3] >> 21) & 3, (c[3] >> 23) & 3,
                                     (c[3] >> 25) & 7, (c[4] >> 2) & 0xf, (c[4] >> 6) & 0xf, (c[5] >> 11) & 1, c[5] & ~0xfffu,
                                     static_cast<int>(static_cast<i32>(c[4] << 10) >> 22), (c[0] >> 10) & 7, (c[0] >> 13) & 7, (c[3] >> 1) & 0xfff);
                    }
                }
            } else {
            // Its vertex fetches' streams: each slot once, its address and size (the fetch constant's
            // dwords 0 and 1: address bits 2-31, words 2-25).
            std::string streams;
            if (loaded[0] && loaded[0]->parsed) {
                u64 done_slots = 0;
                for (const auto &st : loaded[0]->program.steps) {
                    if (st.what != UCODE::step::kind::vertex_fetch || (done_slots >> st.vfetch.slot & 1)) continue;
                    done_slots |= 1ull << st.vfetch.slot;
                    char part[64];
                    std::snprintf(part, sizeof part, " slot %u at %08x (%u words)", st.vfetch.slot, file[0x4800 + 2 * st.vfetch.slot] & ~3u,
                                  (file[0x4800 + 2 * st.vfetch.slot + 1] >> 2) & 0xffffff);
                    streams += part;
                }
            }
            std::fprintf(stderr, "[xenos probe] frame %llu vs %016llx, %u indices: %s; viewport x %g %g y %g %g z %g %g, vte %08x; streams%s\n",
                         static_cast<unsigned long long>(frame_now), static_cast<unsigned long long>(probe_hash), initiator >> 16, ok ? "ran" : failed, f(CTX::PA_CL_VPORT_XSCALE),
                         f(CTX::PA_CL_VPORT_XSCALE + 1), f(CTX::PA_CL_VPORT_XSCALE + 2), f(CTX::PA_CL_VPORT_XSCALE + 3),
                         f(CTX::PA_CL_VPORT_XSCALE + 4), f(CTX::PA_CL_VPORT_XSCALE + 5), file[CTX::PA_CL_VTE_CNTL], streams.c_str());
            // XBOX360_VS_PROBE_CONSTANTS=n: its first n vertex shader constants too.
            static const long probe_constants = test_env("XBOX360_VS_PROBE_CONSTANTS") ? std::atol(test_env("XBOX360_VS_PROBE_CONSTANTS")) : 0;
            for (long k = 0; k < std::min<long>(probe_constants, 256); ++k)
                std::fprintf(stderr, "[xenos probe]   c%ld %g %g %g %g\n", k, std::bit_cast<float>(file[0x4000 + 4 * k]), std::bit_cast<float>(file[0x4000 + 4 * k + 1]),
                             std::bit_cast<float>(file[0x4000 + 4 * k + 2]), std::bit_cast<float>(file[0x4000 + 4 * k + 3]));
            for (const auto &p : positions) {
                const float w = p[3] != 0.0f ? p[3] : 1.0f;
                std::fprintf(stderr, "[xenos probe]   position %g %g %g %g: screen %g %g depth %g\n", p[0], p[1], p[2], p[3],
                             p[0] / w * f(CTX::PA_CL_VPORT_XSCALE) + f(CTX::PA_CL_VPORT_XSCALE + 1),
                             p[1] / w * f(CTX::PA_CL_VPORT_XSCALE + 2) + f(CTX::PA_CL_VPORT_XSCALE + 3),
                             p[2] / w * f(CTX::PA_CL_VPORT_XSCALE + 4) + f(CTX::PA_CL_VPORT_XSCALE + 5));
            }
            for (const auto &q : interps) std::fprintf(stderr, "[xenos probe]   interpolator 0: %g %g %g %g\n", q[0], q[1], q[2], q[3]);
            }
        }
    }
    render_command &c = commands.next_place(); // pushed at the end where it is recorded; captured into again where not
    bool recorded = false;
    const u64 t0 = CAPTURE_TIMES ? emu_rdtsc() : 0;
    // The draw that stops the machine: its shaders' words, the boolean constants and the texture
    // fetch constants its shaders read, to read what it asked for.
    const auto stopping = [&] {
        for (u32 n = 0; n < 2; ++n) {
            const auto &s = loaded[n];
            if (!s) continue;
            std::fprintf(stderr, "[xenos draw] the stopping draw's %s shader (%zu words, %zu steps, %zu guards):", n ? "pixel" : "vertex",
                         s->words.size(), s->program.steps.size(), s->program.guards.size());
            for (size_t i = 0; i < s->words.size(); ++i) std::fprintf(stderr, "%s%08x", i % 12 ? " " : "\n[xenos draw]   ", s->words[i]);
            std::fprintf(stderr, "\n");
            for (const auto &st : s->program.steps) {
                if (st.what != UCODE::step::kind::texture_fetch) continue;
                const u32 *k = &file[render_command::FETCH_BASE + 6 * st.tfetch.slot];
                std::fprintf(stderr, "[xenos draw]   %s texture fetch slot %u (dimension %u): %08x %08x %08x %08x %08x %08x\n", n ? "pixel" : "vertex",
                             st.tfetch.slot, st.tfetch.dimension, k[0], k[1], k[2], k[3], k[4], k[5]);
            }
        }
        const auto f = [&](u32 index) { return file[index]; };
        std::fprintf(stderr, "[xenos draw]   mode %08x surface %08x colour %08x %08x %08x %08x depth %08x mask %08x depthcontrol %08x blend %08x %08x %08x %08x copy %08x %08x\n",
                     f(CTX::RB_MODECONTROL), f(CTX::RB_SURFACE_INFO), f(CTX::color_info(0)), f(CTX::color_info(1)), f(CTX::color_info(2)),
                     f(CTX::color_info(3)), f(CTX::RB_DEPTH_INFO), f(CTX::RB_COLOR_MASK), f(CTX::RB_DEPTHCONTROL), f(CTX::blend_control(0)),
                     f(CTX::blend_control(1)), f(CTX::blend_control(2)), f(CTX::blend_control(3)), f(CTX::RB_COPY_CONTROL), f(CTX::RB_COPY_DEST_INFO));
        std::fprintf(stderr, "[xenos draw]   booleans");
        for (u32 i = 0; i < UCODE::BOOL_COUNT; ++i) std::fprintf(stderr, " %08x", file[UCODE::BOOL_BASE + i]);
        std::fprintf(stderr, "\n");
        return false;
    };
    // Pending resolves whose bytes the renderer has put in RAM since: pending no more.
    if (!pending.empty() && renderer.retired_serial) {
        const u64 retired = renderer.retired_serial(renderer.context);
        // (One kept on the GPU stays: its bytes are not in RAM.) Walked only where one has retired: every draw had
        // walked the whole list, 6.5% of the command processor's thread in Red Dead's town.
        if (pending.least_unkept_serial() <= retired)
            pending.erase_if([&](const pending_surface &p) { return p.serial && p.serial <= retired && !p.kept; });
        retired_seen = std::max(retired_seen, retired);
        constants_landed(retired);
    }
    if (keep_over_budget) {
        // Kept past their budget: all into RAM, the copies let go.
        keep_over_budget = false;
        if (!release_kept(0, ~0u, why, why_size, 3)) return stopping();
    }
    // (A resolve captured below is kept where these hold and it is a copy into the renderer's memory: c.keep.)
    resolves_will_be_kept(keep_resolves && !keep_paused && async_resolves.load(std::memory_order_relaxed) && port.keep_pages != nullptr);
    texture_census_now.store(census_on(frame.load(std::memory_order_relaxed)), std::memory_order_relaxed);
    c.strip_wanted = 0;
    if (!capture(file.data(), port.ram, port.ram_size, loaded[0], loaded[1], initiator, dma_base, dma_size, c, recorded, why,
                 why_size, &pending, &textures))
        return stopping();
    if (c.strip_wanted && strips_wanted.size() < 1024) strips_wanted.insert(c.strip_wanted - 1);
    if constexpr (CAPTURE_TIMES) {
        capture_ticks.fetch_add(emu_rdtsc() - t0, std::memory_order_relaxed);
        u64 bytes = 0;
        for (const auto &m : c.memory) bytes += m.bytes.size();
        capture_bytes.fetch_add(bytes, std::memory_order_relaxed);
        for (u32 k = 0; k < 8; ++k) capture_part_ticks[k].fetch_add(c.capture_parts[k], std::memory_order_relaxed);
    }
    if (c.needs_settle) {
        // It reads a pending resolve's bytes: once they are in RAM, recorded again.
        if (!jsm::g_ram_write_log.active()) textures.forget_reads(); // what the resolves wrote is in RAM now (noted where logged)
        textures.take_back(); // this capture's copies are not sent
        if (keep_resolves) {
            // Kept resolves stay pending: the ones it reaches into RAM (with any not kept waited
            // for), and recorded again against the rest; a few rounds, then all of them.
            for (u32 round = 0; c.needs_settle; ++round) {
                const u32 b = round < 8 ? c.needs_settle_begin : 0, e = round < 8 ? c.needs_settle_end : ~0u;
                // XBOX360_KEPT_CENSUS=1: each kind of read that released kept resolves, at its 1st,
                // 100th and 10,000th time.
                static const bool census = test_env("XBOX360_KEPT_CENSUS") != nullptr;
                if (census) {
                    static std::map<std::string, u64> seen;
                    // Kinds by the reason's words before its details (the first's details printed).
                    const std::string why_text(c.needs_settle_why);
                    const std::string why_kind = why_text.substr(0, why_text.find(" ("));
                    const u64 n = ++seen[why_kind];
                    if (n == 1 || n == 100 || n == 10000)
                        std::fprintf(stderr, "[xenos kept] %llu: %s (%08x-%08x)\n", static_cast<unsigned long long>(n), n == 1 ? why_text.c_str() : why_kind.c_str(), b, e);
                    // Each draw's read of a vertex buffer there (the first 400): the CPU wrote that buffer before the
                    // resolve was recorded (a later write of its would have put the resolve into RAM first).
                    static u32 buffers = 0;
                    if (why_text.starts_with("a vertex buffer") && ++buffers <= 400) {
                        std::fprintf(stderr, "[xenos kept] frame %llu: a vertex buffer %08x-%08x, its draw after the resolves over it:",
                                     static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), b, e);
                        for (const auto &p : pending)
                            if (p.begin < e && p.end > b)
                                std::fprintf(stderr, " %08x-%08x (frame %llu, serial %llu%s)", p.begin, p.end, static_cast<unsigned long long>(p.frame),
                                             static_cast<unsigned long long>(p.serial), p.kept ? ", kept" : "");
                        std::fprintf(stderr, "\n");
                    }
                }
                if (!release_kept(b & ~0xfffu, e > ~0xfffu ? ~0u : (e + 0xfff) & ~0xfffu, why, why_size, 1)) return false;
                bool unkept = false;
                for (const auto &p : pending) unkept |= !p.kept && (round >= 8 || (p.begin < e && p.end > b));
                // (A texture made by memory exports: theirs kept on the GPU from now on.)
                if (unkept && std::string_view(c.needs_settle_why).starts_with("a texture"))
                    for (const auto &p : pending)
                        if (p.exported && p.begin < e && p.end > b && std::ranges::find(exports_sampled, p.exporter, &sampled_export::hash) == exports_sampled.end())
                            exports_sampled.push_back({p.exporter});
                if (unkept && !settle_pending(c.needs_settle_why, why, why_size)) return false;
                if (!jsm::g_ram_write_log.active()) textures.forget_reads();
                if (!capture(file.data(), port.ram, port.ram_size, loaded[0], loaded[1], initiator, dma_base, dma_size, c, recorded,
                             why, why_size, round < 8 ? &pending : nullptr, &textures))
                    return stopping();
                if (c.needs_settle) textures.take_back();
                if (round >= 8) break;
            }
        } else {
            if (!settle_pending(c.needs_settle_why, why, why_size)) return false;
            if (!capture(file.data(), port.ram, port.ram_size, loaded[0], loaded[1], initiator, dma_base, dma_size, c, recorded,
                         why, why_size, nullptr, &textures))
                return stopping();
        }
    }
    // XBOX360_DUMP_VS=hash,hash,... (with XBOX360_TARGET_DUMP=folder for the files, from frame
    // XBOX360_DUMP_FROM on): the targets the first draw with each of those vertex shaders sees
    // (the draw trace's "vs"), read back before it draws, as d<800000+k>.
    if (recorded && c.what == render_command::kind::draw && c.vs) {
        static std::vector<u64> dump_vs = [] {
            std::vector<u64> v;
            for (const char *e = test_env("XBOX360_DUMP_VS"); e && *e;) {
                v.push_back(std::strtoull(e, nullptr, 16));
                e = std::strchr(e, ',');
                if (e) ++e;
            }
            return v;
        }();
        static const u64 dump_from = test_env("XBOX360_DUMP_FROM") ? std::strtoull(test_env("XBOX360_DUMP_FROM"), nullptr, 0) : 0;
        static u32 dumped_vs = 0;
        if (!dump_vs.empty() && frame.load(std::memory_order_relaxed) >= dump_from)
            if (const auto hit = std::find(dump_vs.begin(), dump_vs.end(), c.vs->hash); hit != dump_vs.end()) {
                dump_vs.erase(hit);
                c.dump = 800000 + ++dumped_vs;
                std::fprintf(stderr, "[xenos cp] frame %llu: the draw with vs %016llx dumped as d%u\n",
                             static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), static_cast<unsigned long long>(c.vs->hash), c.dump - 1);
            }
    }
    // Inside an occlusion query (zpd_open): a draw counted, up to ZPD_DRAWS since the query's write.
    // A draw that tests and writes nothing is not recorded: its samples (all pass) are not counted.
    if (renderer.counts_samples && !(recorded && c.what == render_command::kind::resolve) && ((file[CTX::RB_MODECONTROL] & 7) == 4 || (file[CTX::RB_MODECONTROL] & 7) == 5)) {
        if (recorded && zpd_open && zpd_draws < ZPD_DRAWS) {
            c.count = true;
            ++zpd_draws;
            // XBOX360_ZPD_DUMP=frame[,n] (with XBOX360_TARGET_DUMP=folder for the files): the depth
            // and stencil the first n counted draws from that frame on test against (1 if n is not
            // given), as the renderer's d<900000+k> files.
            static long zpd_dumps = [] {
                const char *e = test_env("XBOX360_ZPD_DUMP");
                const char *comma = e ? std::strchr(e, ',') : nullptr;
                return e ? (comma ? std::atol(comma + 1) : 1L) : 0L;
            }();
            static const u64 zpd_dump_from = test_env("XBOX360_ZPD_DUMP") ? std::strtoull(test_env("XBOX360_ZPD_DUMP"), nullptr, 0) : 0;
            static u32 zpd_dumped = 0;
            if (zpd_dumps > 0 && frame.load(std::memory_order_relaxed) >= zpd_dump_from && c.what == render_command::kind::draw) {
                --zpd_dumps;
                c.dump = 900000 + ++zpd_dumped;
                std::fprintf(stderr, "[xenos zpd] frame %llu: counted draw dumped as d%u\n", static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                             c.dump - 1);
            }
        } else {
            if (zpd_open && !recorded)
                report_unmodelled("xenos CP", "a draw that tests and writes nothing inside an occlusion query: not drawn, its samples not counted (the query ends visible)");
            if (zpd_open && recorded) zpd_open = false; // past ZPD_DRAWS: the query ends visible
            zpd_missed = true;
        }
    }
    if (recorded && c.what == render_command::kind::resolve) {
        if (c.copy && !c.memory.empty()) last_resolve = {c.memory[0].address, c.dest_extent};
        resolves_done.fetch_add(1, std::memory_order_relaxed);
        if ((c.reg(CTX::RB_COPY_DEST_BASE) & 0x1ffff000u) == front_address.load(std::memory_order_relaxed))
            front_resolves.fetch_add(1, std::memory_order_relaxed);
    } else if (recorded) {
        draws_done.fetch_add(1, std::memory_order_relaxed);
    }
    const bool trace_now = tracing.load(std::memory_order_relaxed);
    if (draw_trace && trace_now && (!recorded || c.what == render_command::kind::draw)) {
        const u32 *f = file.data();
        auto r = [&](u32 index) { return f[index]; };
        const u32 offset = r(CTX::PA_SC_WINDOW_OFFSET), tl = r(CTX::PA_SC_WINDOW_SCISSOR_TL), br = r(CTX::PA_SC_WINDOW_SCISSOR_BR);
        std::fprintf(stderr,
                     "[xenos draw] %s: initiator %08x mode %08x depthcontrol %08x colormask %08x surface %08x color %08x depth "
                     "%08x, window offset (%d,%d) scissor (%u,%u)-(%u,%u) screen scissor %08x %08x, vte %08x vport y %g %g, "
                     "bins mask %016llx select %016llx, depth clear %08x, blend %08x colorcontrol %08x\n",
                     recorded ? "drawn" : "no effect", initiator, r(CTX::RB_MODECONTROL), r(CTX::RB_DEPTHCONTROL),
                     r(CTX::RB_COLOR_MASK), r(CTX::RB_SURFACE_INFO), r(CTX::RB_COLOR_INFO), r(CTX::RB_DEPTH_INFO),
                     static_cast<i32>(offset << 17) >> 17, static_cast<i32>(offset << 1) >> 17, tl & 0x7fff, (tl >> 16) & 0x7fff,
                     br & 0x7fff, (br >> 16) & 0x7fff, r(0x200e), r(0x200f), r(CTX::PA_CL_VTE_CNTL),
                     std::bit_cast<float>(r(CTX::PA_CL_VPORT_XSCALE + 2)), std::bit_cast<float>(r(CTX::PA_CL_VPORT_XSCALE + 3)),
                     static_cast<unsigned long long>(bin_mask), static_cast<unsigned long long>(bin_select), r(CTX::RB_DEPTH_CLEAR),
                     r(CTX::RB_BLENDCONTROL0), r(CTX::RB_COLORCONTROL));
        if (recorded) {
            // Its size, shaders, the viewport's x and z, clipping and culling, and its textures.
            std::fprintf(stderr,
                         "[xenos draw]   %u indices, primitive %u%s, vs %016llx ps %016llx, vport x %g %g z %g %g, clip %08x mode %08x",
                         initiator >> 16, initiator & 0x3f, c.indices >= 0 ? " indexed" : "",
                         static_cast<unsigned long long>(c.vs->hash), static_cast<unsigned long long>(c.ps->hash),
                         std::bit_cast<float>(r(CTX::PA_CL_VPORT_XSCALE)), std::bit_cast<float>(r(CTX::PA_CL_VPORT_XSCALE + 1)),
                         std::bit_cast<float>(r(CTX::PA_CL_VPORT_XSCALE + 4)), std::bit_cast<float>(r(CTX::PA_CL_VPORT_XSCALE + 5)),
                         r(CTX::PA_CL_CLIP_CNTL), r(CTX::PA_SU_SC_MODE_CNTL));
            // Every texture it samples: copied now, or already kept by the renderer ("kept");
            // the fetch constant's swizzle (dword 3 bits 1-12, three bits a component), and a
            // copy's byte range (least-greatest).
            for (u32 slot = 0; slot < c.textures.size(); ++slot) {
                if (c.texture_links[slot]) std::fprintf(stderr, "; t%u the picture of the resolve at %08x", slot, c.texture_links[slot] - 1);
                if (c.textures[slot] < 0 && !c.texture_keys[slot]) continue;
                const u32 *t = &c.fetch[6 * slot];
                const u32 dim = (t[5] >> 9) & 3, sw = (t[3] >> 1) & 0xfff;
                std::fprintf(stderr, "; t%u format %u dim %u %ux%u at %08x pitch %u%s signs %02x swizzle %o%o%o%o", slot, t[1] & 0x3f, dim,
                             dim == 2 ? (t[2] & 0x7ff) + 1 : (t[2] & 0x1fff) + 1,
                             dim == 2 ? ((t[2] >> 11) & 0x7ff) + 1 : ((t[2] >> 13) & 0x1fff) + 1, t[1] & ~0xfffu,
                             ((t[0] >> 22) & 0x1ff) * 32, (t[0] >> 31) ? " tiled" : "", (t[0] >> 2) & 0xff, sw & 7, (sw >> 3) & 7,
                             (sw >> 6) & 7, (sw >> 9) & 7);
                if (c.textures[slot] < 0) {
                    // Kept: an 8-bit linear texture's bytes read from RAM as they are now.
                    std::fprintf(stderr, " kept");
                    const u32 height = dim == 2 ? ((t[2] >> 11) & 0x7ff) + 1 : ((t[2] >> 13) & 0x1fff) + 1;
                    const u32 bytes = ((t[0] >> 22) & 0x1ff) * 32 * height;
                    if ((t[1] & 0x3f) == 2 && !(t[0] >> 31) && bytes <= (1u << 22)) {
                        // Its picture's bytes only (the rows' first `width`), not the pitch's padding.
                        const u32 width = dim == 2 ? (t[2] & 0x7ff) + 1 : (t[2] & 0x1fff) + 1, pitch = ((t[0] >> 22) & 0x1ff) * 32;
                        u8 lo = 255, hi = 0;
                        u64 sum = 0, zeros = 0;
                        char ignored[8];
                        for (u32 y = 0; y < height; ++y)
                            for (u32 x = 0; x < width; x += 4) {
                                u32 v = 0;
                                if (!ram_read((t[1] & ~0xfffu) + y * pitch + x, v, ignored, sizeof ignored)) break;
                                for (u32 k = 0; k < 4; ++k) {
                                    const u8 b = static_cast<u8>(v >> (8 * k));
                                    lo = std::min(lo, b), hi = std::max(hi, b), sum += b, zeros += b == 0;
                                }
                            }
                        std::fprintf(stderr, " picture %u-%u mean %.1f zeros %llu of %u", lo, hi, double(sum) / (width * height), static_cast<unsigned long long>(zeros),
                                     width * height);
                    }
                    continue;
                }
                const auto &bytes = c.memory[static_cast<size_t>(c.textures[slot])].bytes;
                u8 lo = 255, hi = 0;
                for (u8 b : bytes) lo = std::min(lo, b), hi = std::max(hi, b);
                std::fprintf(stderr, " bytes %zu %u-%u", bytes.size(), lo, hi);
            }
            std::fprintf(stderr, "\n");
            // The vertex shader's fetches: slot, dword offset and stride, format (Xenia's
            // numbering), signed/integer/exponent, the fetch constant's endian and the register.
            std::fprintf(stderr, "[xenos draw]   vfetch");
            for (const auto &st : c.vs->program.steps) {
                if (st.what != UCODE::step::kind::vertex_fetch) continue;
                const auto &f = st.vfetch;
                const u32 *k = &c.fetch[2 * f.slot];
                std::fprintf(stderr, " [s%u +%u /%u f%u%s%s e%d end%u r%u]", f.slot, f.offset, f.stride, f.format, f.is_signed ? " s" : "",
                             f.integer ? " i" : "", f.exp_adjust, k[1] & 3, f.dst_reg);
            }
            std::fprintf(stderr, "\n");
        }
    }
    if (draw_trace && trace_now && recorded && c.what == render_command::kind::draw && (initiator >> 16) <= 8) {
        // A small draw's first vertex buffer, as big-endian floats.
        for (u32 slot = 0; slot < c.vertices.size(); ++slot) {
            if (c.vertices[slot] < 0) continue;
            const memory_copy &m = c.memory[static_cast<size_t>(c.vertices[slot])];
            std::fprintf(stderr, "[xenos draw]   vertex slot %u at %08x:", slot, m.address);
            for (size_t i = 0; i + 4 <= m.bytes.size() && i < 4 * 24; i += 4) {
                const u32 v = (u32(m.bytes[i]) << 24) | (u32(m.bytes[i + 1]) << 16) | (u32(m.bytes[i + 2]) << 8) | m.bytes[i + 3];
                std::fprintf(stderr, " %g", std::bit_cast<float>(v));
            }
            std::fprintf(stderr, "\n");
            break;
        }
    }
    if (!recorded) return true;
    const bool resolve = c.what == render_command::kind::resolve;
    const u64 census_frame = frame.load(std::memory_order_relaxed);
    const bool census_now = census_on(census_frame);
    if (census_at && census_now) {
        static u64 line_frame = 0;
        if (census_frame != line_frame && !census_tokens.empty()) {
            // Runs of a token as token*n.
            std::string line;
            for (size_t i = 0; i < census_tokens.size();) {
                size_t j = i;
                while (j < census_tokens.size() && census_tokens[j] == census_tokens[i]) ++j;
                line += " " + census_tokens[i] + (j - i > 1 ? "*" + std::to_string(j - i) : "");
                i = j;
            }
            std::fprintf(stderr, "[xenos resolve census] frame %llu:%s\n", static_cast<unsigned long long>(line_frame), line.c_str());
            census_tokens.clear();
        }
        line_frame = census_frame;
        if (resolve && census_at == ~0u && c.copy) {
            census_dests.insert(c.reg(CTX::RB_COPY_DEST_BASE));
            char token[64];
            std::snprintf(token, sizeof token, "R%x(%ux%u)", c.reg(CTX::RB_COPY_DEST_BASE) >> 12, c.rect_w, c.rect_h);
            census_tokens.emplace_back(token);
        } else if (resolve && c.reg(CTX::RB_COPY_DEST_BASE) == census_at)
            census_tokens.emplace_back(c.rect_w == 640 && c.rect_h == 360 ? (c.clear_color ? "Qc" : "Q") : "F" + std::to_string(c.rect_w));
    }
    if (resolve && census_now && !census_at) {
        const u32 offset = c.reg(CTX::PA_SC_WINDOW_OFFSET), info = c.reg(CTX::RB_COPY_DEST_INFO);
        std::fprintf(stderr,
                     "[xenos resolve census] frame %llu: rect (%u,%u) %ux%u window (%d,%d) dest %08x pitch %08x format %u number %u endian %u "
                     "bias %d copy %d clear %d%d; surface %08x color %08x (format %u) depth %08x control %08x\n",
                     static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), c.rect_x, c.rect_y, c.rect_w, c.rect_h,
                     static_cast<i32>(offset << 17) >> 17, static_cast<i32>(offset << 1) >> 17, c.reg(CTX::RB_COPY_DEST_BASE),
                     c.reg(CTX::RB_COPY_DEST_PITCH), (info >> 7) & 0x3f, (info >> 13) & 7, info & 7, static_cast<i32>(info << 10) >> 26,
                     c.copy, c.clear_color, c.clear_depth, c.reg(CTX::RB_SURFACE_INFO), c.reg(CTX::color_info(c.resolve_source())),
                     (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf, c.reg(CTX::RB_DEPTH_INFO), c.reg(CTX::RB_COPY_CONTROL));
    }
    if (resolve_trace && trace_now) {
        if (resolve) {
            const u32 offset = c.reg(CTX::PA_SC_WINDOW_OFFSET);
            std::fprintf(stderr, "[xenos resolve] %.3f ms ", trace_ms());
            std::fprintf(stderr,
                         "[xenos resolve] control %08x rect (%u,%u) %ux%u, window offset (%d,%d), dest %08x pitch %08x, copy %d clear %d%d; "
                         "draws %u, skipped by bins %u, bins select %016llx; surface %08x color %08x depth %08x dest info %08x clear colour %08x\n",
                         c.reg(CTX::RB_COPY_CONTROL), c.rect_x, c.rect_y, c.rect_w, c.rect_h, static_cast<i32>(offset << 17) >> 17, static_cast<i32>(offset << 1) >> 17,
                         c.reg(CTX::RB_COPY_DEST_BASE), c.reg(CTX::RB_COPY_DEST_PITCH), c.copy, c.clear_color, c.clear_depth, draws_since,
                         skipped_since, static_cast<unsigned long long>(bin_select), c.reg(CTX::RB_SURFACE_INFO), c.reg(CTX::RB_COLOR_INFO),
                         c.reg(CTX::RB_DEPTH_INFO), c.reg(CTX::RB_COPY_DEST_INFO), c.reg(CTX::RB_COLOR_CLEAR));
            draws_since = skipped_since = 0;
        } else {
            ++draws_since;
        }
    }
    c.traced = (resolve_trace || draw_trace) && trace_now;
    c.retired_seen = retired_seen;
    if (constants_coming && c.what == render_command::kind::draw) note_constant_reads(c);
    // Textures the index dropped ride with this command; a resolve may write what this run
    // hashed.
    if (!textures.dropped.empty()) c.rare_to_set().drop_textures = std::move(textures.dropped), textures.dropped.clear();
    if (!textures.buffers_dropped.empty()) c.rare_to_set().drop_buffers = std::move(textures.buffers_dropped), textures.buffers_dropped.clear();
    if (resolve && !jsm::g_ram_write_log.active()) textures.forget_reads();
    if (resolve && async_resolves.load(std::memory_order_relaxed)) {
        // Handed over, not waited for: its destination pending until it retires or the next wait.
        c.serial = ++resolve_serial;
        c.recorded_tick = store_check_tick();
        c.keep = keep_resolves && !keep_paused && c.gpu_memory && c.copy && !c.memory.empty();
        pending_surface p;
        strip_place strip;
        p.serial = c.serial;
        p.frame = frame.load(std::memory_order_relaxed);
        p.gpu = c.gpu_memory;
        p.kept = c.keep;
        const bool chained = c.chain;
        if (c.copy && !c.memory.empty()) {
            p.begin = c.memory[0].address;
            p.end = p.begin + c.dest_extent;
            p.pitch = c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff;
            p.height = (c.reg(CTX::RB_COPY_DEST_PITCH) >> 16) & 0x3fff;
            p.rect_x = c.rect_x;
            p.rect_y = c.rect_y;
            p.rect_w = c.rect_w;
            p.rect_h = c.rect_h;
            p.endian = c.reg(CTX::RB_COPY_DEST_INFO) & 7;
            p.picture = c.keep_picture;
            p.is_float = !c.depth_resolve() && ((c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf) == 0xe;
            p.depth = !c.depth_resolve() ? 0 : ((c.reg(CTX::RB_DEPTH_INFO) >> 16) & 1) ? 2 : 1;
            p.swap = (c.reg(CTX::RB_COPY_DEST_INFO) >> 24) & 1;
            const u32 from = c.depth_resolve() ? 0 : (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf;
            p.source = static_cast<u8>(from == 1 ? 0 : from);
            // XBOX360_STRIP_PICTURES=0 (a test's): each resolve a surface of its own.
            static const bool strips = !(test_env("XBOX360_STRIP_PICTURES") && test_env("XBOX360_STRIP_PICTURES")[0] == '0');
            if (strips && !(c.reg(CTX::RB_COPY_DEST_INFO) & 8)) strip = place_strip(pending.all(), p);
            c.strip_of = strip.of, c.strip_x = strip.x, c.strip_y = strip.y;
            // (A count of entries, not of releases: one colour table's 32 slices pass it at once.)
            static const bool early = !(test_env("XBOX360_EARLY_ENCODE") && test_env("XBOX360_EARLY_ENCODE")[0] == '0');
            if (early && c.keep && p.end > p.begin && p.end - p.begin <= 0x40000)
                for (u32 g = p.begin >> 16; g <= (p.end - 1) >> 16 && g < taken_back.size(); ++g) c.encode_now |= taken_back[g] >= 8;
            encoded_early += c.encode_now;
            {
                // (XBOX360_AVERAGED_FROM_PICTURE=1, the renderer's test: those bytes from the picture too.)
                static const bool from_picture = test_env("XBOX360_AVERAGED_FROM_PICTURE") && test_env("XBOX360_AVERAGED_FROM_PICTURE")[0] == '1';
                const u32 msaa = (c.reg(CTX::RB_SURFACE_INFO) >> 16) & 3, select = (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7;
                p.unlike = p.picture && !c.depth_resolve() && msaa && (select == 6 || (msaa == 1 && select == 4)) && !(c.keep && !c.encode_now) && !from_picture;
            }
            // XBOX360_STRIP_OWN=1: each strip a picture of its own too, as before 2026-12-27. 2 (a test's): every other resolve.
            static const char strips_own = test_env("XBOX360_STRIP_OWN") ? test_env("XBOX360_STRIP_OWN")[0] : '0';
            c.strip_only = strip.of && strips_own != '1' && !strips_wanted.contains(p.begin) && !(strips_own == '2' && (resolve_serial & 1));
            if (c.strip_only) p.picture = false, p.spared = true, ++strips_spared;
            if (c.recorded_tick && !c.keep && u64{p.end} <= port.ram_size) c.rare_to_set().ram_then.assign(port.ram + p.begin, port.ram + p.end);
        }
        // Up to 8 resolves a batch (XBOX360_RESOLVE_BATCH=n), handed over earlier where a
        // CPU-visible write, a wait or a full batch needs it (flush_batch's callers): each
        // batch is a submission, a fence and a retirement on the render worker, which one a
        // resolve saturated (CoD2's level: 1,700 a second). With the worker's deeper queue,
        // ~43 frames a second there from ~33 (2026-12-07; holding resolves measured slower
        // before the device thread, with the 4-deep queue).
        static const u32 per_batch = [] {
            const char *n = test_env("XBOX360_RESOLVE_BATCH");
            return n ? std::max<u32>(1, static_cast<u32>(std::strtoul(n, nullptr, 10))) : 8u;
        }();
        // Kept: its pages taken from the CPU first, then its destination's bytes read again: a CPU's store to a page it
        // shares with the resolve, made since the capture read them, is in the copy the pages come back from.
        if (p.kept && p.end > p.begin && port.keep_pages) {
            if (pending.size() > 48 && !(resolve_serial & 15) && !tidy_pending(c, why, why_size)) return false;
            std::vector<u32> taken;
            port.keep_pages(port.context, p.begin, static_cast<u32>(std::min<u64>(p.end, 0xffffffffu)), p.serial, &taken);
            // Pages the CPU had taken back from the copy this one is carried on from: RAM's bytes go over the copy's.
            p.mixed = !taken.empty();
            for (const u32 page : taken) {
                auto &b = c.rare_to_set().taken_pages.emplace_back();
                b.address = page << 12;
                std::memcpy(b.bytes.data(), port.ram + b.address, b.bytes.size());
            }
            if (auto &then = c.memory[0]; then.address == p.begin && !then.bytes.empty() && u64{then.address} + then.bytes.size() <= port.ram_size) {
                if (std::memcmp(then.bytes.data(), port.ram + then.address, then.bytes.size())) {
                    std::memcpy(then.bytes.data(), port.ram + then.address, then.bytes.size());
                    captures_renewed.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        commands.push_next();
        batch_resolves = true;
        if (++resolves_held >= per_batch || batch_full()) flush_batch(5);
        jobs_unsettled = true;
        if (p.end > p.begin) {
            // Its region: a new one, or, carried on (chain), the one every pending resolve it
            // overlaps is in now (theirs joined, as the renderer joins its copies).
            p.region = ++region_count;
            if (chained) {
                std::vector<u32> joined;
                for (const auto &q : pending)
                    if (q.gpu && q.begin <= p.end && q.end >= p.begin) joined.push_back(q.region); // touching too (capture's chain)
                pending.change([&](std::vector<pending_surface> &list) {
                    for (auto &q : list)
                        if (std::find(joined.begin(), joined.end(), q.region) != joined.end()) q.region = p.region;
                });
            }
            // One entry a destination where carried on: the resolve into one pending already stands
            // for both until it retires. Else its own entry (a whole surface over a pending one not
            // GPU-kept). The copy holds more than one resolve, but a texture links to the picture
            // only where it is exactly the newest resolve's rectangle (its size, pitch and origin:
            // the same texels), and the renderer makes each resolve's picture in command order, so
            // the newest's picture stands for such a read (XBOX360_CHAIN_PICTURES=0: none, as before:
            // Tomb Raider's bloom chain, resolving into the same few destinations again and again,
            // decoded each read from the GPU copy, ~1,100 a second in its storm).
            static const bool chain_pictures = [] {
                const char *v = test_env("XBOX360_CHAIN_PICTURES");
                return !v || v[0] != '0';
            }();
            // Its picture's rectangles: those of the newest resolve into this address its picture goes on from (the same
            // surface, byte order, format and swap) and its own. Every other pending resolve over its range stands for
            // its picture no more (its bytes written over).
            pending.change([&](std::vector<pending_surface> &list) { note_rects(list, p, strip); });
            const auto same = std::find_if(pending.begin(), pending.end(), [&](const pending_surface &q) { return q.begin == p.begin && !q.hollow; });
            if (same == pending.end() || !chained) pending.push_back(p);
            else {
                p.end = std::max(p.end, same->end);
                if (!chain_pictures) p.picture = false;
                pending.change([&](std::vector<pending_surface> &list) { list[static_cast<size_t>(same - pending.begin())] = p; });
            }
            if (keep_resolves && !keep_over_budget) {
                u64 kept = 0;
                for (const auto &q : pending)
                    if (q.kept && !q.hollow) kept += q.end - q.begin;
                keep_over_budget = kept > keep_budget;
            }
            if (p.kept && swap_resolved && swap_resolved(swap_machine, p.begin, static_cast<u32>(std::min<u64>(p.end, 0xffffffffu)), p.serial)) {
                flush_batch(5);
                swap_compose(swap_machine);
            }
        }
        return true;
    }
    // Waited for: nothing reads its destination before it is in RAM (no GPU copy of it kept; a depth resolve's
    // picture, which the conversion into that copy writes, with it).
    c.gpu_memory = c.chain = false;
    if (resolve && c.depth_resolve()) c.keep_picture = false;
    commands.push_next();
    if (resolve) return hand_over(true, why, why_size);
    return !batch_full() || hand_over(false, why, why_size);
}
