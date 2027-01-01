#pragma once

#ifdef JSM_VULKAN
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "render/xenos_renderer_vk.h"

// The Xbox 360 renderer's shader packs and saved pipeline caches.
//
// A Vulkan pipeline is built the first time a draw needs it, and the draw waits for it: on MoltenVK
// tens of milliseconds, a stutter. A game's shader pack (xenos-shader-pack.bin in its folder) keeps
// what made each pipeline it drew with, on any device: the Xenos shaders' words and the state a
// pipeline bakes in (xenos_renderer::recipe), never a device's handles. As the renderer starts,
// compile threads build them all again, in the order the game first drew with them: a driver or
// emulator update only means they are built again, and a pack works on another machine. A draw takes
// theirs (waiting where one is half built) and builds what they have not reached; what the pack
// lacks is added, and the pack written again a while after it grows, and at the end.
//
// The driver's own pipeline caches are saved as well, per game and device in the user's cache folder,
// so the threads build quicker after the first run. MoltenVK compiles under a cache's lock, so there
// each compile thread has its own and the worker its own; elsewhere they share the worker's.
namespace X = XBOX360::XENOS;

namespace {
using clock_type = std::chrono::steady_clock;

u64 fnv(u64 h, const void *data, size_t bytes) {
    const auto *b = static_cast<const u8 *>(data);
    for (size_t i = 0; i < bytes; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

u64 nanoseconds(clock_type::duration d) {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
}

// The pack's file: this header, then its shaders (a word that is 1 for a pixel shader, a count of
// words, the words), then its recipes, all as the host stores them. A file that is anything else is
// not used, and the next save replaces it. A change to what a recipe means takes a new magic.
struct pack_header {
    char magic[8]{'X', 'E', 'N', 'O', 'S', 'P', '0', '5'};
    u32 shaders{}, recipes{};
    u64 check{}; // FNV-1a over the bytes after the header
};
static_assert(sizeof(pack_header) == 24);

// The driver's caches' file: this header, then each cache's data in turn (the worker's, then each
// compile thread's where they have their own).
constexpr u32 MAX_CACHES = 8;

struct cache_header {
    char magic[8]{'X', 'E', 'N', 'O', 'S', 'C', '0', '1'};
    u64 stamp{}; // xenos_renderer::translator_stamp
    u32 caches{}, unused{};
    u64 bytes[MAX_CACHES]{};
};

// Beside the driver's caches' file (its name and ".disc"): how many programs of the game's disc were compiled into them, and
// the size of the disc where all of it was read and compiled, so that it is not read at every start. (AMD's Windows driver keeps
// about 17 KB for a pipeline: the caches' size is allowed for these too, see open_pack.)
struct disc_mark {
    char magic[8]{'X', 'E', 'N', 'O', 'S', 'D', '0', '1'};
    u64 stamp{}; // xenos_renderer::translator_stamp
    u64 bytes{}, programs{};
};
} // namespace

struct xenos_renderer::shader_pack {
    std::string path, cache_path;
    std::mutex lock;
    std::condition_variable changed;
    // What the file holds: the shaders by load_shader's hash, in the order they came; the recipes.
    struct packed_shader {
        bool pixel{};
        std::vector<u32> words;
    };
    std::unordered_map<u64, packed_shader> shaders;
    std::unordered_map<u64, packed_shader> ahead_shaders; // of programs no draw has asked for (build_ahead): not the file's
    std::vector<u64> shader_order;
    std::vector<recipe> recipes;
    std::unordered_set<u64> known;
    bool dirty{};
    clock_type::time_point grew{};
    // Whether the driver's caches hold more than their file (a build of under 5 ms was found in a cache), and the bytes last read
    // or written.
    bool unsaved{};
    size_t caches_bytes{};
    bool waited{}; // the wait for the opening pack is over, what it built not written yet
    void fresh(clock_type::duration took) { unsaved |= took >= std::chrono::milliseconds(5); }
    // Whether the first thread writes now: the pack half a minute after it grew; the caches as soon as the wait before the game is
    // over, and then at the end alone. They had been written with the pack and at a clean end: an app told to end from Steam's
    // menu may have no time for one, and all that a first start after an update had built, a minute or more, was built again.
    // Never as the game runs: 33 MB written to a Steam Deck's own drive cost a pause of 65 to 82 ms about every other time (Rise
    // of the Tomb Raider's ridge; none on a RAM disk). What a machine killed in play loses is built behind the next start's bar.
    enum class due { NOTHING, PACK, CACHES };
    [[nodiscard]] due save_due() const {
        if (waited) return due::CACHES;
        return dirty && clock_type::now() - grew >= std::chrono::seconds(30) ? due::PACK : due::NOTHING;
    }
    // The compile threads': their jobs (a recipe's render pass and unblendable targets found on the
    // worker as the pack opened), each thread its share by key; the keys queued and not begun
    // (`pending`; a draw that takes one first builds it itself), begun, and built and not yet taken.
    struct job {
        recipe r;
        u64 key{};
        VkRenderPass pass{};
        u32 unblended{};
        bool ahead{}; // a batch's lookahead: a draw waits for it soon
        bool interp{}; // the shader interpreter's pipeline for the recipe's state (interp_recipe)
        bool opening{}; // one of those queued as the pack opened
        // The early twin of a recipe the pack also holds without the flag (EARLY_TESTS): its draws go on with that one
        // until this is built (pipeline()), so nothing ever waits for it. With fast_linking every whole pipeline: its draws go on
        // with the linked one. And the interpreter's states no pack or game named (open_pack): one a draw asks for stops being one.
        bool spare{};
        part which{WHOLE}; // or one of the recipe's halves (fast_linking), its key the half's
        bool general{}; // a half of a pair's general variant (stands_in)
        bool found{};   // an open half of a program found in memory that no draw has asked for (build_open_ahead)
        u64 scan{};     // the pass over the memory that found it; its top bit: a program too long for the interpreter (open_wish::is_long)
        bool likely{};  // its half for the likeliest target set: what the program's first draw most likely stands in with
        // What it is worth, among those draws wait for (weigh): the GPU time the interpreter spends on its draws a batch, over
        // the time it takes to build. And the last batch it was drawn in so.
        u64 weight{}, drawn{};
        bool form{};  // the vertex half of a program found in memory, its layout open (build_forms_ahead)
        bool warms{}; // built for the driver's cache alone, a program of the game's memory no draw has had (build_ahead); then let go
        clock_type::time_point asked{clock_type::now()};
        u64 pair{}; // (`owed` ones: pair_of)
        u8 asks{};  // the driver asked for it so often (ASKS at most: each is the hashing of its two modules)
        bool used{}; // a draw has asked for it, and a slower pipeline draws for it meanwhile (used_one)
        bool stageless{}; // a whole pipeline with no pixel stage (draws_pixels): its pixel program is not compiled with it
    };
    // The order of all compile work, on every host, said here and nowhere else. A thread that is free takes the first there is of
    // these, among the jobs it may take (any, where the threads share one driver cache; its own lane's, where each has its own):
    //  MISSING: a draw has no pipeline to draw with: the interpreter draws for it, or nothing does. Every thread takes these.
    //  SLOWER:  a draw's own pipeline, while a slower one draws for it: its program's general or open variant, its twin without
    //           early tests. Those on the screen first, by the GPU's time each would save (marks). One not drawn for
    //           NEEDED_BATCHES is another scene's, and counts with the rest until it is drawn again.
    //  OTHER:   what no draw has asked for: the programs found in memory, an earlier start's pipelines, twins.
    // The last two together are held to spare_limit threads while pictures come (spare_full), the second before the third: a
    // thread that compiles takes power the GPU then has not. A 15 W laptop of six cores, Rise of the Tomb Raider's first start,
    // pictures in its menu's 20 s, its film's 40 s and its ridge's 35 s: 447 to 493, 825 to 841 and 852 to 885 so, the GPU at
    // 962 MHz in the film; 490, 794 and 835 with two threads more for the second kind, the GPU at 762 MHz and the same 24 W.
    // With one thread and the second kind behind the third, as it was where pipelines are built whole, 365 to 375, 802 to 823
    // and 822 to 828: 730 pipelines of the menu's own waited 63 s behind the general variants of the programs found for the
    // next scene, its passes at 30.7 ms of the GPU a picture, 11.2 with them. With fast_linking the second kind had one thread
    // of its own beside spare_limit's, which took the found programs' halves when none of it was left: the same game's ridge
    // took a minute on a Steam Deck to replace its open variants, 27 pictures a second there and 30 at the next visit.
    enum class rank : u8 { MISSING, SLOWER, OTHER };
    static rank rank_of(const job &j) { return j.ahead && !j.spare ? rank::MISSING : j.used || j.ahead ? rank::SLOWER : rank::OTHER; }
    // What the threads took of each, how long those had stood, and (report) the rank::OTHER ones begun while one of a better
    // rank could have been: none, as run() takes them; a change there that breaks the order shows here.
    std::array<u64, 3> taken{}, stood_ns{}, stood_most{};
    u64 out_of_turn{};
    // Whole pipelines are built by their weight (else: the one drawn last first). Of a picture of Rise of the Tomb Raider drawn by the
    // interpreter alone ten programs took four fifths of the GPU's time, passes over the whole picture, 30 to 50 ms a draw; its
    // hundreds of objects next to none.
    bool weighed{};
    bool states_few{}; // (interp_dynamic: a few states for all draws, their smaller sizes worth the front)
    size_t warming{}; // those of the jobs that warm, not done yet
    // The game's disc (disc_mark): the size of one read through before the machine started, at this start (disc_read_bytes) or at
    // an earlier one (disc_marked, with as many programs compiled then); what the file holds now.
    u64 disc_read_bytes{}, disc_marked{}, disc_programs_before{}, disc_written_bytes{}, disc_written_programs{};
    u64 warmed{}, warm_ns{};
    size_t found_waiting{}; // those not begun
    u64 found_scan{};       // the last pass one of them is of, and how many of that pass's
    size_t found_newest{};
    size_t forms_waiting{};
    void found_left(const job &j) {
        if (j.found) --found_waiting, found_newest -= j.scan == found_scan;
        if (j.form) --forms_waiting;
    }
    // The threads on spare jobs now, and how many may be at once (0: any number). A pack of before the early tests gets a
    // twin for nearly every recipe at its first opening, minutes of compiling; on a host with few cores the threads doing
    // that took the emulation's cores and its power with them (a Steam Deck, four cores at 15 W: the first 90 s of that
    // start at 10-26 pictures a second where a warm one shows 50-60, the game's loading 25 s longer; with one thread on
    // them the pictures as warm, the loading 5-10 s longer, the twins done after four and a half minutes and the game's
    // rate in play the same while they compiled; with two the loading was 15-20 s longer).
    u32 spare_running{}, spare_limit{};
    // While the game loads (no scene drawn for LOADING_AFTER, note_scene) there is time for more of them, and what they build then
    // no draw of its next scene is interpreted for: SPARE_LOADING.
    // (Where pipelines are built whole, all six threads: 17.7 s of pauses in a first start of Rise of the Tomb Raider for 18.7.)
    static constexpr u32 SPARE_LOADING = 3, SPARE_LOADING_WHOLE = 6;
    u32 spare_loading{SPARE_LOADING};
    static constexpr auto LOADING_AFTER = std::chrono::milliseconds(500);
    std::atomic<i64> scene_at{}; // (steady_clock's nanoseconds)
    [[nodiscard]] bool spare_full() const {
        const u32 running = spare_running + needed_running;
        if (!spare_limit || running < spare_limit) return false;
        return running >= spare_loading ||
               clock_type::now().time_since_epoch() - std::chrono::nanoseconds(scene_at.load(std::memory_order_relaxed)) < LOADING_AFTER;
    }
    // The whole pipelines draws asked for, slower ones drawing for them until they are built (rank::SLOWER): the last of `queues`,
    // one for all lanes, where the threads share a cache and draws say what they draw with (open_drawn: open variants with
    // fast_linking; where pipelines are built whole, general variants and twins without early tests). They stood behind the halves
    // of the programs found in memory, thousands of them after a loading, and Rise of the Tomb Raider's menu stayed at 24 pictures a
    // second on a Steam Deck for as long as its player looked at it, the GPU busy all the time: with their own it has a third to
    // spare. Every thread takes from here before any rank::OTHER job, the one missed most (marks, next_slower).
    size_t owed{~size_t{0}};
    // Those of them the driver may have compiled: with the two programs of a pipeline built before, in other state, much of which
    // no compiled shader depends on. It is asked for each as it is queued and as a pipeline of its pair is built, on the condition
    // that nothing has to be compiled; what it has comes back in 0.1 ms, the rest stays where it was. In a first start of Rise of
    // the Tomb Raider 1,000 of the 2,400 took no time to build, and had stood in the queue for 2 to 8 s (a tenth for over 30),
    // open variants drawing for them at twice the GPU's time.
    bool asks_driver{};
    std::unordered_set<u64> pairs_built;
    std::deque<u64> to_ask; // their keys
    static constexpr u8 ASKS = 4;
    u64 asked_driver{}, had{}, ask_ns{}, had_wait_ns{};
    static u64 pair_of(const recipe &r) {
        return module_key(r.vs, 0, xenos_shader_generator::NO_PARAM_GEN, (r.prim == 8 ? VERTEX_RECTANGLES : 0) | (r.depth_export & GUARDS_KNOWN), {}, r.vs_guards) * 31 ^
               module_key(r.ps, r.interpolators, r.param_gen, r.depth_export, r.fetches, r.ps_guards);
    }
    void owed_one(job j) {
        j.used = true;
        if (asks_driver) {
            j.pair = pair_of(j.r);
            if (pairs_built.contains(j.pair)) to_ask.push_back(j.key);
        }
        queues[owed].push_back(std::move(j));
    }
    // A whole pipeline is built: the owed ones of its pair are asked for (again).
    void pair_built(const recipe &r) {
        if (!asks_driver) return;
        const u64 pair = pair_of(r);
        pairs_built.insert(pair);
        for (const job &j : queues[owed])
            if (j.pair == pair && j.asks < ASKS) to_ask.push_back(j.key);
    }
    std::unordered_map<u64, needed_mark> marks; // by key; kept, as linked_one points here
    std::atomic<u64> batch_now{};
    u32 needed_running{}, needed_limit{}; // the threads on rank::SLOWER jobs now; XBOX360_PIPELINE_NEEDED=n (a test's): n at most
    static constexpr u64 NEEDED_BATCHES = 200; // (some 2 s) not drawn for so long: another scene's
    // The one of them to build next: the most of the GPU's time for its own. queues[owed].size(): none is on the screen.
    [[nodiscard]] size_t most_needed() {
        std::deque<job> &q = queues[owed];
        std::erase_if(q, [&](const job &j) { return !pending.count(j.key); });
        const u64 now = batch_now.load(std::memory_order_relaxed);
        size_t best = q.size();
        u64 most = 0;
        for (size_t n = 0; n < q.size(); ++n) {
            const auto m = marks.find(q[n].key);
            if (m == marks.end() || m->second.batch.load(std::memory_order_relaxed) + NEEDED_BATCHES < now) continue;
            if (weighed && std::ranges::any_of(programs_of(q[n]), [&](u64 key) { return key && compiling.contains(key); })) continue; // (next_weighed)
            const u64 weight = weight_of(q[n].r, std::max(m->second.cost.load(std::memory_order_relaxed), m->second.before.load(std::memory_order_relaxed)));
            if (weight > most) best = n, most = weight;
        }
        return best;
    }
    // One the opening pack queued, drawn with an open variant now: to the others.
    void owe(u64 key) {
        if (owed >= queues.size() || !marks.try_emplace(key).second) return;
        for (size_t k = 0; k < owed; ++k)
            for (auto j = queues[k].begin(); j != queues[k].end(); ++j)
                if (j->key == key && j->which == WHOLE && !j->interp && !j->ahead) {
                    opened_one(*j), j->opening = false;
                    owed_one(*j);
                    queues[k].erase(j);
                    return;
                }
    }
    // A draw's own pipeline, a slower one drawing for it: to the queue all lanes share, or in its lane before all of rank::OTHER.
    void used_one(job j) {
        if (owed < queues.size()) return owed_one(std::move(j));
        j.used = true;
        auto &queue = queue_of(j.key, false);
        queue.insert(std::ranges::find_if(queue, [](const job &other) { return rank_of(other) == rank::OTHER; }), std::move(j));
    }
    // A spare job a draw now has nothing but the interpreter for (a pair's general variant, pack_general): rank::MISSING, by its weight.
    void missed(u64 key, u64 weight, u64 batch) {
        auto &queue = queue_with(key, false);
        const auto it = std::find_if(queue.begin(), queue.end(), [&](const job &j) { return j.key == key; });
        if (it == queue.end() || !it->spare || it->ahead) return;
        job j = *it;
        j.ahead = true, j.spare = false, j.weight = weight, j.drawn = batch;
        queue.erase(it);
        put(queue, j, place::FRONT);
        changed.notify_all();
    }
    std::vector<std::deque<job>> queues;
    // The compile threads' lanes, by key (`lanes` of them); after them, with the interpreter on, one of
    // the interpreter's states alone (few, ~1 ms each once Metal has compiled them), so a draw waits
    // for one a moment rather than behind ~1 s builds of translated pipelines.
    size_t lanes{};
    std::deque<job> &queue_of(u64 key, bool interp) { return interp ? queues[lanes] : queues[key % lanes]; }
    // The lane a job not begun waits in (the interpreter's states of an opening pack go to every lane).
    std::deque<job> &queue_with(u64 key, bool interp) {
        for (auto &q : queues)
            if (std::any_of(q.begin(), q.end(), [&](const job &j) { return j.key == key; })) return q;
        return queue_of(key, interp);
    }
    u32 interp_waiting{}; // the interpreter's states queued as the pack opened, not built yet
    // Jobs begun elsewhere (a draw built its own; one the driver had) leave their queue's front.
    void drop_begun() {
        for (auto &q : queues)
            while (!q.empty() && !pending.count(q.front().key)) q.pop_front();
    }
    // rank::MISSING at a lane's front (put, forward): this thread's own, or any lane's where all share one cache (a pipeline's driver
    // cache is its thread's else). None: queues.size().
    size_t next_missing(size_t which) const {
        const auto first = [&](size_t k) { return k != owed && !queues[k].empty() && rank_of(queues[k].front()) == rank::MISSING; };
        if (first(which)) return which;
        for (size_t k = 0; shared_cache && k < queues.size(); ++k)
            if (first(k)) return k;
        return queues.size();
    }
    // rank::SLOWER: of the queue all lanes share, the one on the screen that costs the GPU most; without that queue, the first in
    // the lanes this thread takes from, where they stand before all of rank::OTHER (used_one, forward). None of a program another
    // thread compiles this moment (next_weighed).
    bool next_slower(size_t which, size_t &from, size_t &at) {
        if ((needed_limit && needed_running >= needed_limit) || (!hurry && spare_full())) return false;
        if (owed < queues.size()) {
            from = owed, at = most_needed();
            return at < queues[owed].size();
        }
        const auto free_now = [&](const job &j) {
            return !weighed || std::ranges::none_of(programs_of(j), [&](u64 key) { return key && compiling.contains(key); });
        };
        for (size_t k = shared_cache ? 0 : which, end = shared_cache ? queues.size() : which + 1; k < end; ++k)
            for (size_t n = 0; n < queues[k].size() && (queues[k][n].interp || rank_of(queues[k][n]) != rank::OTHER); ++n)
                if (const job &j = queues[k][n]; rank_of(j) == rank::SLOWER && pending.count(j.key) && free_now(j)) {
                    from = k, at = n;
                    return true;
                }
        return false;
    }
    // rank::OTHER: the queue to take the next from. A program found in memory first, where those are compiled for the driver's cache
    // alone (warm_ahead); then this thread's own, or, where all share one cache, the longest: with a queue each by the keys, a few
    // slow shaders held theirs while the other threads ran dry (three of seven busy, over a game's list). The pipelines of
    // rank::SLOWER on no screen now (most_needed) behind all others. None: queues.size().
    size_t next_other(size_t which) {
        if (weighed && shared_cache)
            for (size_t k = 0; k < queues.size(); ++k)
                if (!queues[k].empty() && queues[k].front().warms) return k;
        if (!shared_cache) return queues[which].empty() ? queues.size() : which;
        size_t longest = queues.size();
        for (size_t k = 0; k < queues.size(); ++k) {
            if (queues[k].empty() || k == owed) continue;
            if (longest == queues.size() || queues[k].size() > queues[longest].size()) longest = k;
        }
        if (queues[which].empty() && longest == queues.size() && owed < queues.size() && !queues[owed].empty()) return owed;
        const size_t next = queues[which].empty() ? longest : which;
        // The interpreter's states nobody asked for (left by a start that did not wait) behind the halves of the programs found in
        // memory: theirs is the longest queue, and the one thread for spare jobs was on them nearly all the time.
        if (next < queues.size() && queues[next].front().interp && queues[next].front().spare)
            for (size_t k = 0; k < queues.size(); ++k)
                if (!queues[k].empty() && queues[k].front().found) return k;
        return next;
    }
    // The programs a thread compiles for the first time now, and those that have been, by the module of each (whole pipelines'): another
    // pipeline with one of them waits for its code and is some ms then. The same program for three states of a new scene, on three
    // threads at once, was compiled three times: 64 of 196 s of work in a first start of Rise of the Tomb Raider.
    std::unordered_set<u64> compiling, compiled;
    // A pixel program's code as the driver has it: by its module, the targets it writes, each one's group of formats and its
    // write mask (export_group). And the general variants queued whose two programs it has so (xenos_renderer::pack_settle).
    std::unordered_set<u64> compiled_for, quick;
    static constexpr u64 QUICK = ~u64{}; // such a job's weight: before all others a draw has nothing for
    // Threads kept for those: some ms each, and their batch waits for them, while the other threads are on compiles of hundreds
    // of ms. (The first batch of Rise of the Tomb Raider's opening film asked for 41: all seven threads were on jobs of 270 to
    // 530 ms, the first of the 41 was begun 56 ms later, and the batch was the interpreter's, a pause of 0.8 s.) From the first
    // such job on, while the game loads as well: a scene's first picture comes out of a loading screen, when every thread not kept
    // is on a draw's replacement (SPARE_LOADING_WHOLE). (With one thread kept while it loaded, the first batch of that film
    // waited 262 ms for 44 of them, the next 198 ms for 41.) Not while the machine waits for the threads (hurry).
    // XBOX360_QUICK_THREADS=n (a test's): n of them, 0 none.
    u32 quick_threads{};
    bool quick_seen{};
    [[nodiscard]] bool kept_for_quick(size_t which) const { return quick_seen && !hurry && which >= 1 && which <= quick_threads; }
    bool next_quick(size_t &from, size_t &at) const {
        for (size_t k = 0; k < queues.size(); ++k)
            for (size_t n = 0; n < queues[k].size() && queues[k][n].ahead; ++n)
                if (queues[k][n].weight == QUICK && pending.count(queues[k][n].key)) {
                    from = k, at = n;
                    return true;
                }
        return false;
    }
    static u64 code_of(const recipe &r) {
        u64 code = module_key(r.ps, r.interpolators, r.param_gen, r.depth_export, r.fetches, r.ps_guards);
        for (u32 i = 0; i < 4; ++i) code = (code ^ (r.color[i] ? export_group(r.color[i]) << 4 | ((r.mask >> 4 * i) & 0xf) : 0)) * 0x100000001b3ull;
        return code | 1;
    }
    static std::array<u64, 2> programs_of(const job &j) {
        if (j.which != WHOLE) return {};
        const recipe &r = j.r;
        // (No pixel stage: the vertex program's code with nothing behind it, one of its own; and no pixel program's.)
        if (j.stageless && !j.interp) return {0, r.vs ? module_key(r.vs, r.prim == 8, 2, r.depth_export & GUARDS_KNOWN, {}, r.vs_guards) : 0};
        // The interpreter's: its vertex shader's size, and its pixel shader's with what that is compiled for.
        if (j.interp) {
            u64 pixel = 0xcbf29ce484222325ull;
            for (const u32 v : {r.param_gen, r.depth_export, export_group(r.color[0]), export_group(r.color[1]), export_group(r.color[2]), export_group(r.color[3])}) pixel = (pixel ^ v) * 0x100000001b3ull;
            return {u64{0x56530000u} << 32 | (r.prim == 8 ? 8 : r.interpolators) + 1, pixel | 1};
        }
        return {r.ps ? module_key(r.ps, r.interpolators, r.param_gen, r.depth_export, r.fetches, r.ps_guards) : 0,
                // (Beside a pixel program that reads every interpolator, INPUTS_KEPT, it is one code; beside others, theirs each.)
                r.vs ? module_key(r.vs, r.prim == 8, r.depth_export & INPUTS_KEPT ? 1 : 0, r.depth_export & GUARDS_KNOWN, {}, r.vs_guards)
                     : r.ps ? mixed_vertex(r.prim == 8) : 0};
    }
    // The interpreter's vertex stage beside a general variant's pixel program (xenos_renderer::general_mixed): one code, or the
    // rectangles' one.
    static u64 mixed_vertex(bool rectangles) { return u64{0x56534d58u} << 32 | (rectangles ? 9 : 1); }
    // The job of most weight that draws wait for and no other thread is on a program of. WAIT: there are some, all such.
    enum class pick : u8 { NONE, TAKE, WAIT };
    pick next_weighed(size_t which, size_t &from, size_t &at) const {
        const job *best = nullptr;
        bool any = false;
        for (size_t k = 0; k < queues.size(); ++k)
            for (size_t n = 0; n < queues[k].size() && queues[k][n].ahead; ++n) {
                const job &j = queues[k][n];
                if (!pending.count(j.key)) continue;
                any = true;
                if (best && (j.weight < best->weight || (j.weight == best->weight && k != which))) break;
                if (std::ranges::any_of(programs_of(j), [&](u64 key) { return key && compiling.contains(key); })) continue;
                best = &j, from = k, at = n;
                break;
            }
        return best ? pick::TAKE : any ? pick::WAIT : pick::NONE;
    }
    // The same of those the machine waits for before it starts (interp_waiting), in their order.
    pick next_opening(size_t &from, size_t &at) const {
        bool any = false;
        for (size_t k = 0; k < queues.size(); ++k)
            for (size_t n = 0; n < queues[k].size(); ++n) {
                const job &j = queues[k][n];
                if (!j.opening || !j.interp || !pending.contains(j.key)) continue;
                any = true;
                if (std::ranges::any_of(programs_of(j), [&](u64 key) { return key && compiling.contains(key); })) continue;
                from = k, at = n;
                return pick::TAKE;
            }
        return any ? pick::WAIT : pick::NONE;
    }
    bool shared_cache{}; // every thread's caches[] is the one
    // How many warm jobs' pipelines go into that one cache; those past it are left to the driver's own, as where each thread
    // has a cache to itself. AMD's Windows driver keeps some 29 KB for a pipeline there (47 MB for 1,648, 568 MB for the 21,000
    // of a first start of Rise of the Tomb Raider with its disc's programs), all of it read at every start and written at the
    // end: Mirror's Edge's disc holds 22,187 programs, 43,641 such pipelines.
    static constexpr u32 WARM_CACHED_MOST = 16384;
    std::atomic<u32> warm_cached{};
    std::unordered_set<u64> pending, building;
    // What a draw stands still for this moment (linked_waited): looked for by every thread as it takes its next job, whichever lane it
    // is in and whatever is in front of it there.
    std::vector<u64> wanted;
    bool take_wanted(size_t &from, size_t &at) const {
        for (const u64 key : wanted)
            if (pending.count(key))
                for (from = 0; from < queues.size(); ++from)
                    for (at = 0; at < queues[from].size(); ++at)
                        if (queues[from][at].key == key) return true;
        return false;
    }
    std::unordered_map<u64, VkPipeline> built;
    // The halves built, kept for every pipeline that holds them (null: being built, queued, or failed).
    std::unordered_map<u64, VkPipeline> halves;
    std::atomic<u64> builds{}; // whole ones built, a count read without the lock
    size_t halves_opening{};   // of those queued as the pack opened, not built yet
    size_t whole_opening{};    // the same of the whole pipelines, with fast_linking
    size_t general_opening{};  // and of the halves of general variants (stands_in)
    size_t exports_opening{};  // and of the memory exports' (EXPORT): waited for in either order, nothing stands in for one
    // And of the halves of programs found while a frontend held the machine (the disc's, with open states: build_open_ahead,
    // build_forms_ahead): built behind the progress bar, as the whole pipelines' are (warm_ahead). And those built so.
    size_t found_opening{};
    u64 found_built{};
    u64 halves_built{}, halves_failed{}, half_ns{};
    u64 exports_built{}, export_ns{}; // the memory exports' (EXPORT)
    std::unordered_map<u64, VkShaderModule> modules; // the threads'
    std::vector<std::thread> threads;
    std::vector<VkPipelineCache> caches; // the threads' (the worker's where they share it)
    // The one a thread builds into. The interpreter's queue has a thread past the lanes', which takes the other lanes' jobs where they
    // share their cache: into that one as well, or what it built was in no file and built again at the next start.
    VkPipelineCache cache_for(size_t which) const {
        return which < caches.size() ? caches[which] : shared_cache && !caches.empty() ? caches.front() : VK_NULL_HANDLE;
    }
    bool stopping{};
    // The driver caches' saved parts, each read by a thread of its own as the pack opens. MoltenVK compiles every shader of
    // a part as it makes the cache (2026-12-16: over a minute, for a game whose shaders macOS had not compiled for this app),
    // and the window's thread had made them all, one after another, showing nothing. The compile threads begin once all are
    // in. `skipped`: one was not read (closed first), so the file is not written over.
    std::vector<std::thread> loaders;
    u32 parts_left{};
    u64 part_bytes{}, part_bytes_done{};
    bool skipped{};
    size_t opened_with{}; // jobs queued as the pack opened
    bool hurry{};         // the machine waits for them: on the faster cores
    // What the threads did: pipelines built, failed; when they began, the last finished.
    u64 thread_builds{}, thread_failures{}, thread_ns{};
    clock_type::time_point began{}, finished{};
    bool report{};

    // `states_only`: a thread for the interpreter's states alone. The one that has them first builds the draws' pipelines too when
    // it has none, and was in the middle of one (100-300 ms) as a new scene's first draw stood waiting for its state.
    void run(const xenos_renderer &renderer, size_t which, bool states_only = false);
    // A job draws wait for soon: at its queue's front, or behind those already there for that; among those by its weight.
    static void put(std::deque<job> &queue, const job &j, place where) {
        queue.insert(std::find_if(queue.begin(), queue.end(), [&](const job &other) {
            return !other.ahead || (where == place::BEHIND ? other.weight < j.weight : other.weight <= j.weight);
        }), j);
    }
    // A pipeline's weight for so much of the interpreter's time a batch: a program of 200 words takes AMD's Windows driver some
    // 0.15 s, one of 2,500 1.6 s.
    u64 weight_of(const recipe &r, u64 cost) const {
        const auto words = [&](u64 hash) { const auto s = shaders.find(hash); return s == shaders.end() ? size_t{200} : s->second.words.size(); };
        return cost / (50 + words(r.ps) * 5 / 8 + words(r.vs) / 4) + 1;
    }
    // After a batch: the weights of those its draws were interpreted for (`costs`, by key), in order again. One not drawn for a while
    // (another scene's) weighs nothing.
    void weigh(const std::unordered_map<u64, u64> &costs, u64 batch) {
        for (auto &queue : queues) {
            bool moved = false;
            for (job &j : queue) {
                if (!j.ahead) break;
                if (j.interp || j.which == EXPORT) continue;
                const auto c = costs.find(j.key);
                const u64 now = c != costs.end() ? weight_of(j.r, c->second) : batch - j.drawn > 100 ? 0 : j.weight;
                if (c != costs.end()) j.drawn = batch;
                moved |= now != j.weight;
                j.weight = now;
            }
            if (moved)
                std::stable_sort(queue.begin(), queue.end(), [](const job &a, const job &b) { return a.ahead != b.ahead ? a.ahead : a.ahead && a.weight > b.weight; });
        }
    }
    // A job not begun that a draw asks for, or the batch's lookahead (`soon`: where it is not wanted already): to its lane's
    // front, on the faster cores. One of the interpreter's states is no spare job from then on.
    void forward(u64 key, bool interp, bool soon = false, place where = place::FRONT) {
        auto &queue = queue_with(key, interp);
        const auto it = std::find_if(queue.begin(), queue.end(), [&](const job &j) { return j.key == key; });
        if (weighed && it != queue.end() && it->spare && !it->interp) return; // (another draws for it: general_first, the early twins)
        if (it == queue.end() || (it == queue.begin() && !it->interp) || (it->ahead && !it->spare && (soon || weighed || it == queue.begin()))) return;
        job j = *it;
        j.ahead = true;
        if (j.interp) {
            j.spare = false;
            if (states_few || !(j.r.interpolators || j.r.param_gen)) j.weight = ~u64{0}; // (some ms, for every draw of its state)
        }
        queue.erase(it);
        put(queue, j, where);
        changed.notify_all();
    }
    // One of the jobs queued as the pack opened is done with, built or not (the interpreter's states have a count of their own).
    void opened_one(const job &j) {
        if (!j.opening || j.interp) return;
        size_t &left = j.found || j.form ? found_opening : j.which == WHOLE ? whole_opening : j.which == EXPORT ? exports_opening : j.general ? general_opening : halves_opening;
        if (left) --left;
    }
    // A recipe's own half that no draw has asked for.
    static bool own_half(const job &j) { return (j.which == VERTEX_HALF || j.which == PIXEL_HALF) && !j.general && !j.ahead && !j.found && !j.form; }
    bool easy{};      // (arrange)
    u32 easy_asks{};
    // A draw found a half of its pipeline missing (pack_half), one not asked for before.
    void half_asked() {
        if (!easy || ++easy_asks < 8) return;
        easy = false;
        for (auto &q : queues)
            for (job &j : q)
                if (own_half(j)) j.spare = false;
        changed.notify_all();
    }
    // With fast_linking, the order of what an opening pack still has to build. `whole_first` (a frontend holds the machine): the
    // memory exports, the whole pipelines, which need no halves, and the general variants' halves. Else (the machine starts before
    // all is built: "Start now"): the halves of every recipe without its whole pipeline in front, as its draws would wait for them,
    // and the others' let go. Those are spare jobs at first (`easy`): on every thread they had the console's boot animation down to
    // ten pictures a second on a Steam Deck. Its own pipelines are the first of every pack (60 to 80 in fourteen games', a second
    // or two of building), so the first draws that find none are the game's: from then on they are on every thread.
    void arrange(bool whole_first) {
        std::unordered_set<u64> wanted;
        easy = !whole_first, easy_asks = 0;
        if (!whole_first) {
            for (const auto &q : queues)
                for (const job &j : q)
                    if (j.which == WHOLE && !j.interp && pending.count(j.key)) wanted.insert({part_key(j.r, VERTEX_HALF), part_key(j.r, PIXEL_HALF)});
            drop_halves(&wanted);
            for (auto &q : queues)
                for (job &j : q)
                    if (own_half(j) || (j.general && !j.ahead)) j.spare = true;
        }
        const auto rank = [&](const job &j) {
            if (j.ahead || j.which == EXPORT || (j.interp && j.opening)) return 0;
            if (whole_first) return j.which == WHOLE && j.opening ? 1 : j.general ? 2 : 3;
            return wanted.count(j.key) ? 1 : j.general ? 2 : 3;
        };
        for (auto &q : queues) std::stable_sort(q.begin(), q.end(), [&](const job &a, const job &b) { return rank(a) < rank(b); });
    }
    // Every whole pipeline of the pack is built: the recipes' own halves not begun are let go. A new recipe that shares both of its
    // halves with a known one is a variant of a known pair, whose general variant is there: by eleven games' lists not one more
    // draw would have waited without them. On a Steam Deck they were 246 s of work behind Rise of the Tomb Raider, and no draw used one.
    // `but`: those kept.
    void drop_halves(const std::unordered_set<u64> *but = nullptr) {
        for (auto &q : queues)
            std::erase_if(q, [&](const job &j) {
                if (!own_half(j) || (but && but->count(j.key)) || !pending.erase(j.key)) return false;
                halves.erase(j.key); // (asked for again where a draw wants it: pack_half)
                return true;
            });
        halves_opening = 0;
    }
    // A state of the interpreter's not begun, in any lane. Not one of a smaller size where each may be a compile of 100 to 200 ms: a
    // draw would wait behind it for the large one, 2 ms, that this thread is there for.
    bool next_state(size_t &from, size_t &at) const {
        for (from = 0; from < queues.size(); ++from)
            for (at = 0; at < queues[from].size(); ++at)
                if (const job &j = queues[from][at]; j.interp && (states_few || !(j.r.interpolators || j.r.param_gen)) && pending.count(j.key)) return true;
        return false;
    }
    // `own`: whether the module is not kept with the others, the caller's to destroy.
    VkShaderModule module_for(const xenos_renderer &renderer, u64 hash, u32 interpolators, u32 param_gen, u32 depth_export, const fetch_codes &fetches, u64 guards, bool *own = nullptr);
    // The file's bytes, or nothing while it is unchanged; under the lock.
    std::vector<u8> contents();
    void save(VkDevice device, VkPipelineCache worker_cache, u64 stamp, bool caches_too);
};
#endif
