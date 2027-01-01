// What a batch's draws ask of the compile threads: their pipelines, whole or linked of halves, or a stand-in meanwhile.
#include "render/xenos_shader_pack_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <numeric>
#include <vector>

#include "helpers/test_env.h"
#include "helpers/wall_stamp.h"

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

VkPipeline xenos_renderer::pack_general(const recipe &general, const X::shader &vs, const X::shader &ps, bool soon, u64 cost, bool spare) {
    if (!pack || general.wire) return VK_NULL_HANDLE;
    shader_pack &p = *pack;
    const u64 key = general.key();
    {
        const std::lock_guard held(p.lock);
        if (const auto found = p.built.find(key); found != p.built.end()) {
            const VkPipeline made = found->second;
            p.built.erase(found);
            ++pack_hits;
            {
                const std::lock_guard guard(early.lock);
                early.taken += early.keys.erase(key);
            }
            return made;
        }
        // (Not put in front where it waits: this draw's own is, and is the sooner built. But for one among the spare jobs that a
        // draw now has nothing else for.)
        if (!p.queues.empty() && p.weighed && cost && !spare && p.pending.count(key)) p.missed(key, p.weight_of(general, cost), batch_number);
        if (p.queues.empty() || p.pending.count(key) || p.building.count(key) || p.known.count(key)) return VK_NULL_HANDLE;
    }
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(general.color[i]);
    const VkRenderPass pass = pass_for(color, general.msaa);
    if (!pass) return VK_NULL_HANDLE;
    // Its shaders' words with it. One with its vertex program's open layout (general_at) is not the pack's: no shader of the
    // pack's file has the form's hash. Its key is kept as asked for once.
    if (general.vs == vs.hash) pack_note(general, vs, ps);
    const u32 unblended = unblended_of(general);
    const std::lock_guard held(p.lock);
    if (general.vs != vs.hash) {
        if (!p.known.insert(key).second) return VK_NULL_HANDLE;
        for (const X::shader *s : {&vs, &ps})
            if (p.shaders.emplace(s->hash, shader_pack::packed_shader{s->pixel, s->words}).second) p.shader_order.push_back(s->hash);
    }
    if (!p.pending.insert(key).second) return VK_NULL_HANDLE;
    // (Its two programs compiled before, each beside any other: some ms for a thread, so in front of what is still to compile,
    // and waited for by its batch: pack_settle.)
    static const bool settles_on = !(test_env("XBOX360_SETTLE") && test_env("XBOX360_SETTLE")[0] == '0');
    const bool no_pixels = p.weighed && !draws_pixels(general, unblended);
    const bool quick = settles_on && !spare && inputs_kept &&
                       p.compiled.contains(general.vs ? module_key(general.vs, general.prim == 8, no_pixels ? 2 : 1, general.depth_export & GUARDS_KNOWN, {}, general.vs_guards)
                                                      : shader_pack::mixed_vertex(general.prim == 8)) &&
                       (no_pixels || ((general.depth_export & INPUTS_KEPT) && p.compiled_for.contains(shader_pack::code_of(general))));
    if (quick) p.quick.insert(key), p.quick_seen = true, quick_asked = true;
    if (spare) p.queue_of(key, false).push_back({general, key, pass, unblended, false, false, false, true});
    else if (p.weighed && (cost || quick)) {
        shader_pack::job j{general, key, pass, unblended, true};
        j.weight = quick ? shader_pack::QUICK : p.weight_of(general, cost), j.drawn = batch_number;
        j.stageless = no_pixels;
        p.put(p.queue_of(key, false), j, place::FRONT);
    } else if (soon) p.queue_of(key, false).push_front({general, key, pass, unblended, true});
    else p.queue_of(key, false).push_back({general, key, pass, unblended});
    ++general_asked;
    p.changed.notify_all();
    return VK_NULL_HANDLE;
}

void xenos_renderer::general_halves(const recipe &general, const X::shader &vs, const X::shader &ps) {
    if (!pack || general.wire) return;
    shader_pack &p = *pack;
    const u64 key = general.key();
    {
        const std::lock_guard held(p.lock);
        if (p.queues.empty() || p.known.count(key)) return;
    }
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(general.color[i]);
    const VkRenderPass pass = pass_for(color, general.msaa);
    if (!pass) return;
    pack_note(general, vs, ps); // (its shaders' words with it)
    const u32 unblended = unblended_of(general);
    const std::lock_guard held(p.lock);
    for (const part which : {PIXEL_HALF, VERTEX_HALF})
        if (const u64 half = part_key(general, which); p.halves.try_emplace(half).second) {
            p.pending.insert(half);
            p.queue_of(half, false).push_back({general, half, pass, unblended, false, false, false, false, which});
        }
    ++general_asked;
    p.changed.notify_all();
}

void xenos_renderer::stand_in_met(const recipe &r, u64 key, const recipe &general) {
    if (!pack || r.wire) return;
    const auto [at, fresh] = stand_ins.try_emplace(stand_in_key(general), key);
    if (fresh || !at->second || at->second == key) return;
    at->second = 0;
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(general.color[i]);
    const VkRenderPass pass = pass_for(color, general.msaa);
    if (!pass) return;
    const u32 unblended = unblended_of(general);
    shader_pack &p = *pack;
    const std::lock_guard held(p.lock);
    if (p.queues.empty()) return;
    // (Its shaders' words are the pack's by now: pack_note. Behind what draws wait for, and on the spare jobs' threads.)
    for (const part which : {PIXEL_HALF, VERTEX_HALF})
        if (const u64 half = part_key(general, which); p.halves.try_emplace(half).second) {
            p.pending.insert(half);
            p.queue_of(half, false).push_back({general, half, pass, unblended, false, false, false, true, which, true});
        }
    ++stand_in_asked;
    p.changed.notify_all();
}

VkPipeline xenos_renderer::general_waited(const X::render_command &c, u32 interpolators, u32 param_gen, bool rounds) {
    if (!pack || general_mode() != 1 || !has_general(*c.ps)) return VK_NULL_HANDLE;
    shader_pack &p = *pack;
    note_form(*c.vs); // (general_at's)
    const recipe own = recipe_of(c, interpolators, param_gen, nullptr, rounds), any = general_at(own);
    const u64 own_key = own.key(), any_key = any.key();
    if (own.wire || own_key == any_key || !general_for(own, c)) return VK_NULL_HANDLE;
    bool made = false;
    {
        const std::lock_guard held(p.lock);
#if defined(__APPLE__)
        made = p.modules.count(module_key(any.ps, any.interpolators, any.param_gen, any.depth_export, any.fetches, any.ps_guards)) != 0;
#endif
        if (!made && !p.building.count(any_key) && !p.built.count(any_key)) return VK_NULL_HANDLE;
    }
    const auto from = std::chrono::steady_clock::now();
    VkPipeline got = pack_general(any, *c.vs, *c.ps, true);
    u64 key = any_key;
    if (!got) {
        bool waiting = false;
        if (made) got = pack_take(any_key, true, waiting, false, 0); // (to the front, where it waits in a queue)
        std::unique_lock held(p.lock);
        if (!got) {
            const auto there = [&] {
                return p.built.count(own_key) || p.built.count(any_key) || (!p.pending.count(any_key) && !p.building.count(any_key));
            };
            while (!pack_wait(held, 1000, there)) {}
            for (const u64 k : {own_key, any_key})
                if (const auto found = p.built.find(k); found != p.built.end()) {
                    got = found->second, key = k;
                    p.built.erase(found);
                    ++pack_hits;
                    break;
                }
        }
    }
    const u64 ns = nanoseconds(clock_type::now() - from);
    ++job_now.waited, job_now.waited_ns += ns;
    if (!got) return VK_NULL_HANDLE;
    ++general_waits, general_waits_ns += ns;
    if (key == own_key) pack_note(own, *c.vs, *c.ps);
    else ++general_draws;
    return pipelines[key] = got;
}

void xenos_renderer::look_further() {
    static const char *const given = test_env("XBOX360_LOOK_FURTHER");
    if (!pack || (given ? *given == '0' : interp_dynamic)) return;
    for (;;) {
        std::shared_ptr<const X::command_list> batch;
        {
            const std::lock_guard held(coming.lock);
            for (auto &b : coming.batches)
                if (!b.looked) {
                    b.looked = true;
                    batch = b.commands;
                    break;
                }
        }
        if (!batch) return;
        ++looked_further;
        for (size_t n = 0; n < batch->size(); ++n)
            if (const X::render_command &c = (*batch)[n]; c.what == X::render_command::kind::draw) pack_ahead(c, nullptr, false, place::BEHIND);
    }
}

VkPipeline xenos_renderer::pack_ahead(const X::render_command &c, const formats *in_pass, bool rounds, place where) {
    if (!pack || !c.vs || !c.ps) return VK_NULL_HANDLE;
    shader_pack &p = *pack;
    u32 interpolators, param_gen;
    draw_inputs(c, interpolators, param_gen);
    const recipe r = recipe_of(c, interpolators, param_gen, in_pass, rounds);
    const u64 key = r.key();
    if (r.wire) return VK_NULL_HANDLE;
    if (const auto found = pipelines.find(key); found != pipelines.end()) return found->second;
    note_form(*c.vs); // (open_of's below)
    // Its state's interpreter pipeline in front of it (queued after it, both to the front): what draws
    // it while its own is built, a few ms where Metal has compiled the state before.
    const auto interp_ahead = [&] {
        if (!interp_mode) return;
        if (!interp_pipelines.count(interp_recipe(r).key())) interp_queue(interp_recipe(r), true, where);
        if (const recipe fitting = interp_recipe(r, interp_sizes(c)); !interp_pipelines.count(fitting.key())) interp_queue(fitting, true, where);
    };
    // Its two halves, or with open_states its program's open ones, asked for: true where both are built.
    const auto halves_ahead = [&] {
        const recipe half = open_states ? open_of(r) : r;
        formats color{};
        for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(half.color[i]);
        const VkRenderPass pass = pass_for(color, half.msaa);
        if (!pass) return false;
        const u32 unblended = unblended_of(half);
        const VkPipeline vertex = pack_half(half, VERTEX_HALF, pass, unblended, true, where), pixel = pack_half(half, PIXEL_HALF, pass, unblended, true, where);
        return vertex && pixel;
    };
    bool theirs = false, built = false;
    {
        const std::lock_guard held(p.lock);
        if (p.queues.empty()) return VK_NULL_HANDLE;
        theirs = p.known.count(key) || p.pending.count(key) || p.building.count(key);
        built = p.built.count(key) != 0;
    }
    if (theirs || built) {
        // Its own queued or being built (not begun: the draw goes without it), so its state's too.
        if (!built && fast_linking && !linked.count(key))
            if (halves_ahead()) return VK_NULL_HANDLE; // linked at its draw
        if (!built && !(fast_linking && linked.count(key))) interp_ahead();
        return VK_NULL_HANDLE;
    }
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
    const VkRenderPass pass = pass_for(color, r.msaa);
    if (!pass) return VK_NULL_HANDLE;
    const u32 unblended = unblended_of(r);
    const u64 cost = p.weighed ? interp_estimate(c, !pixels_idle(r, c)) : 0;
    const bool no_pixels = p.weighed && !draws_pixels(r, unblended);
    // Where every pair of programs has a general variant (general_first): that one in front (general_always: one compile draws
    // for every state the pair is drawn in), and this draw's own for the draws it then stands in for (rank::SLOWER; the ridge of
    // Rise of the Tomb Raider, all draws by general variants: 351 ms of the GPU for four pictures, 211 by their own). Without
    // general_always only where the general one is at hand, a pipeline already or its pixel program compiled before (a found
    // program's, warm_ahead: some ms then); else the draw's own in front, the interpreter drawing for it, and the general one
    // among the spare jobs.
    bool behind = false;
    if (p.weighed && general_first && general_for(r, c)) note_form(*c.vs); // (general_at's)
    // (One with no pixel stage has no general variant: its own with its vertex program's form in front, stageless_at.)
    const bool stageless = p.weighed && general_first && !general_for(r, c) && stageless_for(r, c);
    if (p.weighed && general_first && (stageless || general_for(r, c)) && (stageless ? stageless_at(r) : general_at(r)).key() != key) {
        const recipe any = stageless ? stageless_at(r) : general_at(r);
        const u64 any_key = any.key();
        behind = pipelines.count(any_key) != 0;
        if (!behind) {
            {
                const std::lock_guard held(p.lock);
                behind = general_always || p.built.count(any_key) ||
                         p.compiled.contains(module_key(any.ps, any.interpolators, any.param_gen, any.depth_export, any.fetches, any.ps_guards));
            }
            if (const VkPipeline made = pack_general(any, *c.vs, *c.ps, false, behind ? cost : 0, !behind)) pipelines[any_key] = made;
            // Its vertex program still to compile: its pixel program beside the interpreter's vertex stage meanwhile (general_mixed),
            // asked for here so that the batch waits for it (pack_settle).
            if (general_mixed && general_open && !stageless && !pipelines.count(any_key) && !pack_vertex_compiled(any))
                if (const recipe mixed = mixed_of(any); !pipelines.count(mixed.key()))
                    if (const VkPipeline made = pack_general(mixed, *c.vs, *c.ps, false, cost)) pipelines[mixed.key()] = made;
        }
    }
    {
        const std::lock_guard held(p.lock);
        // Its shaders' words for the threads' modules (kept in the pack's file with them).
        for (const X::shader *s : {&*c.vs, &*c.ps})
            if (p.shaders.emplace(s->hash, shader_pack::packed_shader{s->pixel, s->words}).second) p.shader_order.push_back(s->hash);
        if (!fast_linking) {
            p.pending.insert(key);
            if (behind) {
                if (p.owed < p.queues.size()) p.marks.try_emplace(key);
                shader_pack::job own{r, key, pass, unblended, false, false, false, true};
                own.stageless = no_pixels;
                p.used_one(std::move(own));
            } else {
                shader_pack::job j{r, key, pass, unblended, true};
                j.stageless = no_pixels;
                if (p.weighed) j.weight = p.weight_of(r, cost), j.drawn = batch_number;
                p.put(p.queue_of(key, false), j, where);
            }
        } else if (fast_linking == 1 && open_states != 2) {
            p.pending.insert(key);
            if (p.owed < p.queues.size()) p.marks.try_emplace(key), p.owed_one({r, key, pass, unblended, false, false, false, true});
            else p.queue_of(key, false).push_back({r, key, pass, unblended, false, false, false, true});
        }
        ++ahead_queued;
        p.changed.notify_all();
    }
    if (fast_linking && halves_ahead()) return VK_NULL_HANDLE; // linked at its draw
    interp_ahead();
    return VK_NULL_HANDLE;
}

bool xenos_renderer::pack_vertex_compiled(const recipe &general) const {
    if (!pack) return true;
    const std::lock_guard held(pack->lock);
    return pack->compiled.contains(module_key(general.vs, general.prim == 8, 1, general.depth_export & GUARDS_KNOWN, {}, general.vs_guards));
}

void xenos_renderer::pack_settle() {
    quick_asked = false;
    if (!pack) return;
    shader_pack &p = *pack;
    std::unique_lock held(p.lock);
    const auto left = [&] {
        std::erase_if(p.quick, [&](u64 key) { return !p.pending.count(key) && !p.building.count(key); });
        return p.quick.size();
    };
    const size_t asked = left();
    if (!asked) return;
    // While they come: until none is left, none came for SETTLE_STALL_US (one the driver compiles after all), or SETTLE_MOST_US.
    const auto from = clock_type::now(), end = from + std::chrono::microseconds(SETTLE_MOST_US);
    auto came = from;
    for (size_t last = asked;;) {
        const size_t now_left = left();
        const auto now = clock_type::now();
        if (now_left != last) last = now_left, came = now;
        if (!now_left || now >= end || now - came >= std::chrono::microseconds(SETTLE_STALL_US)) break;
        p.changed.wait_until(held, std::min(end, came + std::chrono::microseconds(SETTLE_STALL_US)));
    }
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock_type::now() - from).count());
    ++settles, settled += asked - p.quick.size(), settle_left += p.quick.size(), settle_ns += ns, settle_most_ns = std::max(settle_most_ns, ns);
    job_now.settle_ns += ns, job_now.settled += static_cast<u32>(asked);
    // (XBOX360_PIPELINE_TIMES=1)
    static const bool each = test_env("XBOX360_PIPELINE_TIMES") != nullptr;
    if (each) {
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr, "[xenos settle] %s %zu general variants of compiled programs waited for %.1f ms, %zu not had\n", stamp, asked, static_cast<double>(ns) / 1e6, p.quick.size());
    }
    p.quick.clear();
}

VkPipeline xenos_renderer::pack_built(u64 key) {
    if (!pack) return VK_NULL_HANDLE;
    const std::lock_guard held(pack->lock);
    const auto found = pack->built.find(key);
    if (found == pack->built.end()) return VK_NULL_HANDLE;
    const VkPipeline made = found->second;
    pack->built.erase(found);
    ++pack_hits;
    return made;
}

// A draw with an open variant: its whole pipeline is needed (shader_pack::owed).
void xenos_renderer::open_drawn(linked_one &l, u64 key, const X::render_command &c) {
    if (!l.cost) {
        l.cost = interp_estimate(c) + 1;
        const std::lock_guard held(pack->lock);
        pack->owe(key);
        if (const auto m = pack->marks.find(key); m != pack->marks.end()) l.mark = &m->second;
    }
    if (l.mark) l.mark->drawn(batch_number, l.cost), pack->batch_now.store(batch_number, std::memory_order_relaxed);
}

void xenos_renderer::pack_weigh() {
    if (batch_interpreted.empty()) return;
    // XBOX360_PIPELINE_TIMES=1: what the interpreter likely spent on this batch, and on which few.
    static const bool each = test_env("XBOX360_PIPELINE_TIMES") != nullptr;
    if (each) {
        u64 all = 0;
        std::vector<std::pair<u64, u64>> most;
        for (const auto &[key, cost] : batch_interpreted) all += cost, most.push_back({cost, key});
        std::ranges::sort(most, std::greater{});
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr, "[xenos interpreted] %s batch %llu: %zu pipelines' draws, %.1f M units, the most %.1f M, first 4 %.1f M\n", stamp, static_cast<unsigned long long>(batch_number),
                     most.size(), all / 1e6, most[0].first / 1e6, std::accumulate(most.begin(), most.begin() + std::min<size_t>(4, most.size()), 0.0, [](double a, const auto &m) { return a + m.first / 1e6; }));
    }
    if (pack && pack->weighed) {
        const std::lock_guard held(pack->lock);
        pack->weigh(batch_interpreted, batch_number);
    }
    batch_interpreted.clear();
}

u64 xenos_renderer::pack_builds() const { return pack ? pack->builds.load(std::memory_order_acquire) : 0; }

VkPipeline xenos_renderer::pack_half(const recipe &r, part which, VkRenderPass pass, u32 unblended, bool ask, place where) {
    if (!pack) return VK_NULL_HANDLE;
    shader_pack &p = *pack;
    const u64 key = part_key(r, which);
    const std::lock_guard held(p.lock);
    if (p.queues.empty()) return VK_NULL_HANDLE;
    const auto found = p.halves.find(key);
    if (found != p.halves.end() && found->second) return found->second;
    if (!ask) return VK_NULL_HANDLE;
    auto &queue = p.queue_of(key, false);
    if (found == p.halves.end()) {
        if (const u64 of = which == VERTEX_HALF ? r.vs : r.ps; of && !p.shaders.count(of) && !(which == VERTEX_HALF && p.ahead_shaders.count(of)))
            return VK_NULL_HANDLE; // (0: the interpreter's; an open layout's has no draw's name)
        p.halves.try_emplace(key);
        p.pending.insert(key);
        p.put(queue, {r, key, pass, unblended, true, false, false, false, which}, where);
        p.half_asked();
        p.changed.notify_all();
    } else if (p.pending.count(key)) {
        // Queued as the pack opened, not begun: in front now.
        const auto it = std::find_if(queue.begin(), queue.end(), [&](const shader_pack::job &j) { return j.key == key; });
        if (it != queue.end() && !it->ahead) {
            shader_pack::job j = *it;
            j.ahead = true;
            if (j.spare) j.spare = false;
            if (j.found || j.form) p.opened_one(j), j.opening = false; // (a draw's now: not one the progress bar counts)
            p.found_left(j);
            j.found = j.form = false;
            queue.erase(it);
            p.put(queue, j, where);
            p.half_asked();
            p.changed.notify_all();
        }
    }
    return VK_NULL_HANDLE;
}

bool xenos_renderer::interp_queue(const recipe &state, bool ahead, place where) {
    if (!pack) return false;
    shader_pack &p = *pack;
    const u64 key = state.key();
    {
        const std::lock_guard held(p.lock);
        if (p.queues.empty() || p.building.count(key) || p.built.count(key)) return false;
        if (p.pending.count(key)) {
            if (ahead && p.queues.size() > p.lanes) p.forward(key, true, true, where);
            return false;
        }
    }
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(state.color[i]);
    const VkRenderPass pass = pass_for(color, state.msaa);
    if (!pass) return false;
    const u32 unblended = unblended_of(state);
    const std::lock_guard held(p.lock);
    if (!p.pending.insert(key).second) return false;
    shader_pack::job j{state, key, pass, unblended, ahead, true};
    if (p.queues.size() <= p.lanes) return false; // the interpreter off when the pack opened
    // The one that runs every program has the interpreter's lane to itself: a draw may wait for it, some ms where its kind was
    // built before. Those of the smaller sizes, which it draws for meanwhile, go with the draws' own pipelines: in that lane the
    // first of a kind, 100 to 200 ms of Metal's compiler, held up the large ones behind it by up to a second.
    // (Few states: all of them are built before the machine starts, open_pack.)
    const bool sized = !p.states_few && (state.interpolators || state.param_gen);
    if (ahead && !sized) j.weight = ~u64{0};
    else if (sized) j.spare = !ahead, where = place::BEHIND;
    auto &queue = p.queue_of(key, !sized);
    if (ahead) p.put(queue, j, where);
    else queue.push_back(j);
    p.changed.notify_all();
    return true;
}
#endif
