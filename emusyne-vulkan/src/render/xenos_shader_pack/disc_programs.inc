void xenos_renderer::console_programs(std::vector<X::found_program> &&found) {
    if (!takes_console_programs() || found.empty()) return;
    for (const u32 msaa : {0u, 2u}) {
        recipe into{};
        into.msaa = msaa, into.color[0] = color_format(0);
        if (target_sets[1].size() < SETS_AHEAD) target_sets[1].push_back({into.msaa, 0, into.color, 0});
        if (const std::lock_guard guard(early.lock); targets_met.insert(into.key()).second) targets_new.push_back(into);
    }
    programs_found(std::move(found), false, 0);
    build_open_ahead();
}

void xenos_renderer::programs_on_disc(std::vector<X::found_program> &&found, bool last, bool flash) {
    if (!takes_disc_programs()) return disc_read(0, 0, true);
    disc_found += found.size();
    if (!flash) disc_programs.fetch_add(found.size(), std::memory_order_relaxed);
    // (A pixel program's pipeline needs a vertex program: AMD's Windows driver keeps each program's code by itself, so any does.)
    if (general_first && !open_states && !open_layouts) // (with open layouts each is a form, from programs_found: warm_ahead)
        for (const X::found_program &p : found)
            if (const u64 hash = X::shader_hash(false, p.words); !p.pixel)
                if (const auto vs = X::parse_shader(false, p.words); vs->parsed && !vs->program.memory_export) {
                    {
                        const std::lock_guard held(pack->lock);
                        pack->ahead_shaders.try_emplace(hash, shader_pack::packed_shader{false, p.words});
                    }
                    const std::lock_guard guard(early.lock);
                    early.beside.push_back(hash);
                }
    if (!found.empty()) programs_found(std::move(found), false, 0, true);
    build_ahead();
    if (!last) return;
    const u64 size = disc_size.load(std::memory_order_relaxed);
    // (All of it before the machine started: so marked once its programs are compiled, and not read at the next start.)
    if (const std::lock_guard held(pack->lock); !machine_draws) pack->disc_read_bytes = size;
    disc_read(size, size, true);
}

bool xenos_renderer::disc_was_read(u64 bytes) const { return pack && bytes && pack->disc_marked == bytes; }

void xenos_renderer::wait_disc() {
    if (!pack) return;
    shader_pack &p = *pack;
    const auto start = clock_type::now();
    std::unique_lock held(p.lock);
    p.hurry = true;
    p.changed.notify_all();
    while (!p.stopping && (disc_reading.load(std::memory_order_acquire) || !p.pending.empty() || !p.building.empty())) p.changed.wait_for(held, std::chrono::milliseconds(100));
    p.hurry = false;
    p.changed.notify_all();
    const double waited = std::chrono::duration<double>(clock_type::now() - start).count();
    if (!disc_found && p.disc_marked)
        std::fprintf(stderr, "[xenos] the game's disc was read at an earlier start (%llu programs compiled then): the pack built %.1f s after the wait began, before the machine starts\n",
                     static_cast<unsigned long long>(p.disc_programs_before), waited);
    else
        std::fprintf(stderr, "[xenos] the game's disc read and what it holds built %.1f s after the wait began, before the machine starts: %llu programs on it, %llu compiled\n",
                     waited, static_cast<unsigned long long>(disc_found), static_cast<unsigned long long>(p.warmed + p.found_built));
}
