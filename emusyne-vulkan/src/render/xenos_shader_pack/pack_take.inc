template<typename There>
bool xenos_renderer::pack_wait(std::unique_lock<std::mutex> &held, u32 ms, const There &there) {
    const auto until = clock_type::now() + std::chrono::milliseconds(ms);
    while (!there()) {
        held.unlock();
        look_further();
        held.lock();
        const auto now = clock_type::now();
        if (pack->changed.wait_until(held, std::min(until, now + std::chrono::milliseconds(4)), there)) return true;
        if (now >= until) return false;
    }
    return true;
}

VkPipeline xenos_renderer::pack_take(u64 key, bool async, bool &not_ready, bool interp, u32 wait_ms, bool wait_pending) {
    not_ready = false;
    if (!pack) return VK_NULL_HANDLE;
    shader_pack &p = *pack;
    std::unique_lock held(p.lock);
    if (p.pending.count(key)) {
        if (!async) {
            p.pending.erase(key);
            return VK_NULL_HANDLE; // not begun: the draw builds it
        }
        // Not begun: to the front of its thread's queue, on the faster cores, the draw not waiting
        // (an interpreter's state: waited for wait_ms at most).
        p.forward(key, interp);
        if (!(interp || wait_pending) ||
            !pack_wait(held, wait_ms, [&] { return !p.pending.count(key) && !p.building.count(key); })) {
            not_ready = true;
            return VK_NULL_HANDLE;
        }
    } else if (p.building.count(key)) {
        const auto start = clock_type::now();
        // Async: a moment's wait (one nearly done), then the draw goes without it.
        if (async) {
            const bool came = !wait_ms ? false : pack_wait(held, wait_ms, [&] { return !p.building.count(key); });
            if (wait_ms && !interp) ++job_now.moments, job_now.moments_without += !came, job_now.moment_ns += nanoseconds(clock_type::now() - start);
            if (!came) {
                not_ready = true;
                return VK_NULL_HANDLE;
            }
        }
        // Said every 5 s the draw waits (a compile thread stuck would stop the machine: once, a GUI run's
        // first after a build stood still ~11 minutes at a level load, not seen again).
        for (u32 seconds = 5; !pack_wait(held, 5000, [&] { return !p.building.count(key); }); seconds += 5)
            std::fprintf(stderr, "[xenos] a draw has waited %u s for pipeline %016llx, which a compile thread is building (%zu building, %zu queued)\n",
                         seconds, static_cast<unsigned long long>(key), p.building.size(), p.pending.size());
        ++pack_waits;
        const u64 waited = nanoseconds(clock_type::now() - start);
        pack_wait_ns += waited;
        if (!async) ++job_now.waited, job_now.waited_ns += waited;
        if (waited >= 5'000'000 && stall_lines < 2000) {
            ++stall_lines;
            char stamp[16];
            wall_stamp(stamp);
            std::fprintf(stderr, "[xenos] %s a draw waited %.1f ms for pipeline %016llx, a compile thread building it\n", stamp, waited / 1e6,
                         static_cast<unsigned long long>(key));
        }
    }
    const auto found = p.built.find(key);
    if (found == p.built.end()) return VK_NULL_HANDLE;
    const VkPipeline made = found->second;
    p.built.erase(found);
    ++pack_hits;
    return made;
}

void xenos_renderer::pack_note(const recipe &r, const X::shader &vs, const X::shader &ps) {
    if (!pack) return;
    shader_pack &p = *pack;
    const std::lock_guard held(p.lock);
    if (!p.known.insert(r.key()).second) return;
    if (open_states) note_targets(r, outputs_of(ps));
    else if (is_long(ps) || general_first) note_long_state(r, outputs_of(ps));
    p.recipes.push_back(r);
    for (const X::shader *s : {&vs, &ps})
        if (p.shaders.emplace(s->hash, shader_pack::packed_shader{s->pixel, s->words}).second) p.shader_order.push_back(s->hash);
    if (!p.dirty) p.grew = clock_type::now();
    p.dirty = true;
}

// A memory export's shader, in the pack with no recipe that names it: its pipeline needs nothing else (open_pack builds it).
void xenos_renderer::pack_note_export(const X::shader &vs) {
    if (!pack) return;
    shader_pack &p = *pack;
    const std::lock_guard held(p.lock);
    if (!p.shaders.emplace(vs.hash, shader_pack::packed_shader{vs.pixel, vs.words}).second) return;
    p.shader_order.push_back(vs.hash);
    if (!p.dirty) p.grew = clock_type::now();
    p.dirty = true;
}
