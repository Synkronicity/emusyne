bool xenos_renderer::interp_program(const X::shader &s, u32 &first, u32 &count, u32 &weight, const u32 *loops) {
    auto [found, added] = interp_programs.try_emplace(s.hash);
    interp_entry &e = found->second;
    if (added) {
        std::vector<u32> words;
        std::string why;
        const auto start = std::chrono::steady_clock::now();
        xenos_interpreter::shape shape;
        const bool encoded = xenos_interpreter::encode(s.program, words, shape, why);
        ++interp_encodes;
        interp_encode_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        if (!encoded) {
            ++interp_refused;
            report_unmodelled("xenos renderer", ("the shader interpreter cannot run a shader: " + why).c_str());
        } else if ((interp_used + words.size() / xenos_interpreter::STEP_WORDS) * xenos_interpreter::STEP_WORDS * 4 > INTERP_STEP_BYTES) {
            ++interp_refused;
            report_unmodelled("xenos renderer", "the shader interpreter's steps buffer is full: further new shaders' draws left out while built");
        } else {
            // Appended: the steps already there may be in use by batches in flight.
            const u32 steps = static_cast<u32>(words.size() / xenos_interpreter::STEP_WORDS);
            // XBOX360_INTERP_STEPS=file (tests'): every program's steps appended there, a head of five words before each.
            static const char *to = test_env("XBOX360_INTERP_STEPS");
            if (to)
                if (FILE *f = std::fopen(to, "ab")) {
                    const u32 head[5] = {steps, static_cast<u32>(s.hash), shape.first + std::max(shape.registers, 1u) + (s.program.pixel ? 0u : 100u),
                                         s.program.pixel ? shape.first : shape.exports | 1u << 20, shape.fits == xenos_interpreter::ANY};
                    std::fwrite(head, 4, 5, f), std::fwrite(words.data(), 4, words.size(), f), std::fclose(f);
                }
            std::memcpy(static_cast<u32 *>(interp_steps.mapped) + static_cast<size_t>(interp_used) * xenos_interpreter::STEP_WORDS, words.data(),
                        words.size() * 4);
            vmaFlushAllocation(vk->allocator, interp_steps.allocation, static_cast<VkDeviceSize>(interp_used) * xenos_interpreter::STEP_WORDS * 4,
                               words.size() * 4);
            e = {interp_used, steps, xenos_interpreter::weight(s.program), true, std::ranges::any_of(s.program.steps, [](const auto &st) {
                     return st.what == X::UCODE::step::kind::loop_start && st.loop != X::UCODE::DO_WHILE;
                 }), shape};
            interp_used += steps;
        }
    }
    first = e.first;
    count = e.count;
    weight = loops && e.counted_loops ? xenos_interpreter::weight(s.program, loops) : e.weight;
    return e.ok;
}

std::array<u32, 2> xenos_renderer::interp_sizes(const X::render_command &c) {
    // XBOX360_INTERP_SIZES=0 (tests'): the size that runs every program alone.
    static const bool sizes = !(test_env("XBOX360_INTERP_SIZES") && test_env("XBOX360_INTERP_SIZES")[0] == '0');
    u32 first, count, weight;
    if (!sizes || !c.vs || !c.ps || !interp_program(*c.vs, first, count, weight) || !interp_program(*c.ps, first, count, weight)) return {};
    return {interp_programs[c.vs->hash].shape.fits, interp_programs[c.ps->hash].shape.fits};
}

bool xenos_renderer::pixels_idle(const recipe &r, const X::render_command &c) {
    u32 written = 0;
    for (u32 i = 0; i < 4; ++i)
        if (r.color[i]) written |= r.mask >> (4 * i) & 0xf;
    return !written && early_possible(r.depth_export, r.mode, c.ps->kills) && !(c.reg(CTX::RB_COLORCONTROL) & 8);
}

u64 xenos_renderer::interp_estimate(const X::render_command &c, bool pixels) {
    u32 first, count, vertex, pixel;
    if (!c.vs || !c.ps || !interp_program(*c.vs, first, count, vertex) || !interp_program(*c.ps, first, count, pixel)) return 0;
    const auto sizes = interp_sizes(c);
    const u32 tl = c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), br = c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR), depth_control = c.reg(CTX::RB_DEPTHCONTROL);
    const u64 across = std::min<u64>((br & 0x7fff) > (tl & 0x7fff) ? (br & 0x7fff) - (tl & 0x7fff) : 0, c.reg(CTX::RB_SURFACE_INFO) & 0x3fff);
    const u64 down = ((br >> 16) & 0x7fff) > ((tl >> 16) & 0x7fff) ? ((br >> 16) & 0x7fff) - ((tl >> 16) & 0x7fff) : 0;
    const u32 vertices = c.initiator >> 16;
    const bool fills = (c.initiator & 0x3f) == 8 || vertices <= (!(depth_control & 2) ? INTERP_PASS_VERTICES : !(depth_control & 4) ? INTERP_VOLUME_VERTICES : INTERP_OBJECT_VERTICES);
    return ((pixels ? std::min<u64>(across * down, 2621440) * pixel * INTERP_SHARE[1][sizes[1]] / (fills ? 1 : 64) : 0) +
            u64{vertices} * vertex * INTERP_SHARE[0][sizes[0]]) / 32;
}

VkPipeline xenos_renderer::interp_pipeline(const X::render_command &c, bool &kills, std::string &error, const formats *in_pass,
                                           bool *not_ready, bool rounds) {
    u32 interpolators, param_gen;
    draw_inputs(c, interpolators, param_gen);
    const recipe whole = recipe_of(c, interpolators, param_gen, in_pass, rounds);
    // The shaders and their inputs are the push constants' and the steps': the state alone.
    kills = !(whole.depth_export & 2);
    interp_state = whole;
    if (not_ready) *not_ready = false;
    recipe r = interp_recipe(whole, interp_sizes(c));
    if (not_ready && pack && (r.interpolators || r.param_gen)) {
        // Of the draw's own sizes where the compile threads have it built, asked of them where not: the one that runs every program,
        // built ahead for nearly every state, draws until then.
        const u64 fitting = r.key();
        interp_state_sizes = {r.interpolators, r.param_gen};
        if (const auto found = interp_pipelines.find(fitting); found != interp_pipelines.end()) return found->second;
        bool waiting = false;
        if (const VkPipeline made = pack_take(fitting, true, waiting, true, 0)) return interp_pipelines[fitting] = made;
        if (!waiting) interp_queue(r, true);
        r = interp_recipe(whole);
    }
    interp_state_sizes = {r.interpolators, r.param_gen};
    const u64 key = r.key();
    if (const auto found = interp_pipelines.find(key); found != interp_pipelines.end()) return found->second;
    if (not_ready && pack) {
        // The compile threads': built (pre-built at the pack's opening, or a batch's lookahead), else
        // queued first and the draw left out this time, as before the interpreter.
        // A few ms waited where Metal has compiled the state before (~1 ms); a first compile (~110 ms)
        // not. Built ahead: one missed is waited for a second, once. Waited for till it was built, one took 9.3 s (four
        // 32:32 float targets, the machine running), and Red Dead Redemption took its GPU for hung and stopped.
        const u32 wait_ms = leaving_out ? 0 : !INTERP_BUILT_AHEAD ? 4 : interp_waited.insert(key).second ? 1000 : 0;
        bool waiting = false;
        const auto from = std::chrono::steady_clock::now();
        VkPipeline made = pack_take(key, true, waiting, true, wait_ms);
        if (!made && !waiting && interp_queue(r, true)) made = pack_take(key, true, waiting, true, wait_ms);
        if (wait_ms) ++job_now.states, job_now.state_ns += ns_since(from);
        if (made) return interp_pipelines[key] = made;
        *not_ready = true;
        ++interp_left_out;
        return VK_NULL_HANDLE;
    }
    const auto start = std::chrono::steady_clock::now();
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
    const VkRenderPass pass = pass_for(color, r.msaa);
    if (!pass) {
        error = "xenos renderer: a render pass could not be made";
        return VK_NULL_HANDLE;
    }
    const VkPipeline p = make_interp(r, pass, unblended_of(r), interp_cache ? interp_cache : pipeline_cache);
    if (!p) {
        error = "xenos renderer: the shader interpreter's pipeline could not be made";
        return VK_NULL_HANDLE;
    }
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    ++interp_builds;
    interp_build_ns += ns;
    ++job_now.states, job_now.state_ns += ns;
    if (interp_lines < 200) {
        ++interp_lines;
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr,
                     "[xenos] %s the shader interpreter's pipeline for a new state: %.1f ms (%llu built; prim %x mode %x mask %x depth %x "
                     "msaa %u restart %u wire %u depth export %u; colour %u %u %u %u; blend %08x %08x %08x %08x)\n",
                     stamp, ns / 1e6, static_cast<unsigned long long>(interp_builds), r.prim, r.mode, r.mask, r.depth, r.msaa, r.restart,
                     r.wire, r.depth_export, r.color[0], r.color[1], r.color[2], r.color[3], r.blend[0], r.blend[1], r.blend[2], r.blend[3]);
    }
    return interp_pipelines[key] = p;
}
