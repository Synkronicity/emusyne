void xenos_renderer::programs_found(std::vector<X::found_program> &&found, bool pass_done, u64 pass_ns, bool disc) {
    const auto now = std::chrono::steady_clock::now();
    const std::lock_guard guard(early.lock);
    if (pass_done) ++early.passes, early.busy_ns += pass_ns, early.most_ns = std::max(early.most_ns, pass_ns);
    for (const X::found_program &p : found)
        if (const u64 hash = X::shader_hash(p.pixel, p.words); early.known.emplace(hash, now).second) {
            early.pixel += p.pixel;
            static const bool dumps = test_env("XBOX360_FOUND_DUMP") != nullptr;
            if (dumps) early.found_words.emplace_back(p.pixel, p.words);
            if (p.pixel && early.asked.contains(hash))
                if (const auto m = std::ranges::find(early.misses, hash, &early_programs::missed_program::hash); m != early.misses.end())
                    m->found_after = std::chrono::duration<float>(now - m->at).count();
            if (!p.pixel) {
                if (auto vs = X::parse_shader(false, p.words); vs->parsed && vs->program.memory_export) {
                    early.exports.push_back(std::move(vs));
                    early.fresh.store(true, std::memory_order_release);
                } else if (open_layouts && vs->parsed && vs->layout.hash && early.forms_known.insert(vs->layout.hash).second) {
                    if (vs->layout.coarse) early.coarse[vs->layout.coarse].emplace_back(vs->layout.hash, vs->words);
                    early.forms_new.push_back(std::move(vs));
                    early.fresh.store(true, std::memory_order_release);
                }
                continue;
            }
            // (Three words an instruction, about: only those that may be long are parsed.)
            // With open_states every program's, and with general_first.
            const bool every = open_states || general_first;
            if (!general_mode() || (!every && p.words.size() < 2 * GENERAL_STEPS)) continue;
            const auto ps = X::parse_shader(true, p.words);
            if (!ps->parsed || (!every && !is_long(*ps))) continue;
            early.to_build.push_back({ps, std::min(16u, ((p.program_control >> 8) & 0x3f) + 1),
                                      (p.program_control >> 18) & 1 ? (p.context_misc >> 8) & 0xff : xenos_shader_generator::NO_PARAM_GEN,
                                      outputs_of(*ps), early.passes + 1, disc});
            if (open_states) early.all[early.to_build.back().outputs].push_back(early.to_build.back());
            early.fresh.store(true, std::memory_order_release);
            // (XBOX360_PIPELINE_TIMES=1)
            static const bool each = test_env("XBOX360_PIPELINE_TIMES") != nullptr;
            if (each) {
                char stamp[16];
                wall_stamp(stamp);
                std::fprintf(stderr, "[xenos found] %s ps %016llx, %zu steps, writes %x\n", stamp, static_cast<unsigned long long>(hash), ps->program.steps.size(), ps->program.colors);
            }
        }
}

void xenos_renderer::program_asked(const X::shader &s) {
    const std::lock_guard guard(early.lock);
    if (!early.asked.insert(s.hash).second) return;
    ++(s.pixel ? early.asked_pixel : early.asked_vertex);
    if (open_layouts && !s.pixel) {
        const bool known = s.layout.hash && early.forms_known.contains(s.layout.hash);
        if (s.layout.hash) ++early.forms_asked, early.forms_asked_known += known;
        if (!known || !s.layout.bound) early.forms_missed.push_back({s.hash, s.layout.hash, s.layout.bound ? nullptr : s.layout.why_not ? s.layout.why_not : "not parsed"});
    }
    const auto k = early.known.find(s.hash);
    if (k == early.known.end()) {
        if (s.pixel) {
            early.missed.store(true, std::memory_order_relaxed);
            early.misses.push_back({s.hash, static_cast<u32>(s.program.steps.size()), std::chrono::steady_clock::now()});
            static const bool explain = test_env("XBOX360_SCAN_MISSES") != nullptr;
            if (explain) early.to_explain.push_back({s.hash, s.words});
        }
        return;
    }
    if (!s.pixel) ++early.known_vertex;
    else early.ahead_s.push_back(std::chrono::duration<float>(std::chrono::steady_clock::now() - k->second).count());
}

// XBOX360_FOUND_DUMP=file (a test's; a game's code: under /tmp only): the programs found in memory, as notes/x360-interp-bench's
// vsmatch.py reads them (pixel or not, the words' count, the hash's halves; the words).
void xenos_renderer::dump_found() {
    const char *to = test_env("XBOX360_FOUND_DUMP");
    FILE *out = to ? std::fopen(to, "wb") : nullptr;
    if (!out) return;
    for (const auto &[pixel, words] : early.found_words) {
        const u64 hash = X::shader_hash(pixel, words);
        const u32 head[4] = {pixel ? 1u : 0u, static_cast<u32>(words.size()), static_cast<u32>(hash), static_cast<u32>(hash >> 32)};
        std::fwrite(head, 4, 4, out);
        std::fwrite(words.data(), 4, words.size(), out);
    }
    std::fclose(out);
}

void xenos_renderer::print_early() {
    const std::lock_guard guard(early.lock);
    if (!early.passes && early.forms_fitted) // (a replay: no pass over memory, the programs its draws bring alone)
        std::fprintf(stderr, "[xenos] %llu bound vertex programs took the module of one known with interpolators taken out\n", static_cast<unsigned long long>(early.forms_fitted));
    if (!early.passes) return;
    auto &a = early.ahead_s;
    std::ranges::sort(a);
    const auto at = [&](double q) { return a.empty() ? 0.f : a[static_cast<size_t>(q * static_cast<double>(a.size() - 1))]; };
    std::fprintf(stderr, "[xenos] programs found in the game's memory: %zu (%llu pixel) in %llu passes of %.0f ms each, %.0f at most; of %llu pixel programs "
                         "new to a draw here %zu were known, %.1f s before it at the median, %.1f at the 10th in a hundred; of %llu vertex programs %llu\n",
                 early.known.size(), static_cast<unsigned long long>(early.pixel), static_cast<unsigned long long>(early.passes),
                 static_cast<double>(early.busy_ns) / 1e6 / static_cast<double>(early.passes), static_cast<double>(early.most_ns) / 1e6,
                 static_cast<unsigned long long>(early.asked_pixel), a.size(), at(.5), at(.1), static_cast<unsigned long long>(early.asked_vertex),
                 static_cast<unsigned long long>(early.known_vertex));
    if (open_layouts)
        std::fprintf(stderr, "[xenos] vertex programs but for their layout: %zu found, %llu halves built ahead; of %llu new to a draw here %llu were known, %llu more as one known "
                             "with interpolators taken out\n", early.forms_known.size(), static_cast<unsigned long long>(early.forms_queued),
                     static_cast<unsigned long long>(early.forms_asked), static_cast<unsigned long long>(early.forms_asked_known), static_cast<unsigned long long>(early.forms_fitted));
    dump_found();
    for (const auto &m : early.forms_missed)
        std::fprintf(stderr, "[xenos] vertex program %016llx not built ahead: %s\n", static_cast<unsigned long long>(m.hash),
                     m.why ? m.why : early.forms_known.contains(m.form) ? "found after its draw" : "not found");
    if (early.looks)
        std::fprintf(stderr, "[xenos] %llu looks between the passes at the places they come at (%llu pages of 64 KB at the end), %.1f ms each, %.1f at most: %llu programs first seen there\n",
                     static_cast<unsigned long long>(early.looks), static_cast<unsigned long long>(early.looks_pages),
                     static_cast<double>(early.looks_ns) / 1e6 / static_cast<double>(early.looks), static_cast<double>(early.looks_most) / 1e6,
                     static_cast<unsigned long long>(early.looks_found));
    if (!early.misses.empty()) {
        std::string names;
        size_t later = 0;
        for (const auto &m : early.misses) {
            char one[64];
            std::snprintf(one, sizeof one, m.found_after < 0 ? " %016llx (%u steps)" : " %016llx (%u, +%.1f s)", static_cast<unsigned long long>(m.hash), m.steps, m.found_after);
            names += one, later += m.found_after >= 0;
        }
        std::fprintf(stderr, "[xenos] the %zu pixel programs a draw had before they were found, %zu of them found afterwards:%s\n", early.misses.size(), later, names.c_str());
    }
    if (early.queued && open_states)
        std::fprintf(stderr, "[xenos] found programs' open halves queued before a draw asked for them: %llu, for the %zu likeliest target sets of their number of outputs "
                             "(%llu for the likeliest, %llu for others of other samples, %llu of other formats alone; %zu not yet queued)\n",
                     static_cast<unsigned long long>(early.queued), SETS_AHEAD, static_cast<unsigned long long>(early.queued_in[0]),
                     static_cast<unsigned long long>(early.queued_in[1]), static_cast<unsigned long long>(early.queued_in[2]), open_wishes.size());
    else if (early.queued)
        std::fprintf(stderr, "[xenos] long programs built before a draw asked for them: %llu asked for, %zu waiting for a state to be drawn in, %llu taken by a draw as they were\n",
                     static_cast<unsigned long long>(early.queued), early.to_build.size(), static_cast<unsigned long long>(early.taken));
}
