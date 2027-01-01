// A draw's long wait for its halves, stamped to set beside a hitch: what was known of its pixel program, and into what it draws.
void xenos_renderer::say_waited(const X::render_command &c, const recipe &r, u64 ns, const char *const (&were)[2], bool came) {
    if (ns < 20'000'000 || stall_lines >= 2000) return;
    ++stall_lines;
    char stamp[16], known[48] = "not found in memory";
    wall_stamp(stamp);
    if (!r.ps) std::snprintf(known, sizeof known, "no pixel stage");
    else if (const std::lock_guard guard(early.lock); early.known.contains(r.ps))
        std::snprintf(known, sizeof known, "found %.1f s before", std::chrono::duration<double>(std::chrono::steady_clock::now() - early.known.at(r.ps)).count());
    std::fprintf(stderr, "[xenos] %s a draw waited %.1f ms for its halves%s: pixel shader %016llx (%zu steps; %s; its half %s), vertex shader %016llx (%zu steps; "
                         "%s), %u vertices; colour formats %u %u %u %u, MSAA %u, coverage %u\n",
                 stamp, static_cast<double>(ns) / 1e6, came ? "" : ", in vain", static_cast<unsigned long long>(c.ps->hash), c.ps->program.steps.size(), known, were[1],
                 static_cast<unsigned long long>(c.vs->hash), c.vs->program.steps.size(), were[0], c.initiator >> 16, r.color[0], r.color[1], r.color[2], r.color[3],
                 r.msaa, r.mode >> 3);
}

VkPipeline xenos_renderer::linked_waited(const X::render_command &c, u32 interpolators, u32 param_gen, const formats *in_pass,
                                          bool rounds, u64 most_ns) {
    if (!pack || !fast_linking) return VK_NULL_HANDLE;
    shader_pack &p = *pack;
    const recipe own = recipe_of(c, interpolators, param_gen, in_pass, rounds), r = open_states ? open_of(own) : own;
    const u64 halves[2] = {part_key(r, VERTEX_HALF), part_key(r, PIXEL_HALF)};
    const auto from = std::chrono::steady_clock::now();
    const char *were[2] = {"there", "there"};
    {
        std::unique_lock held(p.lock);
        for (u32 i = 0; i < 2; ++i) {
            const auto half = p.halves.find(halves[i]);
            were[i] = p.building.count(halves[i]) ? "being built" : p.pending.count(halves[i]) ? "queued" : half == p.halves.end() ? "never asked for" : half->second ? "there" : "failed";
        }
        const auto through = [&] {
            for (const u64 k : halves)
                if (p.pending.count(k) || p.building.count(k)) return false;
            return true;
        };
        p.wanted.assign(std::begin(halves), std::end(halves));
        p.changed.notify_all();
        bool there = true;
        if (!most_ns)
            while (!through()) p.changed.wait_for(held, std::chrono::milliseconds(100));
        else there = p.changed.wait_until(held, from + std::chrono::nanoseconds(most_ns), through);
        p.wanted.clear();
        if (!there) {
            const u64 ns = nanoseconds(clock_type::now() - from);
            ++job_now.waited, job_now.waited_ns += ns;
            ++linked_late, linked_late_ns += ns;
            held.unlock();
            say_waited(c, r, ns, were, false);
            return VK_NULL_HANDLE;
        }
    }
    const VkPipeline got = linked_pipeline(r, r.key(), false);
    const u64 ns = nanoseconds(clock_type::now() - from);
    ++job_now.waited, job_now.waited_ns += ns;
    say_waited(c, r, ns, were, got != VK_NULL_HANDLE);
    if (got) ++linked_waits, linked_waits_ns += ns, ++link_draws;
    if (got && open_states) ++open_draws, open_given = true, mixed_given = false, open_state = own, stageless_draws += !r.ps, linked[own.key()] = {got, batch_builds, true, !r.ps};
    return got;
}
