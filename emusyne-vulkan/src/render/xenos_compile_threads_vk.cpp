// The compile threads: the next job of each, built and handed on; found programs compiled for the driver's cache alone.
#include "render/xenos_shader_pack_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "helpers/test_env.h"
#include "helpers/wall_stamp.h"

#if defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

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

// Where pipelines are built whole: each found program's general variant compiled in the state long programs, else all, are drawn in
// most, beside that one's vertex program, and let go. AMD's Windows compiler keeps each program's code by itself: a pipeline whose two
// programs it has had took 1.8 ms at the median in a first start of Rise of the Tomb Raider, one with a new pixel program 210. The
// newest found first, as the game is about to draw with them, and a few at a time in the queues: spare jobs, behind every pipeline a
// draw has asked for (shader_pack::rank).
void xenos_renderer::warm_ahead() {
    shader_pack &p = *pack;
    static constexpr size_t AT_ONCE = 12;
    // The machine has not started (the disc's programs, behind the progress bar): all there are, counted for the bar.
    bool waits = !machine_draws;
    {
        const std::lock_guard held(p.lock);
        waits |= p.hurry;
        if (p.queues.empty() || (!waits && p.warming >= AT_ONCE)) return;
    }
    // No state a program may be drawn in is known before the first draw: a target for each it writes then, and a vertex program
    // of the disc beside it.
    const bool seen = long_states_of[0].best || long_states_of[1].best;
    std::vector<early_programs::program> some;
    std::vector<std::shared_ptr<X::shader>> laid; // the vertex programs found, each form once (open_layouts)
    std::vector<u64> beside;                      // before any state is known: the vertex program beside each of `some`
    {
        const std::lock_guard guard(early.lock);
        // (Before the first draw a form is a vertex program to stand beside; after it, a job of its own below.)
        while (!early.forms_new.empty() && (!seen || laid.size() < AT_ONCE)) {
            laid.push_back(std::move(early.forms_new.back())), early.forms_new.pop_back();
            if (!seen) early.beside.push_back(laid.back()->layout.hash);
        }
        early.forms_queued += laid.size();
        if (!seen && early.beside.empty()) return;
        while (!early.to_build.empty() && (waits || some.size() + laid.size() < AT_ONCE)) {
            if (!early.asked.contains(early.to_build.back().ps->hash)) some.push_back(std::move(early.to_build.back()));
            early.to_build.pop_back();
        }
        if (!seen) {
            // Each vertex program once at least: those that stood beside none yet first, then all in turn.
            for (size_t n = 0; n < some.size(); ++n)
                beside.push_back(early.beside[early.beside_warmed < early.beside.size() ? early.beside_warmed++ : early.beside_next++ % early.beside.size()]);
            if (!some.empty()) early.beside_ps = some.back(), early.beside_has = true;
            if (early.beside_has)
                // (Those left stand beside the pixel program last queued: its code the driver has, or soon.)
                for (; early.beside_warmed < early.beside.size(); ++early.beside_warmed) beside.push_back(early.beside[early.beside_warmed]), some.push_back(early.beside_ps);
        } else if (!early.beside.empty())
            // (One read from the disc after the first draw is warmed as before it: `placed` below.)
            for (const auto &program : some) beside.push_back(program.disc ? early.beside[early.beside_next++ % early.beside.size()] : 0);
        if (early.to_build.empty() && early.forms_new.empty()) early.fresh.store(false, std::memory_order_relaxed);
    }
    if (!seen && !laid.empty()) {
        const std::lock_guard held(p.lock);
        for (const auto &vs : laid) p.ahead_shaders.try_emplace(vs->layout.hash, shader_pack::packed_shader{false, vs->words});
        laid.clear();
    }
    // Each form once with no pixel stage as well, for the draws that show nothing of their pixel program (stageless_at): a
    // vertex program's code is another with nothing behind it. Queued behind the loops below (theirs is the pack's lock).
    std::vector<recipe> bare;
    const auto bare_too = [&](recipe s) {
        if (!inputs_kept || !no_pixel_stage || !open_layouts || open_states || !s.vs || !stageless_warmed.insert(s.vs).second) return;
        s.mask = 0, s.depth_export = EARLY_TESTS;
        bare.push_back(s);
    };
    // And once as a rectangle list's (general_at): that vertex module is another.
    const auto rectangles_too = [&](recipe s) {
        if (!open_rectangles || !s.vs || !rectangles_warmed.insert(s.vs).second) return;
        s.prim = 8;
        bare.push_back(s);
    };
    // After the first draw, the vertex programs found (open_layouts), each form once: its module with the layout open, in a
    // pipeline of the state drawn most so far with that state's own pixel program, whose code the driver has: the vertex stage
    // is all that is compiled. The general variant of every pair with a program of that form has that module (general_at).
    for (const auto &vs : laid) {
        const long_states &of = long_states_of[long_states_of[0].best ? 0 : 1];
        recipe r = general_whole(of.seen.at(of.best).second);
        r.vs = vs->layout.hash;
        if (r.prim == 8) r.prim = 4; // (a rectangle's vertex module is another)
        bare_too(r), rectangles_too(r);
        formats color{};
        for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
        const VkRenderPass pass = pass_for(color, r.msaa);
        if (!pass) continue;
        const u32 unblended = unblended_of(r);
        const u64 key = (r.key() ^ 0x7761726du) * 0x100000001b3ull;
        const std::lock_guard held(p.lock);
        if (p.queues.empty() || !p.pending.insert(key).second) continue;
        p.ahead_shaders.try_emplace(r.vs, shader_pack::packed_shader{false, vs->words});
        shader_pack::job j{r, key, pass, unblended, false, false, false, true};
        j.warms = true;
        auto &queue = p.queue_of(key, false);
        queue.insert(std::ranges::find_if(queue, [](const shader_pack::job &other) { return shader_pack::rank_of(other) == shader_pack::rank::OTHER && !other.interp; }), j);
        ++p.warming;
        p.changed.notify_all();
    }
    for (size_t at = 0; at < some.size(); ++at) {
        const auto &program = some[at];
        // In the state programs that write as many targets are drawn in most; one that writes several, in the state with several
        // targets such are drawn in most. Where none was yet, in that of the others with its own number of targets, at most as many
        // as any state had. (Far Cry 3's 356 programs for its world write four and are drawn into three. While it loads, two of them
        // are drawn into one target, and others into a set of three. Compiled for one target or for four, 115 of the 362 programs
        // its first scene drew were compiled again in full, 38 of the 110 s of its six threads' work there; its first 30 s showed
        // 294 to 355 pictures, 430 to 469 with them compiled for three, 669 at a second start.)
        const u32 outputs = std::clamp<u32>(program.outputs, 1, 4);
        const long_states &same = states_writing[outputs - 1], &other = long_states_of[long_states_of[0].best ? 0 : 1];
        // (A program of the disc that the game has not loaded: no state drawn so far is one of its own. The executable of Rise of
        // the Tomb Raider, read as the console's start-up pictures ran: its 472 pixel programs compiled for those pictures' target,
        // and the first scene's again at their draws, for the target of another export group the game draws them into.)
        const bool placed = seen && !program.disc;
        const recipe *like = !placed ? nullptr : outputs > 1 ? several_of(same) : same.best ? &same.seen.at(same.best).second : nullptr;
        recipe plain{};
        if (!placed) {
            // (As build_ahead's: a program that writes one target mostly draws a scene's picture, one that writes several its parts.)
            plain.prim = 4, plain.mode = 2, plain.color[0] = color_format(outputs > 1 ? 0 : 3);
            plain.blend = {0x00010001, 0x00010001, 0x00010001, 0x00010001};
            plain.vs = at < beside.size() ? beside[at] : 0;
            if (!plain.vs) continue;
        }
        recipe r = general_of(like ? *like : placed ? other.seen.at(other.best).second : plain);
        if (!like) {
            const u32 targets = targets_most > 1 ? std::min(outputs, targets_most) : outputs;
            for (u32 i = 0; i < 4; ++i) r.color[i] = i < targets ? r.color[0] : 0;
            r.mask = (1u << 4 * targets) - 1;
        }
        r.ps = program.ps->hash, r.interpolators = program.interpolators, r.param_gen = program.param_gen;
        r.depth_export = (program.ps->program.exports_depth ? 1u : 0u) | (inputs_kept ? INPUTS_KEPT : 0u);
        // (With the early tests where its draws can have them: the alpha test, which takes them away, is the draw's.)
        if (general_keeps && writes_colour(r) && early_possible(r.depth_export, r.mode, program.ps->kills)) r.depth_export |= EARLY_TESTS;
        if (!placed) bare_too(r), rectangles_too(r); // (its vertex program is a form then)
        general_opened(r); // (the pipeline a draw's general variant is: its state the draw's)
        // The interpreter's vertex stage beside such a pixel program, once for each of its two kinds (general_mixed).
        for (const u32 prim : {4u, 8u})
            if (general_mixed && !std::exchange(mixed_warmed[prim == 8], true)) {
                recipe mixed = mixed_of(r);
                mixed.prim = prim;
                bare.push_back(mixed);
            }
        const auto queued = [&](const recipe &r) {
            formats color{};
            for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
            const VkRenderPass pass = pass_for(color, r.msaa);
            if (!pass) return;
            const u32 unblended = unblended_of(r);
            const u64 key = (r.key() ^ 0x7761726du) * 0x100000001b3ull; // (its own: a draw that asks for the pipeline itself does not wait for this one's turn)
            const std::lock_guard held(p.lock);
            if (p.queues.empty() || !p.pending.insert(key).second) return;
            p.ahead_shaders.try_emplace(r.ps, shader_pack::packed_shader{true, program.ps->words});
            shader_pack::job j{r, key, pass, unblended, false, false, false, true};
            j.warms = true;
            auto &queue = p.queue_of(key, false);
            queue.insert(std::ranges::find_if(queue, [](const shader_pack::job &other) { return shader_pack::rank_of(other) == shader_pack::rank::OTHER && !other.interp; }), j);
            ++p.warming, ++disc_queued;
            if (waits) ++p.opened_with;
            p.changed.notify_all();
        };
        queued(r);
        // And before any state is known, once more with its first target a k_8_8_8_8_GAMMA's (color_format): the target games draw
        // their scenes into, of another group of export_group where it is held as 16 bits (gamma_as_linear), so its pixel code is
        // compiled again. (The first picture of Rise of the Tomb Raider's first scene: its twelve programs that fill such a target
        // and a second one, compiled for two of the other group, took 93 to 174 ms each at their draws, and the interpreter
        // 0.56 s of the GPU for those draws meanwhile.)
        if (const u32 gamma = color_format(1); !placed && export_group(gamma) != export_group(r.color[0])) {
            recipe second = r;
            second.color[0] = gamma;
            queued(second);
        }
        // And one that writes several targets for every smaller number of them too: games draw such programs into fewer than they
        // write, and the pixel code is compiled anew for the number of targets. (Far Cry 3's first start with its disc's 5,893
        // programs compiled before it: 820 write four targets, and of the 98 pipelines that took 50 ms and more at its first
        // scene's draws, 13.9 s of the compile threads, 80 were such programs drawn into three targets, 12.3 s, and 3 into one.)
        if (!placed && !like)
            for (u32 targets = outputs - 1; targets; --targets) {
                if (r.color[targets] == 0) continue;
                recipe fewer = r;
                for (u32 i = targets; i < 4; ++i) fewer.color[i] = 0;
                if (fewer.mask != 0xffff) fewer.mask = (1u << 4 * targets) - 1;
                queued(fewer);
            }
    }
    for (const recipe &s : bare) {
        formats color{};
        for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(s.color[i]);
        const VkRenderPass pass = pass_for(color, s.msaa);
        if (!pass) continue;
        const u32 unblended = unblended_of(s);
        const bool no_pixels = !draws_pixels(s, unblended);
        if (s.vs && s.prim != 8 && !no_pixels) continue;
        const u64 key = (s.key() ^ 0x7761726du) * 0x100000001b3ull;
        const std::lock_guard held(p.lock);
        if (p.queues.empty() || !p.pending.insert(key).second) continue;
        shader_pack::job j{s, key, pass, unblended, false, false, false, true};
        j.warms = true, j.stageless = no_pixels;
        auto &queue = p.queue_of(key, false);
        queue.insert(std::ranges::find_if(queue, [](const shader_pack::job &other) { return shader_pack::rank_of(other) == shader_pack::rank::OTHER && !other.interp; }), j);
        ++p.warming, ++bare_queued;
        if (waits) ++p.opened_with;
        p.changed.notify_all();
    }
}

void xenos_renderer::build_ahead() {
    if (!early.fresh.load(std::memory_order_acquire) || !pack) return;
    static const bool on = wants_programs();
    if (on) build_exports_ahead();
    if (open_states && on) return build_open_ahead();
    if (general_first && on) return warm_ahead();
    shader_pack &p = *pack;
    std::vector<decltype(early.to_build)::value_type> some;
    {
        const std::lock_guard guard(early.lock);
        early.fresh.store(false, std::memory_order_relaxed);
        if (!on) return early.to_build.clear();
        // A few a batch, and without fast_linking only once a state they may be drawn in is known: a whole pipeline has it, and a
        // vertex program beside.
        std::erase_if(early.to_build, [&](const auto &program) {
            if (some.size() >= 16 || (!fast_linking && !long_states_of[program.several()].best)) return false;
            some.push_back(program);
            return true;
        });
        if (some.size() >= 16) early.fresh.store(true, std::memory_order_relaxed);
    }
    for (const auto &program : some) {
        const long_states &of = long_states_of[program.several()];
        recipe r{};
        if (of.best) r = of.seen.at(of.best).second;
        else {
            r.prim = 4, r.mode = 2, r.mask = program.several() ? 0xfff : 0xf, r.color[0] = color_format(program.several() ? 0 : 3);
            if (program.several()) r.color[1] = r.color[2] = r.color[0];
            r.blend = {0x00010001, 0x00010001, 0x00010001, 0x00010001};
        }
        r = general_of(r);
        r.ps = program.ps->hash, r.interpolators = program.interpolators, r.param_gen = program.param_gen;
        r.depth_export = program.ps->program.exports_depth ? 1 : 0;
        if (general_keeps && writes_colour(r) && early_possible(r.depth_export, r.mode, program.ps->kills)) r.depth_export |= EARLY_TESTS;
        formats color{};
        for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
        const VkRenderPass pass = pass_for(color, r.msaa);
        if (!pass) continue;
        const u32 unblended = unblended_of(r);
        const part which = fast_linking ? PIXEL_HALF : WHOLE;
        const u64 key = fast_linking ? part_key(r, which) : r.key();
        {
            const std::lock_guard held(p.lock);
            if (p.queues.empty() || p.known.count(r.key()) || p.building.count(key) || p.built.count(key)) continue;
            if (fast_linking && !p.halves.try_emplace(key).second) continue;
            if (!p.pending.insert(key).second) continue;
            p.ahead_shaders.try_emplace(r.ps, shader_pack::packed_shader{true, program.ps->words});
            p.queue_of(key, false).push_back({r, key, pass, unblended, false, false, false, true, which});
        }
        const std::lock_guard guard(early.lock);
        ++early.queued;
        early.keys.insert(key);
    }
    p.changed.notify_all();
}
#endif
