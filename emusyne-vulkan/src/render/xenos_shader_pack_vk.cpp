// The pack's file and the driver's caches: read as a game opens, written as they grow and at its end;
// its programs' shader modules.
#include "render/xenos_shader_pack_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <new>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "helpers/test_env.h"
#include "render/vk_context.h"

namespace {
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
        return {false, disc_bytes.load(std::memory_order_relaxed), disc_size.load(std::memory_order_relaxed), pack->interp_waiting != 0, true,
                disc_programs.load(std::memory_order_relaxed)};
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
