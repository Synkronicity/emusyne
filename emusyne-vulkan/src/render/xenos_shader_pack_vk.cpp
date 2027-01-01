#include "render/xenos_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <new>
#include <numeric>
#include <set>
#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>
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

#include "helpers/test_env.h"
#include "helpers/wall_stamp.h"
#include "render/vk_context.h"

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

std::string cache_folder() {
    std::string base;
#if defined(_WIN32)
    if (const char *local = std::getenv("LOCALAPPDATA")) base = std::string(local) + "\\emusyne\\cache";
#elif defined(__APPLE__)
    if (const char *home = std::getenv("HOME")) base = std::string(home) + "/Library/Caches/emusyne";
#else
    if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) base = std::string(xdg) + "/emusyne";
    else if (const char *home = std::getenv("HOME")) base = std::string(home) + "/.cache/emusyne";
#endif
    return base;
}

bool read_file(const std::string &path, std::vector<u8> &out) {
    out.clear();
    FILE *file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    std::fseek(file, 0, SEEK_END);
    const long size = std::ftell(file);
    std::fseek(file, 0, SEEK_SET);
    if (size > 0) {
        out.resize(static_cast<size_t>(size));
        if (std::fread(out.data(), 1, out.size(), file) != out.size()) out.clear();
    }
    std::fclose(file);
    return !out.empty();
}

// Whole, or not at all: written beside, then renamed over it.
void write_file(const std::string &path, const std::vector<u8> &data) {
    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ignored);
    const std::string partial = path + ".part";
    FILE *file = std::fopen(partial.c_str(), "wb");
    if (!file) return;
    const bool written = std::fwrite(data.data(), 1, data.size(), file) == data.size();
    if (std::fclose(file) == 0 && written) std::filesystem::rename(partial, path, ignored);
    else ignored = std::make_error_code(std::errc::io_error);
    if (ignored) std::remove(partial.c_str());
}

// A cache's bytes behind what `data` holds. Not where there is no memory for them (asked for first in a way that can say no:
// the cache of the 43,641 pipelines compiled from Mirror's Edge's disc was 1.06 GB, and the program ended at this point).
bool cache_append(VkDevice device, VkPipelineCache cache, std::vector<u8> &data) {
    if (!cache) return true;
    const size_t before = data.size();
    VkResult result = VK_INCOMPLETE;
    for (int tries = 0; tries < 3 && result == VK_INCOMPLETE; ++tries) {
        size_t size = 0;
        if (vkGetPipelineCacheData(device, cache, &size, nullptr) != VK_SUCCESS) return false;
        const size_t room = before + size + size / 8;
        if (room > data.capacity()) {
            if (const std::unique_ptr<u8[]> probe(new (std::nothrow) u8[room]); !probe) {
                std::fprintf(stderr, "[xenos] no memory for the driver's caches (%.0f MB): not written\n", static_cast<double>(room) / 1e6);
                return false;
            }
            data.reserve(room);
        }
        data.resize(room);
        size = room - before;
        result = vkGetPipelineCacheData(device, cache, &size, data.data() + before);
        data.resize(before + size);
    }
    return result == VK_SUCCESS;
}
bool cache_data(VkDevice device, VkPipelineCache cache, std::vector<u8> &data) {
    data.clear();
    return cache_append(device, cache, data);
}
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

std::vector<u8> xenos_renderer::shader_pack::contents() {
    std::vector<u8> data(sizeof(pack_header));
    pack_header header;
    header.shaders = static_cast<u32>(shader_order.size());
    header.recipes = static_cast<u32>(recipes.size());
    const auto put = [&](const void *bytes, size_t n) {
        const auto *b = static_cast<const u8 *>(bytes);
        data.insert(data.end(), b, b + n);
    };
    for (const u64 hash : shader_order) {
        const packed_shader &s = shaders.at(hash);
        const u32 head[2] = {s.pixel ? 1u : 0u, static_cast<u32>(s.words.size())};
        put(head, sizeof head);
        put(s.words.data(), s.words.size() * 4);
    }
    put(recipes.data(), recipes.size() * sizeof(recipe));
    header.check = fnv(0xcbf29ce484222325ull, data.data() + sizeof header, data.size() - sizeof header);
    std::memcpy(data.data(), &header, sizeof header);
    return data;
}

void xenos_renderer::shader_pack::save(VkDevice device, VkPipelineCache worker_cache, u64 stamp, bool caches_too) {
    std::vector<u8> data;
    disc_mark mark;
    bool marks = false;
    {
        const std::lock_guard held(lock);
        if (dirty && !path.empty()) data = contents();
        dirty = false;
        if (caches_too) unsaved = waited = false;
        mark.stamp = stamp, mark.programs = std::max(disc_programs_before, warmed + found_built);
        mark.bytes = disc_marked ? disc_marked : warming || found_opening ? 0 : disc_read_bytes;
        marks = caches_too && (mark.bytes != disc_written_bytes || mark.programs != disc_written_programs);
    }
    if (!data.empty()) write_file(path, data);
    if (!caches_too || cache_path.empty()) return;
    const auto from = clock_type::now();
    cache_header header;
    header.stamp = stamp;
    std::vector<VkPipelineCache> all{worker_cache};
    for (const VkPipelineCache c : caches)
        if (c != worker_cache && all.size() < MAX_CACHES) all.push_back(c);
    header.caches = static_cast<u32>(all.size());
    std::vector<u8> out(sizeof header);
    for (size_t i = 0; i < all.size(); ++i) {
        const size_t before = out.size();
        if (!cache_append(device, all[i], out)) return;
        header.bytes[i] = out.size() - before;
    }
    std::memcpy(out.data(), &header, sizeof header);
    if (out.size() != caches_bytes) { // (a cache only grows)
        write_file(cache_path, out);
        caches_bytes = out.size();
        if (report)
            std::fprintf(stderr, "[xenos] the driver's caches written: %.1f MB in %.0f ms\n", static_cast<double>(out.size()) / 1e6,
                         std::chrono::duration<double, std::milli>(clock_type::now() - from).count());
    }
    // (After the caches: a mark without them would leave the disc unread and its programs to the game's draws.)
    if (!marks) return;
    std::vector<u8> marked(sizeof mark);
    std::memcpy(marked.data(), &mark, sizeof mark);
    write_file(cache_path + ".disc", marked);
    const std::lock_guard held(lock);
    disc_written_bytes = mark.bytes, disc_written_programs = mark.programs;
}

void xenos_renderer::open_pack() {
    const std::string folder = shader_pack_folder;
    if (folder.empty() || folder == "0") return;
    pack = std::make_shared<shader_pack>();
    shader_pack &p = *pack;
    p.report = test_env("XBOX360_PIPELINE_REPORT") != nullptr;
    p.path = (std::filesystem::path(folder) / "xenos-shader-pack.bin").string();

    // The pack: its shaders and recipes, where the file is whole.
    std::vector<u8> file;
    if (read_file(p.path, file) && file.size() >= sizeof(pack_header)) {
        pack_header header;
        std::memcpy(&header, file.data(), sizeof header);
        // A pack of before 2026-12-22 (01 to 03) names no fetch's conversion in its recipes, no bounds of what its shaders read, or
        // not the guards they are for:
        // its shaders are kept, the recipes made again.
        const bool older = !std::memcmp(header.magic, "XENOSP01", sizeof header.magic) || !std::memcmp(header.magic, "XENOSP02", sizeof header.magic) ||
                           !std::memcmp(header.magic, "XENOSP03", sizeof header.magic);
        // One of 04 is one of 05 that names no EARLY_TESTS.
        const bool current = !std::memcmp(header.magic, pack_header{}.magic, sizeof header.magic) || !std::memcmp(header.magic, "XENOSP04", sizeof header.magic);
        bool good = (older || current) &&
                    header.check == fnv(0xcbf29ce484222325ull, file.data() + sizeof header, file.size() - sizeof header);
        size_t at = sizeof header;
        for (u32 i = 0; good && i < header.shaders; ++i) {
            u32 head[2];
            if (file.size() - at < sizeof head) {
                good = false;
                break;
            }
            std::memcpy(head, file.data() + at, sizeof head);
            at += sizeof head;
            if ((file.size() - at) / 4 < head[1]) {
                good = false;
                break;
            }
            shader_pack::packed_shader s{head[0] != 0, std::vector<u32>(head[1])};
            std::memcpy(s.words.data(), file.data() + at, head[1] * 4u);
            at += head[1] * 4u;
            // load_shader's hash.
            u64 h = 0xcbf29ce484222325ull ^ s.pixel;
            for (const u32 w : s.words) h = (h ^ w) * 0x100000001b3ull;
            if (p.shaders.emplace(h, std::move(s)).second) p.shader_order.push_back(h);
        }
        if (good && older) {
        } else if (good && (file.size() - at) == size_t{header.recipes} * sizeof(recipe)) {
            p.recipes.resize(header.recipes);
            std::memcpy(p.recipes.data(), file.data() + at, file.size() - at);
            // (A pack from before CONSTANTS_ANY: a recipe that names something, but not that its constants are bounded.)
            for (recipe &r : p.recipes)
                if ((r.fetches[0] || (r.depth_export & NAMED)) && !(r.depth_export & (CONSTANTS_BOUNDED | CONSTANTS_ANY))) r.depth_export |= CONSTANTS_ANY, p.dirty = true;
            if (tests_early && std::none_of(p.recipes.begin(), p.recipes.end(), [](const recipe &r) { return r.depth_export & EARLY_TESTS; })) {
                // A pack made where the tests were not early (one of 04; a host or a run without them) names no EARLY_TESTS:
                // each recipe that could have it gets a twin with it and stays. Which of the two a draw takes is its alpha
                // test's to say (recipe_of), and no recipe records that test. The twins go behind them all: the driver's
                // cache holds the pipelines of the recipes as they are, so those are built in moments and draw for the
                // twins (pipeline()) while the driver compiles these, new to it, for minutes.
                std::unordered_map<u64, bool> kills;
                std::vector<recipe> twins;
                for (const recipe &r : p.recipes)
                    if (const auto shader = p.shaders.find(r.ps); shader != p.shaders.end()) {
                        const auto [known, first] = kills.try_emplace(r.ps, true);
                        if (first)
                            if (const auto parsed = X::parse_shader(true, shader->second.words); parsed->parsed) known->second = parsed->kills;
                        if (early_possible(r.depth_export, r.mode, known->second)) {
                            twins.push_back(r);
                            twins.back().depth_export |= EARLY_TESTS;
                        }
                    }
                if (!twins.empty()) p.recipes.insert(p.recipes.end(), twins.begin(), twins.end()), p.dirty = true, p.grew = clock_type::now();
            }
            for (const recipe &r : p.recipes) p.known.insert(r.key());
        } else {
            if (file.size()) std::fprintf(stderr, "xenos renderer: the shader pack %s is not one this build reads; a new one replaces it\n", p.path.c_str());
            p.shaders.clear();
            p.shader_order.clear();
        }
    }

    // The driver's caches: this game's on this device, made by this translator.
    const char *given = test_env("XBOX360_PIPELINE_CACHE");
    if (!given || std::strcmp(given, "0")) {
        if (given && *given) p.cache_path = given;
        else if (const std::string base = cache_folder(); !base.empty()) {
            char name[96];
            const VkPhysicalDeviceProperties &props = vk->props;
            std::snprintf(name, sizeof name, "xenos-pipelines-%08x-%04x-%04x-%02x%02x%02x%02x.bin",
                          static_cast<u32>(fnv(0xcbf29ce484222325ull, folder.data(), folder.size())), props.vendorID,
                          props.deviceID, props.pipelineCacheUUID[0], props.pipelineCacheUUID[1], props.pipelineCacheUUID[2],
                          props.pipelineCacheUUID[3]);
            p.cache_path = (std::filesystem::path(base) / name).string();
        }
    }
#if defined(__APPLE__)
    const bool own_caches = true;
#else
    const bool own_caches = false;
#endif
    const char *wanted = test_env("XBOX360_PIPELINE_THREADS");
    // Half the host's cores (two at least): a level's first pipelines come many at once (pack_ahead).
    const size_t threads = std::clamp<size_t>(wanted && *wanted ? std::strtoull(wanted, nullptr, 10)
                                                                : std::max<size_t>(2, std::thread::hardware_concurrency() / 2),
                                              1, MAX_CACHES - 1);
    std::vector<u8> cached, marked;
    cache_header ch;
    disc_mark mark;
    if (!p.cache_path.empty() && read_file(p.cache_path + ".disc", marked) && marked.size() == sizeof mark) {
        std::memcpy(&mark, marked.data(), sizeof mark);
        if (std::memcmp(mark.magic, disc_mark{}.magic, sizeof mark.magic) || mark.stamp != translator_stamp) mark = {};
    }
    bool cache_good = !p.cache_path.empty() && read_file(p.cache_path, cached) && cached.size() >= sizeof ch;
    if (cache_good) {
        std::memcpy(&ch, cached.data(), sizeof ch);
        u64 total = 0;
        for (u32 i = 0; i < MAX_CACHES; ++i) total += ch.bytes[i];
        cache_good = !std::memcmp(ch.magic, cache_header{}.magic, sizeof ch.magic) && ch.stamp == translator_stamp &&
                     ch.caches <= MAX_CACHES && total == cached.size() - sizeof ch;
        // Kept across builds (build_stamp), entries no longer used add up as the translator changes,
        // and MoltenVK reads them all at the start: past 128 MB, dropped and grown again. Elsewhere a pack's own
        // pipelines can need more than that (AMD's Windows driver keeps 17 KB for each, 123 MB for the 7,000 of Rise
        // of the Tomb Raider's first hour, and a cache dropped for its size grows to that size again): 64 KB for each.
        if (cache_good && cached.size() > (own_caches ? size_t{128} << 20 : std::max<size_t>(size_t{128} << 20, (p.recipes.size() + mark.programs) * (size_t{64} << 10)))) {
            std::fprintf(stderr, "[xenos] the driver caches have grown to %.0f MB: dropped, grown again from this run\n", cached.size() / 1048576.0);
            cache_good = false;
        }
    }
    // (Where the driver keeps what it compiled in a cache of its own, Metal, the mark stands without the file: it was dropped
    // for its size at every start, and the disc read again each time. The mark has the translator's stamp itself.)
    if (cache_good || own_caches) p.disc_marked = p.disc_written_bytes = mark.bytes, p.disc_programs_before = p.disc_written_programs = mark.programs;
    const size_t cached_bytes = cached.size();
    if (cache_good) p.caches_bytes = cached_bytes;
    struct span {
        size_t first{}, bytes{};
    };
    std::array<span, MAX_CACHES> spans{};
    if (cache_good) {
        size_t at = sizeof ch;
        for (u32 i = 0; i < ch.caches; ++i) {
            spans[i] = {at, static_cast<size_t>(ch.bytes[i])};
            at += spans[i].bytes;
        }
    }
    // The worker's cache, then each compile thread's where they have their own (wait_pack: until they are in).
    const u32 parts = own_caches ? static_cast<u32>(threads) + 1 : 1;
    p.caches.assign(threads, VK_NULL_HANDLE);
    p.parts_left = parts;
    for (u32 i = 0; i < parts; ++i) p.part_bytes += spans[i].bytes;
    const auto saved = std::make_shared<const std::vector<u8>>(std::move(cached));
    for (u32 i = 0; i < parts; ++i)
        p.loaders.emplace_back([pack = pack, this, saved, part = spans[i], i] {
#if defined(__APPLE__)
            pthread_setname_np("xenos-shader-cache");
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0); // the machine waits for them
#endif
            {
                const std::lock_guard held(pack->lock);
                if (pack->stopping) {
                    pack->skipped = true;
                    --pack->parts_left;
                    pack->changed.notify_all();
                    return;
                }
            }
            VkPipelineCacheCreateInfo create{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
            create.initialDataSize = part.bytes;
            create.pInitialData = part.bytes ? saved->data() + part.first : nullptr;
            VkPipelineCache cache{};
            if (vkCreatePipelineCache(device, &create, nullptr, &cache) != VK_SUCCESS) {
                create.initialDataSize = 0;
                create.pInitialData = nullptr;
                if (vkCreatePipelineCache(device, &create, nullptr, &cache) != VK_SUCCESS) cache = VK_NULL_HANDLE;
            }
            const std::lock_guard held(pack->lock);
            if (i) pack->caches[i - 1] = cache;
            else {
                pipeline_cache = cache;
                if (!own_caches) std::fill(pack->caches.begin(), pack->caches.end(), cache);
            }
            pack->part_bytes_done += part.bytes;
            --pack->parts_left;
            pack->changed.notify_all();
        });

    if (interp_mode && INTERP_BUILT_AHEAD) open_interp_cache();
    // The jobs, each recipe to a thread by its key: its render pass made here, before the worker runs.
    p.lanes = threads;
    if (const char *kept = test_env("XBOX360_QUICK_THREADS"); kept) p.quick_threads = static_cast<u32>(std::strtoul(kept, nullptr, 10));
    // (None where each thread has its own cache, and so its own lane: no other takes what stands in a kept one's. On an M4 two of
    // five were kept, and 500 pipelines of Rise of the Tomb Raider's menu stood there, the interpreter drawing for them.)
    else p.quick_threads = own_caches || !inputs_kept || threads < 3 ? 0 : threads < 5 ? 1 : threads < 7 ? 2 : 3;
    // XBOX360_PACK_WEIGHED=0 (tests'): the one drawn last first.
    p.weighed = interp_mode && !fast_linking && !(test_env("XBOX360_PACK_WEIGHED") && test_env("XBOX360_PACK_WEIGHED")[0] == '0');
    p.shared_cache = !own_caches;
    p.states_few = interp_dynamic;
    // The spare jobs' threads at once (shader_pack::spare_limit): one on a Linux host of eight logical processors or fewer,
    // any number elsewhere (Windows and macOS put those threads behind the emulation's by priority, and a host of twelve
    // showed no loss with all of them). XBOX360_PIPELINE_SPARE=n: that many (0: any number).
#if defined(__linux__)
    // (Two where draws say what they draw with, shader_pack::owed: the one thread their own pipelines had there beside this one.)
    p.spare_limit = std::thread::hardware_concurrency() <= 8 ? (fast_linking == 1 && open_states == 1 && interp_mode ? 2 : 1) : 0;
#elif defined(_WIN32)
    // (The general variants of the programs found in memory are such jobs, warm_ahead. A 15 W laptop of six cores drew at half
    // its GPU's rate while six threads compiled what no draw waited for.)
    p.spare_limit = general_first && std::thread::hardware_concurrency() <= 16 ? 1 : 0;
#endif
    if (const char *e = test_env("XBOX360_PIPELINE_SPARE"); e && *e) p.spare_limit = static_cast<u32>(std::strtoul(e, nullptr, 10));
    if (general_first) p.spare_loading = shader_pack::SPARE_LOADING_WHOLE;
    if (const char *e = test_env("XBOX360_SPARE_LOADING"); e && *e) p.spare_loading = static_cast<u32>(std::strtoul(e, nullptr, 10));
    p.queues.resize(threads + (interp_mode ? 1 : 0));
    if (const char *e = test_env("XBOX360_PIPELINE_NEEDED"); e && *e) p.needed_limit = static_cast<u32>(std::strtoul(e, nullptr, 10));
    // (shader_pack::owed: where a draw with a slower pipeline says so, open_drawn.)
    if (p.shared_cache && interp_mode && (fast_linking ? fast_linking == 1 && open_states == 1 : p.weighed)) p.owed = p.queues.size(), p.queues.emplace_back();
    // XBOX360_ASK_DRIVER=0 (a test's): each pipeline in its turn.
    p.asks_driver = p.owed < p.queues.size() && vk->pipeline_cache_control && !(test_env("XBOX360_ASK_DRIVER") && test_env("XBOX360_ASK_DRIVER")[0] == '0');
    size_t queued = 0;
    // First, the shader interpreter's pipelines for every state the game drew with (few: a draw's
    // shaders are not in them), so a draw whose own pipeline is still being built is drawn by it
    // from the start (the owner, 2026-12-11: "can we pre-build these?"). Metal compiles one per
    // colour format, blend, write mask and sample count the first time (~110 ms on an M4), ~1 ms
    // after (its own cache, kept across runs), as for states differing only in depth or cull.
    if (interp_mode)
        for (const recipe &r : p.recipes)
            if (!r.wire && interp_queue(interp_recipe(r), false)) ++interp_prebuilt;
    // Then every kind of state the games at hand drew with (xenos_interp_seed.inc, from the packs of 33 games; one state for each
    // kind of pipeline a device without dynamic state needs), so a game with no pack yet, or a new scene, finds its states built:
    // a list by whole states had held 50 of the 380 kinds, and a scene's first draw of a missing one stood 166 ms in play
    // (Dishonored's boat). Behind the pack's own on the interpreter's lane, a draw's own lookahead in front of both.
    // XBOX360_INTERP_SEED=1 or 0: on or off (by default where they are built ahead: every host now; on macOS a compile each at
    // the first start after the interpreter changed, ~1 ms each after, Metal's cache).
    static const bool seed_on = [] {
        const char *e = test_env("XBOX360_INTERP_SEED");
        return e ? *e != '0' : INTERP_BUILT_AHEAD;
    }();
    std::vector<recipe> seeded; // (their other sizes come behind: below)
    if (interp_mode && seed_on) {
        struct seed_state {
            u32 prim, mode, mask, depth, msaa, restart, depth_export;
            u32 blend[4], color[4];
        };
        static constexpr seed_state seeds[] = {
#include "render/xenos_interp_seed.inc"
        };
        // Without dynamic state (Metal) the whole list is waited for once (380 in ~8 s), and noted beside the cache: from then on
        // Metal has them (1 to 3 s for all), and a start waits for the game's own alone while these come in behind it, on one thread of
        // the slower cores. A game with none of its own yet waits for all: Dishonored's first pictures stood 150 ms for two.
        if (!interp_dynamic && !interp_cache_path.empty()) {
            interp_kinds = fnv(0xcbf29ce484222325ull ^ interp_stamp, seeds, sizeof seeds);
            std::vector<u8> noted;
            read_file(interp_cache_path + ".kinds", noted);
            interp_kinds_built = noted.size() == sizeof interp_kinds && !std::memcmp(noted.data(), &interp_kinds, sizeof interp_kinds);
        }
        for (const seed_state &s : seeds) {
            recipe r{};
            r.prim = s.prim, r.mode = s.mode, r.mask = s.mask, r.depth = s.depth, r.msaa = s.msaa, r.restart = s.restart;
            r.depth_export = s.depth_export;
            for (u32 i = 0; i < 4; ++i) r.blend[i] = s.blend[i], r.color[i] = s.color[i];
            if (interp_queue(interp_recipe(r), false)) ++interp_seeded;
            if (interp_dynamic) seeded.push_back(r);
        }
        // Gamma-corrected targets, held as linear 16-bit ones: newer than the packs the list was made from.
        if (interp_dynamic)
            for (u32 msaa = 0; msaa < 3; ++msaa) {
                recipe r{};
                r.prim = 4, r.msaa = msaa, r.color[0] = color_format(1);
                if (interp_queue(interp_recipe(r), false)) ++interp_seeded;
            }
    }
    // A long program the pack holds in two variants or more of one state will come in a third: its general one is made now, not
    // after the draw that waits for that (general_mode).
    std::unordered_map<u64, bool> long_ones;
    const auto is_long = [&](u64 hash) {
        const auto [at, fresh] = long_ones.try_emplace(hash, false);
        // (Three words a step, about: only those that may be are parsed.)
        if (const auto s = p.shaders.find(hash); fresh && s != p.shaders.end() && s->second.pixel && s->second.words.size() >= 3 * GENERAL_STEPS)
            if (const auto parsed = X::parse_shader(true, s->second.words); parsed->parsed && xenos_renderer::is_long(*parsed)) at->second = true;
        return at->second;
    };
    std::unordered_map<u64, u32> outputs;
    const auto outputs_in = [&](u64 hash) {
        const auto [at, fresh] = outputs.try_emplace(hash, 1);
        if (const auto s = p.shaders.find(hash); fresh && s != p.shaders.end() && s->second.pixel) at->second = outputs_of(*X::parse_shader(true, s->second.words));
        return at->second;
    };
    for (const recipe &r : p.recipes)
        if (open_states) note_targets(r, outputs_in(r.ps));
        else if (is_long(r.ps)) note_long_state(r, outputs_in(r.ps));
    if (general_mode() == 1 && !open_states) {
        std::unordered_map<u64, std::pair<recipe, u32>> variants;
        for (const recipe &r : p.recipes)
            if (!r.wire && (general_first || is_long(r.ps))) {
                const recipe any = general_whole(r);
                if (const u64 key = any.key(); key != r.key()) ++variants.try_emplace(key, any, 0u).first->second.second;
            }
        for (const auto &[key, v] : variants)
            if (v.second >= 2 && p.known.insert(key).second) p.recipes.push_back(v.first), p.dirty = true, ++general_asked;
    }
    // The general variants first (they name no slot's conversion): one stands in for each of a program's others not built yet.
    std::vector<const recipe *> order;
    order.reserve(p.recipes.size());
    const auto names_none = [](const recipe &r) { return !r.fetches[0] && !(r.depth_export & (NAMED & ~general_keeps)); };
    for (const bool general : {true, false})
        for (const recipe &r : p.recipes)
            if (names_none(r) == general) order.push_back(&r);
    // The memory exports' first of all: a batch with one waits for it, whatever else is built.
    for (const u64 hash : p.shader_order) {
        const shader_pack::packed_shader &s = p.shaders.at(hash);
        if (s.pixel) continue;
        if (const auto parsed = X::parse_shader(false, s.words); !parsed->parsed || !parsed->program.memory_export) continue;
        const u64 key = export_key(hash);
        if (!p.pending.insert(key).second) continue;
        recipe r{};
        r.vs = hash;
        p.queue_of(key, false).push_back({r, key, VK_NULL_HANDLE, 0, false, false, true, false, EXPORT});
        p.exports_opening += fast_linking != 0;
    }
    // Halves first (fast_linking), each once: with them every pipeline of the pack can be drawn with, the whole ones built behind the game.
    // (Not where a program's open one stands in: the bar waits for the whole ones, or the game starts with the open.)
    if (fast_linking && !open_states)
        for (const bool twins : {false, true})
            for (const recipe *const one : order) {
                const recipe &r = *one;
                if (r.wire || !p.shaders.count(r.vs) || !p.shaders.count(r.ps)) continue;
                recipe plain = r;
                plain.depth_export &= ~EARLY_TESTS;
                const bool twin = (r.depth_export & EARLY_TESTS) && p.known.count(plain.key());
                if (twin != twins) continue;
                formats color{};
                for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
                const VkRenderPass pass = pass_for(color, r.msaa);
                if (!pass) continue;
                for (const part which : {PIXEL_HALF, VERTEX_HALF}) {
                    const u64 key = part_key(r, which);
                    if (!p.halves.try_emplace(key).second) continue;
                    p.pending.insert(key);
                    p.queue_of(key, false).push_back({r, key, pass, unblended_of(r), false, false, !twin, twin, which});
                    p.halves_opening += !twin;
                }
            }
    if (open_layouts)
        for (const auto &[hash, packed] : p.shaders)
            if (!packed.pixel)
                if (const auto vs = X::parse_shader(false, packed.words); vs->parsed && vs->layout.bound && forms.try_emplace(hash, vs->layout.hash).second)
                    p.ahead_shaders.try_emplace(vs->layout.hash, shader_pack::packed_shader{false, packed.words});
    // The pairs' general variants (stands_in): of those with two variants or more now, of the others last (a frontend waits for all).
    std::vector<std::pair<recipe, u32>> general_ones;
    if (stands_in()) {
        std::unordered_map<u64, size_t> at;
        for (const recipe *const one : order) {
            const recipe &r = *one;
            if (r.wire || !p.shaders.count(r.vs) || !p.shaders.count(r.ps) || (!open_states && is_long(r.ps))) continue;
            const recipe any = open_states ? open_of(r) : general_of(r);
            const u64 pair = stand_in_key(any), key = r.key();
            const auto [found, fresh] = at.try_emplace(pair, general_ones.size());
            if (fresh) general_ones.push_back({any, 1});
            else ++general_ones[found->second].second;
            const auto [met, first] = stand_ins.try_emplace(pair, key);
            if (!first && met->second != key) met->second = 0;
        }
    }
    const auto queue_general = [&](bool several) {
        for (const auto &[any, variants] : general_ones) {
            if ((open_states || variants >= 2) != several) continue;
            formats color{};
            for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(any.color[i]);
            const VkRenderPass pass = pass_for(color, any.msaa);
            if (!pass) continue;
            for (const part which : {PIXEL_HALF, VERTEX_HALF}) {
                const u64 key = part_key(any, which);
                if (!p.halves.try_emplace(key).second) {
                    // (A recipe's own as well, one that names nothing: that job counts as the general variant's.)
                    auto &queue = p.queue_of(key, false);
                    const auto own = std::find_if(queue.begin(), queue.end(), [&](const shader_pack::job &j) { return j.key == key; });
                    if (own == queue.end() || own->general) continue;
                    if (own->opening) --p.halves_opening;
                    own->general = own->opening = true;
                    if (several) own->spare = false;
                    ++p.general_opening;
                    continue;
                }
                p.pending.insert(key);
                p.queue_of(key, false).push_back({any, key, pass, unblended_of(any), false, false, true, !several, which, true});
                ++p.general_opening;
                ++stand_in_opening;
            }
            // And the interpreter's vertex half for what it draws into (a compile for the first alone, by the driver's cache).
            if (open_mixed) {
                const recipe mixed = mixed_of(any);
                const u64 key = part_key(mixed, VERTEX_HALF);
                if (!p.halves.try_emplace(key).second) continue;
                p.pending.insert(key);
                p.queue_of(key, false).push_back({mixed, key, pass, unblended_of(mixed), false, false, true, !several, VERTEX_HALF, true});
                ++p.general_opening;
            }
        }
    };
    queue_general(true);
    for (const recipe *const one : order) {
        const recipe &r = *one;
        if (fast_linking == 2 || open_states == 2) break;
        // (A general variant only stands in for its program's own: linked from its halves, it needs no whole one.)
        if (fast_linking && general_mode() == 1 && names_none(r) && is_long(r.ps)) continue;
        if (r.wire || !p.shaders.count(r.vs) || !p.shaders.count(r.ps)) continue;
        formats color{};
        for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
        const VkRenderPass pass = pass_for(color, r.msaa);
        if (!pass) continue;
        const u64 key = r.key();
        if (!p.pending.insert(key).second) continue;
        bool spare = false;
        if (r.depth_export & EARLY_TESTS) {
            recipe plain = r;
            plain.depth_export &= ~EARLY_TESTS;
            spare = p.known.count(plain.key()) != 0;
        }
        // (With its halves built nothing waits for a whole one either.)
        p.queue_of(key, false).push_back({r, key, pass, unblended_of(r), false, false, fast_linking != 0, spare || fast_linking});
        p.whole_opening += fast_linking != 0;
        ++queued;
    }
    queue_general(false);
    p.began = p.finished = clock_type::now();
    if (p.report)
        std::fprintf(stderr, "[xenos] shader pack %s: %zu pipelines, %zu shaders, %llu interpreter states; driver caches %s (%zu bytes%s)\n",
                     p.path.c_str(), p.recipes.size(), p.shaders.size(), static_cast<unsigned long long>(interp_prebuilt),
                     p.cache_path.empty() ? "(none)" : p.cache_path.c_str(), cache_good ? cached_bytes : size_t{0},
                     cache_good || !cached_bytes ? "" : ", another build's: dropped");
    // Then every other one a game may ask for where their state is dynamic: the primitives' classes,
    // each format alone at each sample count, with and without a depth export, and the pairs games were seen to draw into.
    if (interp_mode && seed_on && interp_dynamic) {
        // The states built above in the sizes most programs fit (interp_sizes): the code of each size is compiled once, 1 to 2 s, and
        // is there for every other state in some ms.
        for (const std::array<u32, 2> sizes : {std::array{1u, 1u}, {2u, 2u}, {2u, 1u}, {1u, 2u}, {0u, 1u}, {0u, 2u}, {2u, 0u}, {1u, 0u}})
            for (const recipe &r : seeded)
                if (interp_queue(interp_recipe(r, sizes), false)) ++interp_seeded;
        const auto ask = [&](u32 prim, u32 msaa, u32 depth_export, std::initializer_list<u32> colours) {
            recipe r{};
            r.prim = prim, r.msaa = msaa, r.depth_export = depth_export;
            std::transform(colours.begin(), colours.end(), r.color.begin(), [](u32 format) { return static_cast<u32>(color_format(format)); });
            if (interp_queue(interp_recipe(r), false)) ++interp_seeded;
        };
        static constexpr u32 single[] = {0, 3, 1, 2, 4, 0xe, 0xf};
        for (const u32 depth_export : {0u, 1u})
            for (const u32 format : single)
                for (u32 msaa = 0; msaa < 3; ++msaa) ask(4, msaa, depth_export, {format});
        for (const u32 format : single) ask(4, 0, ROUNDS_DEPTH, {format}); // (single-sampled targets alone: depth_rounds)
        for (const u32 prim : {1u, 2u})
            for (const u32 format : {0u, 3u, 1u})
                for (u32 msaa = 0; msaa < 3; ++msaa) ask(prim, msaa, 0, {format});
        for (const auto &[first, second] : {std::pair{0u, 0u}, {1u, 1u}, {3u, 3u}, {1u, 2u}, {1u, 3u}, {1u, 0u}, {3u, 0u}, {0u, 2u}})
            for (u32 msaa = 0; msaa < 3; ++msaa) ask(4, msaa, 0, {first, second});
        for (const u32 format : {0xfu, 0u, 3u, 1u, 0xeu}) ask(4, 0, 0, {format, format, format}), ask(4, 0, 0, {format, format, format, format});
    }
    // The interpreter's, over every lane, first there: the machine waits for them, all of them (wait_interp; the app's bar,
    // shader_progress). They stand in for what is not built, so they are of use before the first draw or not at all; built beside
    // the machine they broke up a Steam Deck's boot animation, and later took the one thread there is for spare jobs from the
    // games' own programs.
    if (INTERP_BUILT_AHEAD && p.queues.size() > p.lanes) {
        std::deque<shader_pack::job> states;
        states.swap(p.queues[p.lanes]);
        while (interp_kinds_built && interp_prebuilt && states.size() > interp_prebuilt) {
            states.back().spare = true;
            p.queues[p.lanes].push_front(states.back());
            states.pop_back();
        }
        // One of each size and kind in front, then one of each with each target format: a driver compiles its code there, 0.3 to 2 s,
        // and has it for the rest. In the order of the states every thread was on the same code at once.
        for (const bool formats_too : {true, false}) {
            std::set<std::array<u32, 5>> met;
            std::ranges::stable_partition(states, [&](const shader_pack::job &j) {
                return met.insert({j.r.prim == 8 ? 8u : 0u, j.r.interpolators, j.r.param_gen, j.r.depth_export, formats_too ? j.r.color[0] : 0}).second;
            });
        }
        size_t lane = 0;
        for (auto it = states.rbegin(); it != states.rend(); ++it) {
            it->opening = true;
            p.queues[lane++ % std::min(p.owed, p.queues.size())].push_front(*it);
        }
        p.interp_waiting = static_cast<u32>(states.size());
    }
    (void)queued; // the threads run without jobs too: the first saves the pack as it grows
    {
        const std::lock_guard held(p.lock);
        p.opened_with = fast_linking ? p.interp_waiting + p.exports_opening + p.general_opening + (fast_linking == 1 ? p.whole_opening : p.halves_opening) : p.pending.size();
    }
    for (size_t i = 0; i < p.queues.size(); ++i)
        p.threads.emplace_back([pack = pack, this, i] { pack->run(*this, i); });
    // Where their state is not dynamic (Metal) a new scene meets several not built yet, ~200 ms each: two threads for them alone.
    // XBOX360_STATE_THREADS=n: that many.
    const char *of_states = test_env("XBOX360_STATE_THREADS");
    for (u32 i = of_states ? static_cast<u32>(std::strtoul(of_states, nullptr, 10)) : interp_mode && !interp_dynamic ? 2 : 0; interp_mode && i-- > 0;)
        p.threads.emplace_back([pack = pack, this] { pack->run(*this, pack->lanes, true); });
}

void xenos_renderer::wait_pack() {
    if (!pack) return;
    std::unique_lock held(pack->lock);
    pack->changed.wait(held, [&] { return !pack->parts_left; });
}

void xenos_renderer::open_interp_cache() {
    // By the interpreter's own shaders: another build's with the same ones reads it, one with others starts anew.
    const u64 stamp = interp_stamp;
    const VkPhysicalDeviceProperties &props = vk->props;
    const char *given = test_env("XBOX360_INTERP_CACHE");
    const std::string base = given && *given ? std::string(given) : cache_folder();
    std::vector<u8> cached;
    if (!base.empty()) {
        char name[96];
        std::snprintf(name, sizeof name, "xenos-interpreter-%016llx-%04x-%04x-%02x%02x%02x%02x.bin", static_cast<unsigned long long>(stamp), props.vendorID,
                      props.deviceID, props.pipelineCacheUUID[0], props.pipelineCacheUUID[1], props.pipelineCacheUUID[2], props.pipelineCacheUUID[3]);
        interp_cache_path = (std::filesystem::path(base) / name).string();
        read_file(interp_cache_path, cached);
    }
    VkPipelineCacheCreateInfo create{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    create.initialDataSize = cached.size();
    create.pInitialData = cached.empty() ? nullptr : cached.data();
    if (vkCreatePipelineCache(device, &create, nullptr, &interp_cache) != VK_SUCCESS) {
        create.initialDataSize = 0, create.pInitialData = nullptr;
        if (vkCreatePipelineCache(device, &create, nullptr, &interp_cache) != VK_SUCCESS) interp_cache = VK_NULL_HANDLE;
        cached.clear();
    }
    interp_cache_bytes = cached.size();
}

void xenos_renderer::save_interp_cache() const {
    std::vector<u8> data;
    if (!interp_cache || interp_cache_path.empty() || !cache_data(device, interp_cache, data) || data.size() <= interp_cache_bytes) return;
    write_file(interp_cache_path, data);
    interp_cache_bytes = data.size();
    // A build whose interpreter's shaders are others leaves its file (~25 MB): the two newest of this device's kept.
    const std::filesystem::path own = interp_cache_path;
    const std::string name = own.filename().string(), before = "xenos-interpreter-", after = name.substr(std::min(name.size(), before.size() + 16));
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
    std::error_code none;
    for (const auto &f : std::filesystem::directory_iterator(own.parent_path(), none))
        if (const std::string n = f.path().filename().string(); n.size() == name.size() && n != name && n.starts_with(before) && n.ends_with(after))
            files.emplace_back(f.last_write_time(none), f.path());
    std::sort(files.rbegin(), files.rend());
    for (size_t i = 1; i < files.size(); ++i) std::filesystem::remove(files[i].second, none), std::filesystem::remove(files[i].second.string() + ".kinds", none);
}

void xenos_renderer::wait_interp() {
    if (!pack || !interp_cache) return;
    shader_pack &p = *pack;
    const auto start = clock_type::now();
    u32 states = 0;
    {
        std::unique_lock held(p.lock);
        p.hurry = true;
        states = p.interp_waiting;
        p.changed.notify_all();
        p.changed.wait(held, [&] { return !p.interp_waiting || p.stopping; });
        p.hurry = false;
    }
    if (interp_kinds && !interp_kinds_built && !p.stopping) {
        const auto *bytes = reinterpret_cast<const u8 *>(&interp_kinds);
        write_file(interp_cache_path + ".kinds", {bytes, bytes + sizeof interp_kinds});
        interp_kinds_built = true;
    }
    const double seconds = std::chrono::duration<double>(clock_type::now() - start).count();
    if (seconds > 1) std::fprintf(stderr, "[xenos] the shader interpreter's %u commonest pipelines built in %.1f s, before the machine starts (kept for every game: %s)\n", states,
                                  seconds, interp_cache_path.empty() ? "nowhere" : interp_cache_path.c_str());
    // XBOX360_PACK_WAIT=1 (a benchmark): the pack's pipelines all built before the machine starts, how long said.
    if (test_env("XBOX360_PACK_WAIT")) {
        std::unique_lock held(p.lock);
        // (=whole: as the app waits, for the whole ones and the general variants' halves.)
        if (fast_linking == 1 && test_env("XBOX360_PACK_WAIT")[0] == 'w') {
            p.arrange(true);
            p.hurry = true;
            p.changed.notify_all();
            p.changed.wait(held, [&] { return (!p.exports_opening && !p.general_opening && !p.whole_opening) || p.stopping; });
            p.hurry = false, p.waited = p.unsaved;
            p.changed.notify_all();
            p.drop_halves();
            std::fprintf(stderr, "[xenos] the pack's whole pipelines and the general variants' halves built %.2f s after it opened: %llu whole, %llu halves, %.1f and %.1f s of work "
                                 "on %zu threads; %zu jobs left behind them\n",
                         std::chrono::duration<double>(clock_type::now() - p.began).count(), static_cast<unsigned long long>(p.thread_builds),
                         static_cast<unsigned long long>(p.halves_built), p.thread_ns / 1e9, p.half_ns / 1e9, p.threads.size(), p.pending.size());
            return;
        }
        p.changed.wait(held, [&] { return (p.pending.empty() && p.building.empty()) || p.stopping; });
        p.waited = p.unsaved;
        p.changed.notify_all();
        std::fprintf(stderr, "[xenos] the pack's pipelines all built %.2f s after it opened: %llu, %.1f s of work on %zu threads\n",
                     std::chrono::duration<double>(p.finished - p.began).count(), static_cast<unsigned long long>(p.thread_builds), p.thread_ns / 1e9, p.threads.size());
    }
}

xenos_shader_progress xenos_renderer::shader_progress() const {
    if (!pack) return {};
    const std::lock_guard held(pack->lock);
    if (pack->parts_left) return {true, pack->part_bytes_done, pack->part_bytes};
    if (disc_reading.load(std::memory_order_acquire))
        return {false, disc_bytes.load(std::memory_order_relaxed), disc_size.load(std::memory_order_relaxed), pack->interp_waiting != 0, true};
    // With fast_linking the halves alone would do to draw with, but a game then shares the processor with the whole ones' building
    // and draws with linked pipelines meanwhile: Rise of the Tomb Raider on a Steam Deck after an update, 25 pictures a second for 29.
    const size_t left = std::min(pack->opened_with, fast_linking ? pack->interp_waiting + pack->exports_opening + pack->general_opening + (fast_linking == 1 ? pack->whole_opening : pack->halves_opening) +
                                                                     std::min(pack->found_opening, pack->pending.size() + pack->building.size())
                                                                 : pack->pending.size() + pack->building.size());
    return {false, pack->opened_with - left, pack->opened_with, pack->interp_waiting != 0};
}

void xenos_renderer::hurry_pack(bool on) {
    if (!pack) return;
    const std::lock_guard held(pack->lock);
    if (fast_linking == 1 && on != pack->hurry) {
        if (on || pack->whole_opening) pack->arrange(on);
        else pack->drop_halves();
    }
    pack->hurry = on;
    // (Not at "Start now": the game is waiting for what is left.)
    pack->waited = !on && pack->unsaved && (fast_linking ? !pack->whole_opening : pack->pending.empty() && pack->building.empty());
    pack->changed.notify_all();
}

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

void xenos_renderer::programs_on_disc(std::vector<X::found_program> &&found, bool last) {
    if (!takes_disc_programs()) return disc_read(0, 0, true);
    disc_found += found.size();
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

void xenos_renderer::close_pack() {
    const auto drop_interp_cache = [&] {
        save_interp_cache();
        if (interp_cache) vkDestroyPipelineCache(device, std::exchange(interp_cache, VK_NULL_HANDLE), nullptr);
    };
    if (!pack) {
        drop_interp_cache();
        if (pipeline_cache) vkDestroyPipelineCache(device, pipeline_cache, nullptr);
        pipeline_cache = VK_NULL_HANDLE;
        return;
    }
    shader_pack &p = *pack;
    {
        const std::lock_guard held(p.lock);
        p.stopping = true;
        p.changed.notify_all();
    }
    for (std::thread &t : p.loaders) t.join();
    p.loaders.clear();
    for (std::thread &t : p.threads) t.join();
    p.threads.clear();
    drop_interp_cache();
    p.save(device, pipeline_cache, translator_stamp, !p.skipped);
    if (disc_found)
        std::fprintf(stderr, "[xenos] %llu programs read from the game's disc\n", static_cast<unsigned long long>(disc_found));
    if (p.warmed)
        std::fprintf(stderr, "[xenos] %llu programs found in the game's memory compiled before a draw had them, %.0f ms of work\n",
                     static_cast<unsigned long long>(p.warmed), static_cast<double>(p.warm_ns) / 1e6);
    if (p.report) {
        const auto ms = [](u64 ns) { return static_cast<double>(ns) / 1e6; };
        std::fprintf(stderr,
                     "[xenos] pipelines: %llu built at draws (%.1f ms, the longest %.1f ms); %llu built ahead by the pack's "
                     "threads, %llu waited for (%.1f ms), %llu of them not to leave their draw out (%.1f ms; %llu draws left out); "
                     "the threads built %llu (%llu failed) in %.1f ms of work, the last "
                     "%.1f s after the start (%llu of them a batch's lookahead, %llu batches looked through before their turn); the pack now %zu pipelines, %zu shaders\n",
                     static_cast<unsigned long long>(draw_builds), ms(draw_build_ns), ms(draw_build_max_ns),
                     static_cast<unsigned long long>(pack_hits), static_cast<unsigned long long>(pack_waits), ms(pack_wait_ns),
                     static_cast<unsigned long long>(draws_waited_for), ms(draws_waited_ns), static_cast<unsigned long long>(draws_left_out),
                     static_cast<unsigned long long>(p.thread_builds), static_cast<unsigned long long>(p.thread_failures),
                     ms(p.thread_ns), ms(nanoseconds(p.finished - p.began)) / 1000.0, static_cast<unsigned long long>(ahead_queued), static_cast<unsigned long long>(looked_further),
                     p.recipes.size(), p.shaders.size());
        std::fprintf(stderr, "[xenos] compile order: %llu jobs for draws with nothing to draw with, begun %.0f ms after they were asked for on average (the longest "
                             "%.0f ms); %llu for draws a slower pipeline drew for, %.0f ms (%.0f ms); %llu others; %llu of the others begun while one of the "
                             "first two kinds could have been\n", static_cast<unsigned long long>(p.taken[0]), p.taken[0] ? ms(p.stood_ns[0]) / static_cast<double>(p.taken[0]) : 0.0,
                     ms(p.stood_most[0]), static_cast<unsigned long long>(p.taken[1]), p.taken[1] ? ms(p.stood_ns[1]) / static_cast<double>(p.taken[1]) : 0.0, ms(p.stood_most[1]),
                     static_cast<unsigned long long>(p.taken[2]), static_cast<unsigned long long>(p.out_of_turn));
        if (settles)
            std::fprintf(stderr, "[xenos] %llu batches waited for general variants of two programs compiled before, %.1f ms each on average (the longest %.1f ms): "
                                 "%llu had so, %llu not by then\n", static_cast<unsigned long long>(settles), ms(settle_ns) / static_cast<double>(settles), ms(settle_most_ns),
                         static_cast<unsigned long long>(settled), static_cast<unsigned long long>(settle_left));
        if (p.asked_driver)
            std::fprintf(stderr, "[xenos] the driver was asked for %llu pipelines before their turn, had %llu of them (%.0f ms after a draw wanted one, on average); %.3f ms a question\n",
                         static_cast<unsigned long long>(p.asked_driver), static_cast<unsigned long long>(p.had), p.had ? ms(p.had_wait_ns) / static_cast<double>(p.had) : 0.0,
                         ms(p.ask_ns) / static_cast<double>(p.asked_driver));
        if (p.exports_built || !export_pipelines.empty())
            std::fprintf(stderr, "[xenos] memory exports: %zu pipelines used, %llu built ahead in %.1f ms of work; %llu of them found in the game's memory\n",
                         export_pipelines.size(), static_cast<unsigned long long>(p.exports_built), ms(p.export_ns), static_cast<unsigned long long>(early.exports_queued));
        if (fast_linking)
            std::fprintf(stderr, "[xenos] halves: %llu built (%llu failed) in %.1f ms of work; %llu pipelines linked of them (%.1f us each), %llu draws with a linked one "
                                 "(%llu of them without its early tests), %llu requests with a half missing\n",
                         static_cast<unsigned long long>(p.halves_built), static_cast<unsigned long long>(p.halves_failed), ms(p.half_ns),
                         static_cast<unsigned long long>(links_made), links_made ? static_cast<double>(link_ns) / 1e3 / static_cast<double>(links_made) : 0.0,
                         static_cast<unsigned long long>(link_draws), static_cast<unsigned long long>(link_plain_draws), static_cast<unsigned long long>(links_without));
    }
    for (auto &[key, made] : p.built) vkDestroyPipeline(device, made, nullptr);
    p.built.clear();
    for (auto &[key, made] : p.halves) vkDestroyPipeline(device, made, nullptr);
    p.halves.clear();
    for (auto &[key, m] : p.modules) vkDestroyShaderModule(device, m, nullptr);
    p.modules.clear();
    for (VkPipelineCache c : p.caches)
        if (c && c != pipeline_cache) vkDestroyPipelineCache(device, c, nullptr);
    p.caches.clear();
    if (pipeline_cache) vkDestroyPipelineCache(device, pipeline_cache, nullptr);
    pipeline_cache = VK_NULL_HANDLE;
    pack.reset();
}
#endif
