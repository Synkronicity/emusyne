VkShaderModule xenos_renderer::shader_pack::module_for(const xenos_renderer &renderer, u64 hash, u32 interpolators,
                                                       u32 param_gen, u32 depth_export, const fetch_codes &fetches, u64 guards, bool *own) {
    const u64 key = module_key(hash, interpolators, param_gen, depth_export, fetches, guards);
    if (own) *own = false;
    packed_shader shader;
    {
        const std::lock_guard held(lock);
        if (const auto found = modules.find(key); found != modules.end()) return found->second;
        if (const auto it = shaders.find(hash); it != shaders.end()) shader = it->second;
        else if (const auto early = ahead_shaders.find(hash); early != ahead_shaders.end()) shader = early->second;
        else return VK_NULL_HANDLE;
    }
    // A parse of this thread's own, not load_shader's: what a host thread allocates must not be freed
    // in the VM, and the machine's cache drops its shaders there (xenos_draw.cpp). The game's own
    // loads parse each once again.
    const std::shared_ptr<X::shader> s = X::parse_shader(shader.pixel, std::move(shader.words));
    const bool laid = s->parsed && !s->pixel && s->hash != hash && s->layout.hash == hash; // (an open layout's: xenos_renderer::forms)
    if (!s->parsed || (s->hash != hash && !laid)) return VK_NULL_HANDLE;
    const auto &generator = !s->pixel                     ? (depth_export & VERTEX_RECTANGLES ? *renderer.rectangle_generator : *renderer.vertex_generator)
                            : depth_export & ROUNDS_DEPTH                    ? *renderer.rounded_pixel_generator
                            : s->program.exports_depth && (depth_export & 1) ? *renderer.depth_pixel_generator
                                                       : *renderer.pixel_generator;
    std::vector<u32> code = generator.module(s->program, interpolators, param_gen, !(depth_export & 2), s->hash, xenos_renderer::slot_codes(*s, fetches, depth_export).data(), constant_sizes(depth_export),
                                           depth_export & GUARDS_KNOWN ? &guards : nullptr, laid ? &s->layout : nullptr,
                                           s->pixel && (depth_export & xenos_renderer::INPUTS_KEPT));
    if (s->pixel && (depth_export & xenos_renderer::EARLY_TESTS) && !code.empty()) xenos_renderer::early_tests(code);
    // XBOX360_SPIRV_LOAD=folder (a test's): a shader there by its hash in place of the translator's.
    if (static const char *from = test_env("XBOX360_SPIRV_LOAD"); from) {
        char path[512];
        std::snprintf(path, sizeof path, "%s/%016llx.spv", from, static_cast<unsigned long long>(s->hash));
        std::vector<u8> bytes;
        if (read_file(path, bytes) && bytes.size() >= 20 && !(bytes.size() & 3)) code.resize(bytes.size() / 4), std::memcpy(code.data(), bytes.data(), bytes.size());
    }
    // XBOX360_SPIRV_DUMP=folder[,hash]: as the renderer's own (xenos_renderer::shader_module).
    if (static const char *dump = test_env("XBOX360_SPIRV_DUMP"); dump && !code.empty()) {
        const char *comma = std::strchr(dump, ',');
        const std::string folder(dump, comma ? static_cast<size_t>(comma - dump) : std::strlen(dump));
        if (!comma || std::strtoull(comma + 1, nullptr, 16) == s->hash) {
            char path[512];
            std::snprintf(path, sizeof path, "%s/%016llx.spv", folder.c_str(), static_cast<unsigned long long>(s->hash));
            if (FILE *f = std::fopen(path, "wb")) {
                std::fwrite(code.data(), 4, code.size(), f);
                std::fclose(f);
            }
        }
    }
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = code.size() * 4;
    mi.pCode = code.data();
    VkShaderModule m{};
    if (vkCreateShaderModule(renderer.device, &mi, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (own) return *own = true, m;
    const std::lock_guard held(lock);
    const auto [at, made] = modules.emplace(key, m);
    if (!made) vkDestroyShaderModule(renderer.device, m, nullptr); // another thread's first
    return at->second;
}

#if defined(__linux__)
// Whether a thread that took a nice value of 19 can come back to 0. That is a lowering of the value, which the nice limit
// (RLIMIT_NICE) has to allow: the soft limit is raised to what allows 0, where the hard one lets it (SteamOS's does; most
// systems' is 0, and there the threads stay as they are). XBOX360_PIPELINE_NICE=0: not tried.
static bool can_renice() {
    static const bool can = [] {
        if (const char *e = test_env("XBOX360_PIPELINE_NICE"); e && e[0] == '0') return false;
        rlimit limit{};
        if (getrlimit(RLIMIT_NICE, &limit)) return false;
        if (limit.rlim_cur < 20 && limit.rlim_max >= 20) {
            limit.rlim_cur = 20;
            if (setrlimit(RLIMIT_NICE, &limit)) return false;
        }
        return limit.rlim_cur >= 20;
    }();
    return can;
}
#endif

// A compile thread's rank for its next job.
static void rank_thread([[maybe_unused]] bool fast) {
#if defined(__APPLE__)
    // A lookahead's job, or an interpreter's state, on the faster cores where it can be: a draw is
    // about to wait for it.
    pthread_set_qos_class_self_np(fast ? QOS_CLASS_USER_INITIATED : QOS_CLASS_UTILITY, 0);
#elif defined(_WIN32)
    // Behind the emulation's threads, but where something waits for it.
    SetThreadPriority(GetCurrentThread(), fast ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__linux__)
    // The same: this thread's nice value (a thread's own on Linux), where it can be taken back.
    if (can_renice()) setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), fast ? 0 : 19);
#endif
}

void xenos_renderer::shader_pack::run(const xenos_renderer &renderer, size_t which, bool states_only) {
#if defined(__APPLE__)
    pthread_setname_np("xenos-pipelines");
    // Off the emulation's cores where it can be: the efficiency cores take these.
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
    {
        std::unique_lock held(lock);
        changed.wait(held, [&] { return stopping || !parts_left; });
    }
    for (;;) {
        // Those this job is the first with: known once it is through, whichever way out.
        struct first_with {
            shader_pack &p;
            std::vector<u64> keys;
            u64 code{}; // (code_of its recipe, a whole pipeline's)
            ~first_with() {
                if (keys.empty() && !code) return;
                const std::lock_guard held(p.lock);
                for (const u64 key : keys) p.compiling.erase(key), p.compiled.insert(key);
                if (code) p.compiled_for.insert(code);
                p.changed.notify_all();
            }
        } first{*this, {}};
        job j;
        [[maybe_unused]] bool fast = false;
        bool needed = false;
        {
            std::unique_lock held(lock);
            size_t from = which, at = 0;
            for (;;) {
                if (stopping) return;
                if (const due now = which == 0 && !hurry && !states_only ? save_due() : due::NOTHING; now != due::NOTHING) {
                    held.unlock();
                    rank_thread(false);
                    save(renderer.device, renderer.pipeline_cache, renderer.translator_stamp, now == due::CACHES);
                    held.lock();
                    continue;
                }
                if (!states_only && !to_ask.empty()) {
                    const u64 key = to_ask.front();
                    to_ask.pop_front();
                    auto &q = queues[owed];
                    const auto it = pending.count(key) ? std::find_if(q.begin(), q.end(), [&](const job &o) { return o.key == key; }) : q.end();
                    if (it == q.end()) continue;
                    job o = *it;
                    ++o.asks;
                    q.erase(it);
                    pending.erase(key);
                    building.insert(key);
                    held.unlock();
                    rank_thread(true);
                    const auto from_then = clock_type::now();
                    const VkShaderModule vs = module_for(renderer, o.r.vs, 0, xenos_shader_generator::NO_PARAM_GEN,
                                                         (o.r.prim == 8 ? VERTEX_RECTANGLES : 0) | (o.r.depth_export & GUARDS_KNOWN), {}, o.r.vs_guards),
                                         ps = vs ? module_for(renderer, o.r.ps, o.r.interpolators, o.r.param_gen, o.r.depth_export, o.r.fetches, o.r.ps_guards) : VK_NULL_HANDLE;
                    const VkPipeline had_it = ps ? renderer.make_pipeline(o.r, vs, ps, o.pass, o.unblended, cache_for(which), VK_NULL_HANDLE, true) : VK_NULL_HANDLE;
                    held.lock();
                    building.erase(key);
                    ++asked_driver;
                    ask_ns += nanoseconds(clock_type::now() - from_then);
                    if (had_it) {
                        built[key] = had_it;
                        ++had, had_wait_ns += nanoseconds(from_then - o.asked);
                        ++thread_builds;
                        builds.fetch_add(1, std::memory_order_release);
                        opened_one(o);
                        finished = clock_type::now();
                        // (XBOX360_PIPELINE_TIMES=1)
                        static const bool each_had = test_env("XBOX360_PIPELINE_TIMES") != nullptr;
                        if (each_had) {
                            char stamp[16];
                            wall_stamp(stamp);
                            const auto words = [&](u64 hash) { const auto found = shaders.find(hash); return found == shaders.end() ? size_t{0} : found->second.words.size(); };
                            std::fprintf(stderr, "[xenos pipeline] %s %.1f ms thread %zu had vs %016llx (%zu words) ps %016llx (%zu words); asked for %.0f ms before, weight 0, "
                                         "drawn in batch 0, %zu more wait\n", stamp, nanoseconds(finished - from_then) / 1e6, which, static_cast<unsigned long long>(o.r.vs),
                                         words(o.r.vs), static_cast<unsigned long long>(o.r.ps), words(o.r.ps), nanoseconds(from_then - o.asked) / 1e6, pending.size());
                        }
                    } else {
                        pending.insert(key);
                        queues[owed].push_back(o);
                    }
                    changed.notify_all();
                    continue;
                }
                if (states_only) {
                    if (next_state(from, at)) break;
                    changed.wait_for(held, std::chrono::seconds(5));
                    continue;
                }
                needed = false;
                drop_begun();
                // By rank (rank_of). MISSING: what a draw stands still for; the states the machine waits for before it starts; then
                // the one of most weight, or a lane's first.
                if (shared_cache && !wanted.empty() && take_wanted(from, at)) {
                    queues[from][at].ahead = true, queues[from][at].spare = false;
                    break;
                }
                if (kept_for_quick(which)) {
                    if (next_quick(from, at)) break;
                    changed.wait_for(held, std::chrono::seconds(5));
                    continue;
                }
                if (weighed && shared_cache && interp_waiting) {
                    const pick next = next_opening(from, at);
                    if (next == pick::TAKE) break;
                    if (next == pick::WAIT) {
                        changed.wait_for(held, std::chrono::seconds(5));
                        continue;
                    }
                }
                // (Those it leaves are of programs other threads compile now, some ms each once those are through: the next rank
                // meanwhile, where the threads stood waiting before.)
                if (weighed && shared_cache) {
                    if (next_weighed(which, from, at) == pick::TAKE) break;
                } else if (from = next_missing(which), at = 0; from < queues.size()) break;
                // SLOWER: every thread.
                if (next_slower(which, from, at)) {
                    needed = true;
                    break;
                }
                // OTHER.
                from = next_other(which), at = 0;
                if (shared_cache && from < queues.size() && queues[from].front().spare && !queues[from].front().likely)
                    for (size_t k = 0; k < queues.size(); ++k)
                        if (!queues[k].empty() && queues[k].front().likely) {
                            from = k;
                            break;
                        }
                if (from < queues.size() && queues[from].front().spare && !hurry && spare_full()) {
                    // A spare job, and enough threads are on those: another lane's job that is not one, where the lanes
                    // share their cache; else nothing for now (a job's end and a new job both wake this).
                    from = queues.size();
                    if (shared_cache)
                        for (size_t k = 0; k < queues.size() && from == queues.size(); ++k)
                            if (!queues[k].empty() && !queues[k].front().spare) from = k;
                }
                // (A lane's first that waits for its program, compiled by another thread now: not built twice.)
                if (from < queues.size() && rank_of(queues[from].front()) == rank::MISSING) from = queues.size();
                if (from < queues.size()) break;
                changed.wait_for(held, std::chrono::seconds(5));
            }
            j = queues[from][at];
            queues[from].erase(queues[from].begin() + static_cast<std::ptrdiff_t>(at));
            pending.erase(j.key);
            building.insert(j.key);
            found_left(j);
            {
                const size_t order = needed ? 1 : rank_of(j) == rank::MISSING ? 0 : 2;
                const u64 stood = nanoseconds(clock_type::now() - j.asked);
                ++taken[order], stood_ns[order] += stood, stood_most[order] = std::max(stood_most[order], stood);
                if (size_t f = 0, a = 0; order == 2 && report)
                    out_of_turn += (weighed && shared_cache ? next_weighed(which, f, a) == pick::TAKE : next_missing(which) < queues.size()) || next_slower(which, f, a);
            }
            fast = j.ahead || (j.interp && !j.spare) || (hurry && (!renderer.fast_linking || j.which != WHOLE || j.opening));
            if (needed) j.spare = false, ++needed_running;
            if (j.spare) ++spare_running;
            if (weighed)
                for (const u64 key : programs_of(j))
                    if (key && !compiled.contains(key) && compiling.insert(key).second) first.keys.push_back(key);
            if (!j.interp && j.which == WHOLE && (j.r.depth_export & xenos_renderer::INPUTS_KEPT)) first.code = code_of(j.r);
        }
        rank_thread(fast);
        const auto start = clock_type::now();
        auto moduled = start; // (its modules made: the translator's part of the time)
        VkPipeline p{};
        // XBOX360_PIPELINE_ONLY=vs hash (a test's): the others of the pack left out.
        static const u64 only = test_env("XBOX360_PIPELINE_ONLY") ? std::strtoull(test_env("XBOX360_PIPELINE_ONLY"), nullptr, 16) : 0;
        if (only && !j.interp && j.r.vs != only) {
            const std::lock_guard held(lock);
            building.erase(j.key);
            opened_one(j);
            if (j.spare) --spare_running;
            if (needed) --needed_running;
            changed.notify_all();
            continue;
        }
        if (j.which == EXPORT) {
            packed_shader shader;
            {
                const std::lock_guard held(lock);
                const auto packed = shaders.find(j.r.vs);
                shader = packed != shaders.end() ? packed->second : ahead_shaders.at(j.r.vs); // (build_exports_ahead)
            }
            std::string error; // (said where a batch asks for it: export_pipeline builds it again)
            if (const std::shared_ptr<X::shader> s = X::parse_shader(false, std::move(shader.words)); s->parsed && s->hash == j.r.vs)
                p = renderer.make_export(*s, cache_for(which), error);
            const auto end = clock_type::now();
            const std::lock_guard held(lock);
            building.erase(j.key);
            if (p) built[j.key] = p, ++exports_built, fresh(end - start);
            export_ns += nanoseconds(end - start);
            opened_one(j);
            if (j.spare) --spare_running;
            finished = end;
            changed.notify_all();
            continue;
        }
        if (j.which != WHOLE) {
            const bool vertex = j.which == VERTEX_HALF, shaded = vertex || renderer.draws_pixels(j.r, j.unblended);
            const VkShaderModule m = vertex && !j.r.vs ? renderer.interp_vertex_any(j.r) // (mixed_of)
                                     : vertex ? module_for(renderer, j.r.vs, 0, xenos_shader_generator::NO_PARAM_GEN,
                                                         (j.r.prim == 8 ? VERTEX_RECTANGLES : 0) | (j.r.depth_export & GUARDS_KNOWN), {}, j.r.vs_guards)
                                     : shaded ? module_for(renderer, j.r.ps, j.r.interpolators, j.r.param_gen, j.r.depth_export & ~OPEN_STATE, j.r.fetches, j.r.ps_guards)
                                              : VK_NULL_HANDLE;
            if (m || !shaded)
                p = renderer.make_part(j.r, j.which, m, j.pass, j.unblended, vertex && !j.r.vs && renderer.interp_cache ? renderer.interp_cache : cache_for(which));
            const auto end = clock_type::now();
            const std::lock_guard held(lock);
            building.erase(j.key);
            halves[j.key] = p;
            ++(p ? halves_built : halves_failed);
            if (p && j.opening && (j.found || j.form)) ++found_built;
            if (p) fresh(end - start);
            half_ns += nanoseconds(end - start);
            // (XBOX360_PIPELINE_TIMES=1)
            static const bool each_half = test_env("XBOX360_PIPELINE_TIMES") != nullptr;
            if (each_half) {
                char stamp[16];
                wall_stamp(stamp);
                std::fprintf(stderr, "[xenos half] %s %.1f ms thread %zu %s %016llx formats %u %u msaa %u, %s; queued %.0f ms before, %zu more wait, %zu found\n", stamp,
                             nanoseconds(end - start) / 1e6, which, vertex ? "vs" : "ps", static_cast<unsigned long long>(vertex ? j.r.vs : j.r.ps), j.r.color[0], j.r.color[1], j.r.msaa,
                             j.ahead ? "a draw's" : j.scan >> 63 ? "found, long" : j.found ? "found" : j.form ? "form" : "other", nanoseconds(start - j.asked) / 1e6, pending.size(), found_waiting);
            }
            opened_one(j);
            if (j.spare) --spare_running;
            if (needed) --needed_running;
            finished = end;
            changed.notify_all();
            continue;
        }
        if (j.interp) {
            // (Metal's own cache keeps what it compiled: none of ours there.)
            p = renderer.make_interp(j.r, j.pass, j.unblended, renderer.interp_cache ? renderer.interp_cache : cache_for(which));
        } else {
            bool own = false;
            const bool mixed = !j.r.vs && j.r.ps; // (general_mixed: the interpreter's vertex stage, in a pipeline of its layout)
            const VkShaderModule vs = mixed ? renderer.interp_vertex_any(j.r)
                                            : module_for(renderer, j.r.vs, 0, xenos_shader_generator::NO_PARAM_GEN, (j.r.prim == 8 ? VERTEX_RECTANGLES : 0) | (j.r.depth_export & GUARDS_KNOWN), {}, j.r.vs_guards),
                                 ps = vs ? module_for(renderer, j.r.ps, j.r.interpolators, j.r.param_gen, j.r.depth_export, j.r.fetches, j.r.ps_guards, j.warms ? &own : nullptr) : VK_NULL_HANDLE;
            moduled = clock_type::now();
            // (A warmed program where each thread's cache is saved, MoltenVK: in none. Metal keeps what it compiled in its own
            // cache; in ours the 17,000 of Rise of the Tomb Raider's disc were 795 MB, over the size the file is dropped at.)
            p = ps ? renderer.make_pipeline(j.r, vs, ps, j.pass, j.unblended, j.warms && (!shared_cache || warm_cached.fetch_add(1, std::memory_order_relaxed) >= WARM_CACHED_MOST) ? VK_NULL_HANDLE : cache_for(which), mixed ? renderer.interp_layout : VK_NULL_HANDLE)
                   : VK_NULL_HANDLE;
            if (own) vkDestroyShaderModule(renderer.device, ps, nullptr);
            // The driver has compiled the program: a draw's pipeline with it is some ms from now on, in a state with as many targets.
            if (j.warms) {
                if (p) vkDestroyPipeline(renderer.device, p, nullptr);
                const auto end = clock_type::now();
                const std::lock_guard held(lock);
                building.erase(j.key);
                ++warmed, warm_ns += nanoseconds(end - start), --warming;
                // (XBOX360_PIPELINE_TIMES=1)
                static const bool each_ahead = test_env("XBOX360_PIPELINE_TIMES") != nullptr;
                if (each_ahead) {
                    char stamp[16];
                    wall_stamp(stamp);
                    std::fprintf(stderr, "[xenos ahead] %s %.1f ms thread %zu ps %016llx vs %016llx, %u threads on such jobs, %zu more queued\n", stamp, nanoseconds(end - start) / 1e6, which,
                                 static_cast<unsigned long long>(j.r.ps), static_cast<unsigned long long>(j.r.vs), spare_running, warming);
                    std::fprintf(stderr, "[xenos made] %s warm ps %016llx module %016llx beside %016llx: %u interpolators, gen %u, flags %x, targets %x %x %x %x, msaa %u, mask %x, prim %u%s, mode %x, depth %x, blend %x\n", stamp,
                                 static_cast<unsigned long long>(j.r.ps),
                                 static_cast<unsigned long long>(module_key(j.r.ps, j.r.interpolators, j.r.param_gen, j.r.depth_export, j.r.fetches, j.r.ps_guards)),
                                 static_cast<unsigned long long>(module_key(j.r.vs, j.r.prim == 8, 0, j.r.depth_export & GUARDS_KNOWN, {}, j.r.vs_guards)), j.r.interpolators, j.r.param_gen,
                                 j.r.depth_export, j.r.color[0], j.r.color[1], j.r.color[2], j.r.color[3], j.r.msaa, j.r.mask, j.r.prim, j.stageless ? ", no pixel stage" : "", j.r.mode, j.r.depth, j.r.blend[0]);
                }
                if (j.spare) --spare_running;
                finished = end;
                changed.notify_all();
                continue;
            }
        }
        const auto end = clock_type::now();
        // XBOX360_PIPELINE_TIMES=1: each pipeline a compile thread built, how long it took and its shaders.
        static const bool each = test_env("XBOX360_PIPELINE_TIMES") != nullptr;
        if (each) {
            char stamp[16];
            wall_stamp(stamp);
            const std::lock_guard held(lock);
            const auto words = [&](u64 hash) { const auto found = shaders.find(hash); return found == shaders.end() ? size_t{0} : found->second.words.size(); };
            std::fprintf(stderr, "[xenos pipeline] %s %.1f ms thread %zu %s vs %016llx (%zu words) ps %016llx (%zu words); asked for %.0f ms before, weight %llu, drawn in batch %llu, "
                         "%zu more wait, modules %.1f ms\n", stamp, nanoseconds(end - start) / 1e6, which, j.interp ? "state" : j.ahead ? "ahead" : "found",
                         static_cast<unsigned long long>(j.r.vs), words(j.r.vs), static_cast<unsigned long long>(j.r.ps), words(j.r.ps),
                         nanoseconds(start - j.asked) / 1e6, static_cast<unsigned long long>(j.weight), static_cast<unsigned long long>(j.drawn), pending.size(), nanoseconds(moduled - start) / 1e6);
            if (!j.interp && j.which == WHOLE)
                std::fprintf(stderr, "[xenos made] %s %s ps %016llx module %016llx beside %016llx: %u interpolators, gen %u, flags %x, targets %x %x %x %x, msaa %u, mask %x, prim %u%s, mode %x, depth %x, blend %x\n", stamp,
                             j.ahead ? "ahead" : "found", static_cast<unsigned long long>(j.r.ps),
                             static_cast<unsigned long long>(module_key(j.r.ps, j.r.interpolators, j.r.param_gen, j.r.depth_export, j.r.fetches, j.r.ps_guards)),
                             static_cast<unsigned long long>(module_key(j.r.vs, j.r.prim == 8, 0, j.r.depth_export & GUARDS_KNOWN, {}, j.r.vs_guards)), j.r.interpolators, j.r.param_gen,
                             j.r.depth_export, j.r.color[0], j.r.color[1], j.r.color[2], j.r.color[3], j.r.msaa, j.r.mask, j.r.prim, j.stageless ? ", no pixel stage" : "", j.r.mode, j.r.depth, j.r.blend[0]);
        }
        bool opened = false; // the last of the states an opening pack built ahead: their cache saved now, not only at the end
        {
        const std::lock_guard held(lock);
        building.erase(j.key);
        if (p) {
            built[j.key] = p;
            ++thread_builds;
            builds.fetch_add(1, std::memory_order_release);
            if (!j.interp || !renderer.interp_cache) fresh(end - start);
            if (!j.interp && j.which == WHOLE) pair_built(j.r);
        } else
            ++thread_failures;
        if (j.opening && j.interp && interp_waiting) opened = !--interp_waiting;
        opened_one(j);
        if (j.spare) --spare_running;
        if (needed) --needed_running;
        thread_ns += nanoseconds(end - start);
        finished = end;
        changed.notify_all();
        }
        if (opened) renderer.save_interp_cache();
    }
}
