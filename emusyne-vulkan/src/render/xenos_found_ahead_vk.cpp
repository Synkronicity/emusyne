// Programs found before any draw has them, in the game's memory or on its disc: queued for the target sets most likely.
#include "render/xenos_shader_pack_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "helpers/test_env.h"
#include "render/vk_context.h"

void xenos_renderer::note_long_state(const recipe &r, u32 outputs) {
    if (r.wire || !r.color[0]) return;
    recipe state = general_of(r);
    state.ps = state.vs = 0, state.interpolators = state.param_gen = 0, state.depth_export = 0;
    if (!long_states_of[r.color[1] != 0].best) early.fresh.store(true, std::memory_order_release); // (those that waited for one)
    const u64 key = state.key();
    targets_most = std::max<u32>(targets_most, (r.color[0] != 0) + (r.color[1] != 0) + (r.color[2] != 0) + (r.color[3] != 0));
    for (long_states *of : {&long_states_of[r.color[1] != 0], &states_writing[std::clamp<u32>(outputs, 1, 4) - 1]}) {
        auto &[times, like] = of->seen.try_emplace(key, 0u, r).first->second;
        if (++times >= (of->seen.count(of->best) ? of->seen[of->best].first : 0)) of->best = key;
    }
}

void xenos_renderer::note_targets(const recipe &r, u32 outputs) {
    if (r.wire) return;
    recipe into{};
    into.msaa = r.msaa, into.color = r.color, into.mode = r.mode & 8;
    if (targets_met.insert(into.key()).second) {
        const std::lock_guard guard(early.lock);
        targets_new.push_back(into);
        early.fresh.store(true, std::memory_order_release);
    }
    if (!r.color[0] || !open_of(r).ps) return; // (no program of it is built for these)
    std::vector<target_set> &sets = target_sets[outputs];
    size_t at = 0;
    while (at < sets.size() && (sets[at].msaa != r.msaa || sets[at].coverage != (r.mode & 8) || sets[at].color != r.color)) ++at;
    if (at == sets.size()) sets.push_back({r.msaa, r.mode & 8, r.color, 0});
    const bool before = at < SETS_AHEAD && sets[at].times;
    ++sets[at].times;
    for (; at && sets[at].times > sets[at - 1].times; --at) std::swap(sets[at], sets[at - 1]);
    if (before || at >= SETS_AHEAD) return;
    const std::lock_guard guard(early.lock);
    early.again[outputs] = true;
    early.fresh.store(true, std::memory_order_release);
}

void xenos_renderer::wish_open(const early_programs::program &program) {
    const std::vector<target_set> &known = target_sets[program.outputs];
    target_set usual{};
    for (u32 i = 0; i < program.outputs; ++i) usual.color[i] = color_format(0);
    for (size_t i = 0; i < std::max<size_t>(1, std::min(SETS_AHEAD, known.size())); ++i) {
        const target_set &into = known.empty() ? usual : known[i];
        const auto alike = [&](const target_set &s) { return vk->dynamic_samples || (s.msaa == into.msaa && s.coverage == into.coverage); };
        const turn when = !i ? LIKELIEST : std::any_of(known.begin(), known.begin() + static_cast<std::ptrdiff_t>(i), alike) ? OTHER_FORMATS : OTHER_SAMPLES;
        open_wishes.push_back({when, static_cast<u32>(program.ps->program.steps.size()), program, into});
        std::push_heap(open_wishes.begin(), open_wishes.end());
    }
}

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

void xenos_renderer::note_form(const X::shader &vs) {
    if (!open_layouts || !pack || !vs.layout.bound || forms.contains(vs.hash)) return;
    u64 form = vs.layout.hash;
    std::vector<u32> source; // the words of the program this one is, bound with interpolators taken out (open_layout_fits)
    // XBOX360_OPEN_OUTS=0 (tests'): each bound program its own form's, where no stored one has it.
    static const bool fits = !(test_env("XBOX360_OPEN_OUTS") && test_env("XBOX360_OPEN_OUTS")[0] == '0');
    if (vs.layout.coarse) {
        const std::lock_guard guard(early.lock);
        auto &of = early.coarse[vs.layout.coarse];
        if (fits && !early.forms_known.contains(form))
            for (const auto &[other, words] : of)
                if (other != form && X::UCODE::open_layout_fits(vs.words, vs.layout, words)) {
                    form = other, source = words;
                    ++early.forms_fitted;
                    std::erase_if(early.forms_missed, [&](const auto &m) { return m.hash == vs.hash; });
                    break;
                }
        // (Its own words make the form's module then: one for a later program that is this one with more taken out.)
        if (source.empty() && std::ranges::none_of(of, [&](const auto &known) { return known.first == form; })) of.emplace_back(form, vs.words);
    }
    forms.emplace(vs.hash, form);
    const std::lock_guard held(pack->lock);
    pack->ahead_shaders.try_emplace(form, shader_pack::packed_shader{false, source.empty() ? vs.words : std::move(source)});
}

bool xenos_renderer::build_forms_ahead() {
    shader_pack &p = *pack;
    size_t free = 0;
    bool left = false; // (the rest with a later batch)
    // A frontend holds the machine (the disc's programs, behind the progress bar): all there are, counted for the bar, as
    // warm_ahead's. Else FORMS_WAITING at a time.
    bool waits = false;
    {
        const std::lock_guard held(p.lock);
        if (p.queues.empty()) return false;
        waits = p.hurry;
        free = waits ? ~size_t{0} : FORMS_WAITING - std::min(FORMS_WAITING, p.forms_waiting);
    }
    std::vector<std::shared_ptr<X::shader>> some;
    {
        const std::lock_guard guard(early.lock);
        while (!early.forms_new.empty() && some.size() < free) some.push_back(std::move(early.forms_new.back())), early.forms_new.pop_back();
        early.forms_queued += some.size();
        left = !early.forms_new.empty();
    }
    if (some.empty()) return left;
    recipe r{};
    r.color[0] = color_format(0);
    if (const auto &known = target_sets[1]; !known.empty()) r.msaa = known[0].msaa, r.mode = known[0].coverage, r.color = known[0].color;
    r.prim = 4, r.param_gen = xenos_shader_generator::NO_PARAM_GEN;
    r = open_of(r);
    formats color{};
    for (u32 k = 0; k < 4; ++k) color[k] = static_cast<VkFormat>(r.color[k]);
    const VkRenderPass pass = pass_for(color, r.msaa);
    if (!pass) return left;
    const u32 unblended = unblended_of(r);
    const std::lock_guard held(p.lock);
    // (The newest found in front.)
    for (auto vs = some.rbegin(); vs != some.rend(); ++vs) {
        r.vs = (*vs)->layout.hash;
        const u64 key = part_key(r, VERTEX_HALF);
        if (!p.halves.try_emplace(key).second) continue;
        p.pending.insert(key);
        p.ahead_shaders.try_emplace(r.vs, shader_pack::packed_shader{false, (*vs)->words});
        shader_pack::job j{r, key, pass, unblended, false, false, false, true, VERTEX_HALF};
        j.likely = j.form = true;
        if (waits) j.opening = true, ++p.found_opening, ++p.opened_with;
        ++p.forms_waiting;
        auto &queue = p.queue_of(key, false);
        queue.insert(std::find_if(queue.begin(), queue.end(), [](const shader_pack::job &other) { return other.found || other.form || (other.spare && other.which == WHOLE); }), j);
    }
    p.changed.notify_all();
    return left;
}

void xenos_renderer::build_open_ahead() {
    const bool forms_left = open_layouts && build_forms_ahead();
    shader_pack &p = *pack;
    std::vector<recipe> into_new;
    {
        const std::lock_guard guard(early.lock);
        early.fresh.store(false, std::memory_order_relaxed);
        into_new.swap(targets_new);
        for (const auto &program : early.to_build)
            if (!early.again[program.outputs]) wish_open(program);
        early.to_build.clear();
        for (u32 n = 1; n < early.again.size(); ++n) {
            if (!std::exchange(early.again[n], false)) continue;
            // (Those built or queued already are passed over as they come up.)
            std::erase_if(open_wishes, [&](const open_wish &w) { return w.program.outputs == n; });
            std::make_heap(open_wishes.begin(), open_wishes.end());
            for (const auto &program : early.all[n]) wish_open(program);
        }
    }
    u64 queued = 0;
    for (const recipe &into : into_new) {
        formats color{};
        for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(into.color[i]);
        const VkRenderPass pass = pass_for(color, into.msaa);
        if (!pass) continue;
        const auto ask = [&](const recipe &r, part which) {
            const u64 key = part_key(r, which);
            const u32 unblended = unblended_of(r);
            const std::lock_guard held(p.lock);
            if (p.queues.empty() || !p.halves.try_emplace(key).second) return;
            p.pending.insert(key);
            p.queue_of(key, false).push_front({r, key, pass, unblended, true, false, false, false, which});
            ++queued;
        };
        recipe r = into;
        r.param_gen = xenos_shader_generator::NO_PARAM_GEN;
        // Triangles and points: what new effects are drawn as (lines wait for a draw).
        for (const u32 prim : {4u, 1u}) {
            r.prim = prim, r.depth_export = 0;
            if (open_mixed) ask(mixed_of(open_of(r)), VERTEX_HALF);
        }
        r.prim = 4, r.depth_export = EARLY_TESTS;
        if (no_pixel_stage && !r.mode) ask(open_of(r), PIXEL_HALF);
    }
    std::array<u64, 3> by_turn{};
    // A frontend holds the machine (the disc's programs, behind the progress bar): every wish there is, counted for the bar,
    // as warm_ahead's: what is left to the spare threads is built in the middle of play, where the player sees it. Else
    // FOUND_WAITING at a time.
    bool waits = false;
    {
        const std::lock_guard held(p.lock);
        waits = p.hurry;
    }
    for (u32 looked = 0; !open_wishes.empty() && (waits || looked < 8 * FOUND_WAITING); ++looked) {
        const open_wish &wish = open_wishes.front();
        recipe r{};
        r.ps = wish.program.ps->hash, r.interpolators = wish.program.interpolators, r.param_gen = wish.program.param_gen;
        r.prim = 4, r.msaa = wish.into.msaa, r.mode = wish.into.coverage, r.color = wish.into.color;
        r.depth_export = wish.program.ps->program.exports_depth ? 1 : 0;
        r = open_of(r);
        formats color{};
        for (u32 k = 0; k < 4; ++k) color[k] = static_cast<VkFormat>(r.color[k]);
        if (const VkRenderPass pass = pass_for(color, r.msaa)) {
            const u32 unblended = unblended_of(r);
            const u64 key = part_key(r, PIXEL_HALF);
            const std::lock_guard held(p.lock);
            if (wish.program.pass > p.found_scan) p.found_scan = wish.program.pass, p.found_newest = 0;
            // (The long ones all, however many wait: in front of every other found.)
            const bool first = wish.is_long() && wish.when == LIKELIEST;
            const u64 rank = wish.program.pass | (first ? 1ull << 63 : 0);
            if (p.queues.empty() || (!waits && !first && (wish.program.pass == p.found_scan ? p.found_newest : p.found_waiting) >= FOUND_WAITING)) break;
            if (p.halves.try_emplace(key).second) {
                p.pending.insert(key);
                // (Its words where a draw that asks for the half looks for them: pack_half. Not in the pack's file, no draw had it.)
                p.ahead_shaders.try_emplace(r.ps, shader_pack::packed_shader{true, wish.program.ps->words});
                // Behind what draws wait for, in front of those an earlier pass found and of the whole pipelines built behind the game.
                auto &queue = p.queue_of(key, false);
                queue.insert(std::find_if(queue.begin(), queue.end(), [&](const shader_pack::job &j) { return (wish.when == LIKELIEST && j.found && j.scan < rank) || (j.spare && j.which == WHOLE); }),
                             {r, key, pass, unblended, false, false, waits, true, PIXEL_HALF, false, true, rank, wish.when == LIKELIEST});
                ++p.found_waiting, ++queued, ++by_turn[wish.when];
                if (waits) ++p.found_opening, ++p.opened_with;
                p.found_newest += rank == p.found_scan;
            }
        }
        std::pop_heap(open_wishes.begin(), open_wishes.end());
        open_wishes.pop_back();
    }
    // (Looked at again with the next batch; not by programs_found's thread alone.)
    if (!open_wishes.empty() || forms_left) early.fresh.store(true, std::memory_order_release);
    if (!queued) return;
    p.changed.notify_all();
    const std::lock_guard guard(early.lock);
    early.queued += queued;
    for (size_t k = 0; k < by_turn.size(); ++k) early.queued_in[k] += by_turn[k];
}

// The memory exports found in the game's memory or on its disc: the first batch with one would build it itself, as nothing stands
// in for it (0.85 and 0.28 s in Rise of the Tomb Raider without a pack, on a Steam Deck). No draw has asked for them: rank::OTHER,
// put as the other programs found are. Put as what draws wait for, they held every thread in front of the draws that had nothing
// to draw with: Far Cry 3's executables hold 137, 5.3 s each on AMD's Windows driver, and its logos and menu came at 8 pictures
// a second for 65 s of a first start, the interpreter drawing them.
void xenos_renderer::build_exports_ahead() {
    std::vector<std::shared_ptr<X::shader>> some;
    {
        const std::lock_guard guard(early.lock);
        some.swap(early.exports);
    }
    u64 queued = 0;
    shader_pack &p = *pack;
    for (const auto &vs : some) {
        const u64 key = export_key(vs->hash);
        if (export_pipelines.count(vs->hash)) continue;
        const std::lock_guard held(p.lock);
        // (Those of the pack's file were queued as it opened.)
        if (p.queues.empty() || p.shaders.count(vs->hash) || p.building.count(key) || p.built.count(key) || !p.pending.insert(key).second) continue;
        p.ahead_shaders.try_emplace(vs->hash, shader_pack::packed_shader{false, vs->words});
        recipe r{};
        r.vs = vs->hash;
        shader_pack::job j{r, key, VK_NULL_HANDLE, 0, false, false, false, true, EXPORT};
        auto &queue = p.queue_of(key, false);
        queue.insert(std::ranges::find_if(queue, [](const shader_pack::job &other) { return shader_pack::rank_of(other) == shader_pack::rank::OTHER && !other.interp; }), j);
        ++queued;
    }
    if (!queued) return;
    p.changed.notify_all();
    const std::lock_guard guard(early.lock);
    early.exports_queued += queued;
}

void xenos_renderer::note_scene(const X::command_list &commands) {
    if (!pack) return;
    pack->batch_now.store(batch_number, std::memory_order_relaxed); // (most_needed: what no batch draws any more is another scene's)
    const auto now = clock_type::now();
    scene_commands += commands.size();
    if (early.fresh.load(std::memory_order_relaxed)) {
        for (size_t n = 0; n < commands.size(); n += SCENE_STRIDE) {
            if (commands.note(n).what != X::command_fields::kind::draw) continue;
            const u32 depth = commands[n].reg(X::CTX::RB_DEPTHCONTROL); // (bit 1: tested; 4 to 6: the function, 7 passes always)
            scene_tested += (depth & 2) && (depth & 0x70) != 0x70;
        }
    } else scene_tested = SCENE_TESTED;
    if (now - scene_from < std::chrono::milliseconds(250)) return;
    if (scene_commands >= SCENE_COMMANDS && scene_tested >= SCENE_TESTED)
        pack->scene_at.store(std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count(), std::memory_order_relaxed);
    scene_from = now, scene_commands = scene_tested = 0;
}
#endif
