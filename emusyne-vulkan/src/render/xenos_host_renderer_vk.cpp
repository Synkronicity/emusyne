#include "render/xenos_host_renderer_vk.h"

#ifdef JSM_VULKAN
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif
#include <algorithm>
#include <array>
#include <functional>
#include <unordered_set>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "helpers/lzma.h"
#include "helpers/lzo.h"
#include "helpers/lzx.h"
#include "helpers/test_env.h"
#include "render/vk_context.h"
#ifdef EMUSYNE_VULKAN_INFLATES
#include "miniz.h"
#endif

namespace X = XBOX360::XENOS;

#ifdef EMUSYNE_VULKAN_INFLATES
// A game's archives hold much of what it loads compressed, shader programs with it: of the 10,902 containers on Rise of the
// Tomb Raider's disc 2,195 stand in zlib streams alone, 507 of them pixel programs, and those were the programs of its first
// scene that nothing had compiled. Each stream that begins in [from, end) is inflated and looked through as the disc is, at
// each of the four places a word can begin. A zlib header's two bytes are common (333,546 on that disc); a stream that inflates
// to its end with its checksum right is one (57,148, 2.2 GB inflated). `after`: where the last one ended, its bytes not looked
// at for more. Returns how many there were.
static u64 look_in_streams(X::shader_scan &scan, std::span<const u8> image, u64 from, u64 end, u64 &after, std::vector<u8> &out,
                           std::vector<X::found_program> &found, std::vector<u64> &again) {
    constexpr size_t FIRST = 256u << 10, MOST = 64u << 20;
    const u8 *const data = image.data();
    u64 streams = 0;
    for (u64 at = std::max(from, after); at + 2 <= end; ++at) {
        if (data[at] != 0x78 || (data[at + 1] != 0x01 && data[at + 1] != 0x5e && data[at + 1] != 0x9c && data[at + 1] != 0xda)) continue;
        tinfl_decompressor inflater;
        tinfl_init(&inflater);
        if (out.size() < FIRST) out.resize(FIRST);
        const size_t there = static_cast<size_t>(std::min<u64>(image.size() - at, MOST));
        size_t taken = 0, made = 0;
        for (;;) {
            size_t in = there - taken, room = out.size() - made;
            const tinfl_status status = tinfl_decompress(&inflater, data + at + taken, &in, out.data(), out.data() + made, &room,
                                                         TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_COMPUTE_ADLER32 | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
            taken += in, made += room;
            if (status == TINFL_STATUS_DONE) break;
            if (status != TINFL_STATUS_HAS_MORE_OUTPUT || out.size() >= MOST) {
                made = 0;
                break;
            }
            out.resize(out.size() * 2);
        }
        if (made < 64) continue;
        ++streams;
        // (What the scan read where is the disc's, or the last stream's.)
        for (size_t shift = 0; shift < 4; ++shift) scan.forget_places(), scan.look_on_disc(std::span<const u8>(out.data() + shift, made - shift), 0, made - shift, found, again);
        after = at + taken;
        at = after - 1;
    }
    return streams;
}
#endif

// The same for LZMA, which Far Cry 3's archives are packed with: of the 7,538 containers in its shader archive 5,116 stand in
// LZMA streams. A stream is taken to begin behind the properties nearly every packer writes (5Dh: lc 3, lp 0, pb 2) and a
// dictionary of one power of two from 4 KB to 1 GB, at once (that game's way, its unpacked size in the archive's index) or
// behind eight bytes of unpacked size (a .lzma file's way); its first byte is 0. With no size known it is unpacked up to the
// next such beginning, or to what the coder cannot have written: 0 to 2 bytes past its end in that archive's 5,119.
static u64 look_in_lzma(X::shader_scan &scan, std::span<const u8> image, u64 from, u64 end, u64 &after, lzma &unpacker, std::array<std::vector<u8>, 2> &out,
                        std::vector<X::found_program> &found, std::vector<u64> &again) {
    constexpr size_t MOST = 64u << 20;
    const u8 *const data = image.data();
    const u64 size = image.size();
    u64 streams = 0;
    for (u64 at = std::max(from, after); at < end && at + 18 <= size; ++at) {
        const u8 *const next = static_cast<const u8 *>(std::memchr(data + at, 0x5d, static_cast<size_t>(std::min(end, size - 18) - at)));
        if (!next) break;
        at = static_cast<u64>(next - data);
        const u32 dictionary = u32{data[at + 1]} | u32{data[at + 2]} << 8 | u32{data[at + 3]} << 16 | u32{data[at + 4]} << 24;
        if (dictionary < 1u << 12 || dictionary > 1u << 30 || (dictionary & (dictionary - 1))) continue;
        // (A size of all FFh is a stream with an end mark.)
        const bool sized = !data[at + 13] && (std::all_of(data + at + 5, data + at + 13, [](u8 b) { return b == 0xff; }) || !(data[at + 9] | data[at + 10] | data[at + 11] | data[at + 12]));
        if (data[at + 5] && !sized) continue;
        u64 packed_end = std::min(size, at + 13 + MOST);
        for (const u8 *look = data + at + 5; (look = static_cast<const u8 *>(std::memchr(look, 0x5d, static_cast<size_t>(data + packed_end - look)))) != nullptr; ++look)
            if (static_cast<u64>(data + packed_end - look) >= 5 && !std::memcmp(look, data + at, 5)) {
                packed_end = static_cast<u64>(look - data);
                break;
            }
        size_t read[2]{};
        if (!data[at + 5]) read[0] = 5 + unpacker.unpack(0x5d, dictionary, image.subspan(at + 5, packed_end - at - 5), out[0], MOST);
        else out[0].clear();
        if (sized && packed_end > at + 13) read[1] = 13 + unpacker.unpack(0x5d, dictionary, image.subspan(at + 13, packed_end - at - 13), out[1], MOST);
        else out[1].clear();
        const size_t which = out[1].size() > out[0].size();
        const std::vector<u8> &made = out[which];
        if (made.size() < 64) continue;
        ++streams;
        for (size_t shift = 0; shift < 4; ++shift) scan.forget_places(), scan.look_on_disc(std::span<const u8>(made.data() + shift, made.size() - shift), 0, made.size() - shift, found, again);
        after = at + read[which];
        at = after - 1;
    }
    return streams;
}

// Unreal Engine 3's packages are packed in blocks of 128 KB, each by itself, behind a list of them: C1832A9Eh, a block's
// unpacked size, the packed and the unpacked bytes of all, then those of each (big-endian words here). The blocks are LZO1X
// (Mirror's Edge, Mass Effect 2) or LZX in the console's frames with a window of 128 KB (Mass Effect 3, Batman: Arkham City);
// nothing says which, so the one that unpacked the block before is tried first. Mirror's Edge's Engine.xxx holds 24 containers
// as it is and 1,237 in its blocks, one package of Batman none and 1,662. The lists of one package stand one behind the other
// and what they hold goes on from one to the next: the end of the one before is kept. `seam`: for a step of the disc looked
// through by itself (look_at_step), whose first list may go on from one of a step before it: where that first list stands,
// what it and those right behind it hold first, and what the last list held last.
struct package_seam {
    static constexpr size_t HEAD = 256u << 10;
    u64 first{~0ull};
    bool heading{};
    std::vector<u8> head, tail;
};

static u64 look_in_packages(X::shader_scan &scan, std::span<const u8> image, u64 from, u64 end, u64 &after, std::vector<u8> &out, lzx &frames, bool &frames_first,
                            std::vector<X::found_program> &found, std::vector<u64> &again, package_seam *seam = nullptr) {
    constexpr u32 MOST = 256u << 20, BLOCKS = 4096;
    constexpr size_t KEPT = 64u << 10;
    const u8 *const data = image.data();
    const u64 size = image.size();
    const auto word = [&](u64 at) { return u32{data[at]} << 24 | u32{data[at + 1]} << 16 | u32{data[at + 2]} << 8 | u32{data[at + 3]}; };
    u64 lists = 0;
    for (u64 at = std::max(from, after); at < end && at + 24 <= size; ++at) {
        const u8 *const next = static_cast<const u8 *>(std::memchr(data + at, 0x9e, static_cast<size_t>(std::min(end, size - 24) - at)));
        if (!next) break;
        at = static_cast<u64>(next - data);
        if (word(at) != 0x9e2a83c1) continue;
        const u32 block = word(at + 4), packed = word(at + 8), unpacked = word(at + 12);
        if (block < 0x8000 || block > 0x100000 || (block & (block - 1)) || !unpacked || unpacked > MOST) continue;
        const u32 blocks = (unpacked - 1) / block + 1;
        u64 at_block = at + 16 + 8ull * blocks;
        if (blocks > BLOCKS || at_block + packed > size) continue;
        u64 all_packed = 0, all_unpacked = 0;
        bool fits = true;
        for (u32 i = 0; i < blocks; ++i) {
            const u32 p = word(at + 16 + 8ull * i), u = word(at + 20 + 8ull * i);
            fits = fits && p && u && u <= block;
            all_packed += p, all_unpacked += u;
        }
        if (!fits || all_packed != packed || all_unpacked != unpacked) continue;
        const bool goes_on = at == after;
        if (!goes_on) out.clear();
        else if (out.size() > KEPT) out.erase(out.begin(), out.end() - static_cast<std::ptrdiff_t>(KEPT));
        size_t to = out.size();
        const size_t begins = to;
        out.resize(to + unpacked);
        bool any = false;
        for (u32 i = 0; i < blocks; ++i) {
            const u32 p = word(at + 16 + 8ull * i), u = word(at + 20 + 8ull * i);
            const std::span<const u8> in = image.subspan(at_block, p);
            const std::span<u8> made(out.data() + to, u);
            bool ok = frames_first ? frames.unpack(in, made) : lzo1x::unpack(in, made);
            if (!ok && (frames_first ? lzo1x::unpack(in, made) : frames.unpack(in, made))) ok = true, frames_first = !frames_first;
            // (A block that neither opens, 2 of the 589 of one package of Mass Effect 3, both of data that hardly packs: left as
            // zeros. A list's first: no list of these.)
            if (!ok) {
                if (!i) break;
                std::fill(made.begin(), made.end(), u8{0});
            }
            any = true;
            at_block += p, to += u;
        }
        if (!any) {
            out.clear();
            continue;
        }
        ++lists;
        for (size_t shift = 0; shift < 4; ++shift) scan.forget_places(), scan.look_on_disc(std::span<const u8>(out.data() + shift, out.size() - shift), 0, out.size() - shift, found, again);
        if (seam) {
            if (seam->first == ~0ull) seam->first = at, seam->heading = true;
            else if (!goes_on) seam->heading = false;
            if (seam->heading && seam->head.size() < package_seam::HEAD) {
                const auto list = out.begin() + static_cast<std::ptrdiff_t>(begins);
                seam->head.insert(seam->head.end(), list, list + static_cast<std::ptrdiff_t>(std::min<size_t>(unpacked, package_seam::HEAD - seam->head.size())));
            }
        }
        after = at_block;
        at = after - 1;
    }
    if (seam && lists) seam->tail.assign(out.end() - static_cast<std::ptrdiff_t>(std::min(out.size(), KEPT)), out.end());
    return lists;
}

// What one thread looks through the disc with: its unpackers and what they unpack into.
struct disc_looker {
    lzma unpacker;
    std::array<std::vector<u8>, 2> unpacked;
    std::vector<u8> package;
    lzx frames{17};
    bool frames_first{};
#ifdef EMUSYNE_VULKAN_INFLATES
    std::vector<u8> inflated;
#endif
};

// A step of the disc looked through by itself: what is found in it hangs on the disc alone, not on the steps before it or on
// the thread that looks, so a pass finds the same programs with any number of threads. `found`: the programs met in it, each
// once, in the order of the look: as they stand on the disc up to ends[0], in zlib streams up to ends[1], in LZMA streams up
// to ends[2], the rest in Unreal Engine 3's packages. A stream or a list belongs to the step it begins in, however far it goes.
struct disc_step {
    std::vector<X::found_program> found;
    std::array<size_t, 3> ends{};
    u64 streams{}, lzma_streams{}, package_lists{}, package_end{};
    package_seam seam;
};

static void look_at_step(std::span<const u8> image, u64 from, u64 end, u64 step, bool in_streams, disc_looker &with, disc_step &out) {
    X::shader_scan scan;
    std::vector<u64> again;
    scan.look_on_disc(image, from, from + step, out.found, again);
    out.ends[0] = out.ends[1] = out.ends[2] = out.found.size();
    if (!in_streams) return;
#ifdef EMUSYNE_VULKAN_INFLATES
    u64 stream_end = 0;
    out.streams = look_in_streams(scan, image, from, end, stream_end, with.inflated, out.found, again);
#endif
    out.ends[1] = out.found.size();
    u64 lzma_end = 0;
    out.lzma_streams = look_in_lzma(scan, image, from, end, lzma_end, with.unpacker, with.unpacked, out.found, again);
    out.ends[2] = out.found.size();
    with.package.clear();
    out.package_lists = look_in_packages(scan, image, from, end, out.package_end, with.package, with.frames, with.frames_first, out.found, again, &out.seam);
    // (A large stream's room is not kept by every thread for the rest of the pass.)
    constexpr size_t KEPT_ROOM = 16u << 20;
    const auto let_go = [](std::vector<u8> &room) {
        if (room.capacity() > KEPT_ROOM) room.clear(), room.shrink_to_fit();
    };
    let_go(with.unpacked[0]), let_go(with.unpacked[1]), let_go(with.package);
#ifdef EMUSYNE_VULKAN_INFLATES
    let_go(with.inflated);
#endif
}

static void name_disc_thread() {
#if defined(__APPLE__)
    pthread_setname_np("xenos-disc");
#elif defined(__linux__)
    pthread_setname_np(pthread_self(), "xenos-disc");
#endif
}

xenos_host_renderer::~xenos_host_renderer() { detach(); }

void xenos_host_renderer::host(int (*fn)(void *), void *context) {
    if (call_host) call_host(fn, context);
    else fn(context);
}

bool xenos_host_renderer::attach(X::core &core, void (*host_call)(int (*fn)(void *), void *context), bool background) {
    detach();
    vk = std::make_unique<vk_context>();
    if (!vk->init(nullptr, vk_validation)) {
        std::fprintf(stderr, "xenos renderer: no Vulkan device; draws are reported, not drawn\n");
        vk.reset();
        return false;
    }
    if (const char *at = test_env("XBOX360_LOSE_DEVICE"); at) lose_at = std::strtoull(at, nullptr, 10);
    blanks_asked = 0;
    worker = std::make_unique<xenos_render_worker>();
    if (!worker->start(vk.get(), core.shader_pack_folder, background)) {
        std::fprintf(stderr, "xenos renderer: the renderer could not be set up; draws are reported, not drawn\n");
        worker.reset();
        vk->destroy();
        vk.reset();
        return false;
    }
    cp = &core;
    call_host = host_call;
    queued = 0;
    cp->renderer.context = this;
    cp->renderer.field_due = &field_due;
    cp->renderer.flush = &flush_hook;
    cp->renderer.settle = &settle_hook;
    cp->renderer.write_later = &write_later_hook;
    cp->renderer.times = &times_hook;
    cp->renderer.gpu_busy = +[](void *context) -> u64 {
        auto &self = *static_cast<xenos_host_renderer *>(context);
        return self.worker ? self.worker->settled_renderer().gpu_busy_ns.load(std::memory_order_relaxed) : 0;
    };
    cp->renderer.retired_serial = &retired_serial_hook;
    cp->renderer.finished = &finished_hook;
    cp->renderer.recorded = &recorded_hook;
    cp->renderer.lost = &lost_hook;
    cp->renderer.snapshot = &snapshot_hook;
    cp->renderer.present = &present_hook;
    cp->renderer.take_picture = &take_picture_hook;
    cp->renderer.show = &show_hook;
    cp->renderer.release_kept = &release_kept_hook;
    cp->renderer.take_back = &take_back_hook;
    cp->renderer.wait_finished = &wait_finished_hook;
    cp->renderer.counts_samples = true;
    cp->renderer.keeps_blocks = worker->settled_renderer().keeps_blocks();
    {
        std::lock_guard guard(display_lock);
        displays = {};
        newest_display = -1;
        present_sequence = published_sequence = 0;
        flips_wanted.clear();
    }
    // XBOX360_OWN_PROGRAMS=0 (tests'): the boot animation's as any other's, once it is in RAM.
    if (const char *own = test_env("XBOX360_OWN_PROGRAMS"); looks_for_programs && cp->own_programs && worker->settled_renderer().takes_console_programs() && !(own && *own == '0'))
        worker->settled_renderer().console_programs(cp->own_programs());
    if (const char *scan = test_env("XBOX360_SHADER_SCAN"); looks_for_programs && (scan ? scan[0] != '0' : worker->settled_renderer().wants_programs()))
        program_watcher.start(core, worker->settled_renderer());
    // XBOX360_DISC_SCAN=0 (tests'): the game's disc is not read for its programs. XBOX360_DISC_WAIT=1 (a headless run's): the
    // machine starts when all of them are built, as behind the application's progress bar.
    if (const char *disc = test_env("XBOX360_DISC_SCAN"); looks_for_programs && worker->settled_renderer().takes_disc_programs() && !(disc && *disc == '0')) {
        if (holds_disc_scan) {
            u64 size = 0;
            {
                const std::lock_guard still(core.disc_moves);
                size = core.disc_image.size();
            }
            disc_waits = size && !worker->settled_renderer().disc_was_read(size);
        } else {
            program_watcher.read_disc(core, *this);
            if (test_env("XBOX360_DISC_WAIT")) worker->settled_renderer().wait_disc();
        }
    }
    // XBOX360_FOUND_LOAD=file (a test's; a game's code: under /tmp only): the programs a run found in its memory (XBOX360_FOUND_DUMP's
    // file), as if a pass had found them now: a replay has no memory to look through.
    if (const char *from = test_env("XBOX360_FOUND_LOAD"))
        if (FILE *in = std::fopen(from, "rb")) {
            std::vector<X::found_program> found;
            u32 head[4];
            while (std::fread(head, 4, 4, in) == 4 && head[1] && head[1] < 65536) {
                X::found_program p{head[0] != 0, std::vector<u32>(head[1])};
                if (std::fread(p.words.data(), 4, p.words.size(), in) != p.words.size()) break;
                found.push_back(std::move(p));
            }
            std::fclose(in);
            std::fprintf(stderr, "[xenos] %zu programs taken from %s as found in memory\n", found.size(), from);
            worker->settled_renderer().programs_found(std::move(found), true, 0);
        }
    machine_gone = false;
    cp->stop_readers = [this] { program_watcher.stop(), machine_gone = true; };
    cp_core.start("Xenos command processor");
    return true;
}

void xenos_host_renderer::program_watch::start(X::core &cp, xenos_renderer &renderer) {
    quit = false;
    thread = std::thread([this, &cp, &renderer] {
#if defined(__APPLE__)
        pthread_setname_np("xenos-programs");
#elif defined(__linux__)
        pthread_setname_np(pthread_self(), "xenos-programs");
#endif
        // (Not behind the compile threads: a pass is 0.15 s of work, and at a low priority one took 9 s in the moments a game made
        // its next programs and they were busy with the last ones, all of these drawn with before they were found.)
        using clock = std::chrono::steady_clock;
        constexpr u64 PIECE = 4u << 20, ENOUGH = 256u << 10; // bytes looked at in one go; bytes read that make a pass worth while
        constexpr auto LEAST = std::chrono::seconds(2), MOST = std::chrono::seconds(8), REST = std::chrono::seconds(5);
        constexpr auto MISSED = std::chrono::milliseconds(500);
        // Between passes the places where programs have been met are looked at alone (shader_scan::look_again), this often while the
        // game loads or programs keep coming, and this often else.
        constexpr auto SOON = std::chrono::milliseconds(100), SELDOM = std::chrono::milliseconds(1000);
        X::shader_scan scan;
        u64 scanned_at = 0, last_read = 0;
        auto next = clock::now(), read_at = next, ended = next, found_at = next, looked_at = next;
        clock::duration interval = LEAST;
        bool settled = false; // the last pass found nothing, and nothing was read since
        for (;;) {
            {
                std::unique_lock guard(lock);
                if (wake.wait_for(guard, SOON, [this] { return quit; })) return;
            }
            const auto now = clock::now();
            const u64 read = cp.drives_read.load(std::memory_order_relaxed);
            if (read != last_read) {
                if (now - read_at > REST) interval = LEAST, next = std::min(next, now + LEAST);
                last_read = read, read_at = now, settled = false;
            }
            const bool busy_now = now - read_at < REST || now - found_at < REST;
            if (scan.warm_pages && now - looked_at >= (busy_now ? clock::duration(SOON) : clock::duration(SELDOM))) {
                std::vector<X::found_program> found;
                {
                    const std::lock_guard still(cp.ram_moves);
                    if (cp.port.ram) scan.look_again(cp.port.ram, cp.port.ram_size, found);
                }
                looked_at = clock::now();
                if (!found.empty()) found_at = looked_at, settled = false;
                renderer.programs_looked_for(std::move(found), scan.warm_pages, static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(looked_at - now).count()));
            }
            for (const auto &[hash, words] : renderer.missed_to_explain()) {
                const std::lock_guard still(cp.ram_moves);
                if (!cp.port.ram) break;
                std::fprintf(stderr, "[xenos missed] %016llx, %.1f s after the last pass, %llu KB read since: %s\n", static_cast<unsigned long long>(hash),
                             std::chrono::duration<double>(now - ended).count(), static_cast<unsigned long long>((read - scanned_at) >> 10),
                             X::explain_missed(cp.port.ram, cp.port.ram_size, words).c_str());
            }
            // A draw had a program no pass had found: the game is making its next ones now.
            const bool missed = now >= ended + MISSED && renderer.program_missed();
            // (Not only while it reads: it goes on making them of what it has read.)
            if (!missed && ((settled && read - scanned_at < ENOUGH) || now < next)) continue;
            scanned_at = read;
            clock::duration busy{};
            bool any = false;
            u32 pieces = 0;
            for (bool done = false; !done;) {
                std::vector<X::found_program> found;
                const auto from = clock::now();
                {
                    const std::lock_guard still(cp.ram_moves);
                    if (!cp.port.ram) break;
                    done = scan.step(cp.port.ram, cp.port.ram_size, PIECE, found);
                }
                busy += clock::now() - from;
                // Handed over as they are found: a game's load brings two thousand at once, seconds of reading.
                any |= !found.empty();
                if (!found.empty() || done)
                    renderer.programs_found(std::move(found), done, static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(busy).count()));
                // (A rest now and then alone: one of 2 ms is 15 on some hosts, and with one a piece a pass took seconds.)
                std::unique_lock guard(lock);
                if (++pieces % 16 ? quit : wake.wait_for(guard, std::chrono::milliseconds(2), [this] { return quit; })) return;
            }
            interval = any ? clock::duration(LEAST) : std::min<clock::duration>(interval * 2, MOST);
            ended = clock::now();
            next = ended + interval;
            settled = !any;
            if (any) found_at = ended;
        }
    });
}

void xenos_host_renderer::program_watch::stop() {
    if (!thread.joinable() && !disc_thread.joinable()) return;
    {
        const std::lock_guard guard(lock);
        quit = true;
    }
    wake.notify_all();
    if (thread.joinable()) thread.join();
    if (disc_thread.joinable()) disc_thread.join();
}

void xenos_host_renderer::scan_disc() {
    if (!std::exchange(disc_waits, false) || !cp || !worker) return;
    program_watcher.read_disc(*cp, *this);
}

void xenos_host_renderer::program_watch::read_disc(X::core &cp, xenos_host_renderer &host) {
    xenos_render_worker &worker = *host.worker;
    if (disc_thread.joinable()) return;
    u64 size = 0;
    {
        const std::lock_guard still(cp.disc_moves);
        size = cp.disc_image.size();
    }
    {
        const std::lock_guard guard(lock);
        quit = false;
    }
    // (Here, not on the thread: the application asks how far this is as soon as the renderer is attached.)
    if (size && !worker.settled_renderer().disc_was_read(size)) worker.settled_renderer().disc_read(0, size, false);
    disc_thread = std::thread([this, &cp, &host] { look_at_disc(cp, host); });
}

// The game's disc, read through once for the programs it holds as Direct3D makes them (Rise of the Tomb Raider 8,227 pixel programs
// and 437 vertex programs, Far Cry 3 1,259 and 127; a game that packs its files has few: Red Dead Redemption 26), before the machine
// starts: the application holds the machine and shows how far this is (xenos_renderer::shader_progress), and what is found is
// compiled behind the same bar, which its player may leave at any time. The owner, 2026-12-31: a first start may take a quarter of an
// hour; a pipeline compiled in the middle of a fight may not be. Once the machine runs, only while it reads nothing itself. A disc
// put in later is read the same way, behind the game.
void xenos_host_renderer::program_watch::look_at_disc(X::core &cp, xenos_host_renderer &host) {
    name_disc_thread();
    constexpr u64 STEP = 8u << 20;
    xenos_renderer &renderer = host.worker->settled_renderer();
    const u8 *read_image = nullptr; // the one read through last, by its mapping
    u64 read_bytes = 0, last_read = cp.drives_read.load(std::memory_order_relaxed);
    for (;;) {
        const u8 *image = nullptr;
        u64 size = 0;
        {
            const std::lock_guard still(cp.disc_moves);
            image = cp.disc_image.data(), size = cp.disc_image.size();
        }
        if (!size || (image == read_image && size == read_bytes) || renderer.disc_was_read(size)) {
            std::unique_lock guard(lock);
            if (wake.wait_for(guard, std::chrono::milliseconds(500), [this] { return quit; })) return;
            continue;
        }
        const auto began = std::chrono::steady_clock::now();
        u64 programs = 0;
        // The programs of this pass by their hashes: each is given on once, where the pass meets it first.
        std::unordered_set<u64> seen;
        const auto fresh = [&seen](std::vector<X::found_program> &from, size_t begin, size_t end, std::vector<X::found_program> &to) {
            u64 taken = 0;
            for (size_t i = begin; i < end; ++i)
                if (seen.insert(X::shader_hash(from[i].pixel, from[i].words)).second) to.push_back(std::move(from[i])), ++taken;
            return taken;
        };
        // The console's own, in its flash's executables: before the game's, as it draws with them first.
        if (cp.flash_programs)
            if (auto some = std::make_shared<std::vector<X::found_program>>(cp.flash_programs()); !some->empty()) {
                programs += some->size();
                host.run_aside([some](xenos_renderer &r) { r.programs_on_disc(std::move(*some), false, true); });
            }
        // XBOX360_DISC_STREAMS=0 (a test's): the disc as it is alone.
        static const bool in_streams = !(test_env("XBOX360_DISC_STREAMS") && test_env("XBOX360_DISC_STREAMS")[0] == '0');
        // While the machine waits for this pass the computer's cores are free for it: the steps are looked through by several
        // threads, each by itself (look_at_step), and taken in the disc's order. Batman: Arkham City's 56,249 packed parts
        // were 280 s on one thread of a Steam Deck with its other cores idle; Far Cry 3's 421,162 LZMA streams 336 s on one
        // thread of a 15 W laptop and 137 s on six, with the same 5,893 programs found. Beside a running machine one thread
        // looks, as ever. XBOX360_DISC_THREADS=n (a test's): so many.
        static const u32 crew_most = [] {
            if (const char *n = test_env("XBOX360_DISC_THREADS")) return std::clamp<u32>(static_cast<u32>(std::atoi(n)), 1, 16);
            return std::clamp<u32>(std::thread::hardware_concurrency() / 2, 1, 8);
        }();
        std::vector<std::unique_ptr<disc_looker>> lookers;
        lookers.push_back(std::make_unique<disc_looker>());
        disc_looker &mine = *lookers[0];
        u64 lzma_streams = 0, in_lzma = 0;
        u64 package_end = ~0ull, package_lists = 0, in_packages = 0;
        std::vector<u8> package_tail; // what the last list held last, for one that goes on from it in a later step
        u64 streams = 0, in_them = 0;
        // Executables: each file begins a sector, and its image is at most this much of the disc behind it. XBOX360_DISC_REPORT=1
        // (a test's): a line for each.
        constexpr u64 SECTOR = 2048, EXECUTABLE_MOST = 256u << 20;
        static const bool reported = test_env("XBOX360_DISC_REPORT") != nullptr;
        u64 executables = 0, in_executables = 0, executables_shut = 0;
        double executables_s = 0; // what the executables of the disc cost the pass, the search for their keys in it
        std::vector<std::pair<u32, u64>> later; // those that the running hypervisor's keys may open: the image's bytes, where it is
        // An executable's programs, looked for where its own stand (at its words) and where what it holds of the game's files may
        // have them: anywhere, or packed.
        const auto look_in_executable = [&](const std::vector<u8> &loaded, u64 at, std::vector<X::found_program> &found) {
            X::shader_scan scan;
            std::vector<X::found_program> there;
            std::vector<u64> again;
            for (size_t shift = 0; shift < 4 && shift < loaded.size(); ++shift)
                scan.forget_places(), scan.look_on_disc(std::span<const u8>(loaded.data() + shift, loaded.size() - shift), 0, loaded.size() - shift, there, again);
            const size_t as_they_are = there.size();
            u64 inside = 0;
#ifdef EMUSYNE_VULKAN_INFLATES
            if (u64 inside_end = 0; in_streams) inside = look_in_streams(scan, loaded, 0, loaded.size(), inside_end, mine.inflated, there, again);
#endif
            if (u64 inside_end = 0; in_streams) inside += look_in_lzma(scan, loaded, 0, loaded.size(), inside_end, mine.unpacker, mine.unpacked, there, again);
            const u64 bare = fresh(there, 0, as_they_are, found), packed = fresh(there, as_they_are, there.size(), found);
            ++executables, in_executables += bare + packed;
            if (reported)
                std::fprintf(stderr, "[xenos disc] the executable at byte %llu: an image of %zu KB, %llu programs in it as they are, %llu more in the %llu zlib and LZMA streams in it\n",
                             static_cast<unsigned long long>(at), loaded.size() >> 10, static_cast<unsigned long long>(bare), static_cast<unsigned long long>(packed),
                             static_cast<unsigned long long>(inside));
        };
        bool whole = true;
        auto told = began;
        for (u64 from = 0; from < size && whole;) {
            for (u32 waited = 0;; ++waited) {
                {
                    std::unique_lock guard(lock);
                    if (wake.wait_for(guard, std::chrono::milliseconds(waited ? 100 : 0), [this] { return quit; })) return renderer.disc_read(from, size, true);
                }
                const u64 read = cp.drives_read.load(std::memory_order_relaxed);
                if (std::exchange(last_read, read) == read) break;
            }
            // (The machine's drives have read nothing: it has not started. Four steps a thread at a time, so that one slow
            // step does not leave the others waiting, and the disc's lock is not held long.)
            const u32 threads = last_read ? 1 : crew_most;
            const u32 steps = static_cast<u32>(std::min<u64>((size - from + STEP - 1) / STEP, threads == 1 ? 1 : threads * 4));
            while (lookers.size() < threads) lookers.push_back(std::make_unique<disc_looker>());
            std::vector<disc_step> looked(steps);
            std::vector<std::vector<X::found_program>> given(steps);
            bool ended = false;
            {
                const std::lock_guard still(cp.disc_moves);
                if (cp.disc_image.data() != image || cp.disc_image.size() != size) whole = false;
                else {
                    const std::span<const u8> disc = cp.disc_image;
                    // An image on a hard disk is read fastest in its own order (Mirror's Edge's from a USB hard disk: 91 s by
                    // one thread, 435 s by six that each read their own step, 73 s by six behind one that reads): the
                    // pass's own thread brings each step's bytes in, one step behind the other, and a step is looked through
                    // once they are in memory.
                    std::mutex turn;
                    std::condition_variable brought;
                    u32 next = 0, ready = threads == 1 ? steps : 0;
                    bool stop = false;
                    std::atomic<u32> done{0};
                    // How far each step may read: to the end of the last file it touches, as no stream, package or executable goes on
                    // in the next one. A file that cannot be read ends the pass: the disc is looked through again at the next start.
                    std::vector<u64> reach(steps, size);
                    const auto needed = [&](u32 i) {
                        const u64 at = from + u64{i} * STEP;
                        if (cp.disc_needed) reach[i] = cp.disc_needed(at, std::min(at + STEP, size));
                        return reach[i] != 0;
                    };
                    if (threads == 1) stop = !needed(0);
                    // The pass's own thread, between its steps: how far the pass is, and whether it is to end.
                    const auto between = [&] {
                        renderer.disc_read(std::min(from + u64{done.load(std::memory_order_relaxed)} * STEP, size), size, false);
                        {
                            const std::lock_guard guard(lock);
                            if (!quit) return false;
                        }
                        {
                            const std::lock_guard held(turn);
                            stop = true;
                        }
                        brought.notify_all();
                        return true;
                    };
                    const auto look = [&](disc_looker &with, bool own) {
                        for (;;) {
                            u32 i = 0;
                            {
                                std::unique_lock held(turn);
                                brought.wait(held, [&] { return stop || next < ready || next >= steps; });
                                if (stop || next >= steps) return;
                                if ((i = next++) + 1 >= steps) brought.notify_all();
                            }
                            const u64 at = from + u64{i} * STEP;
                            look_at_step(disc.first(reach[i]), at, std::min(at + STEP, size), STEP, in_streams, with, looked[i]);
                            done.fetch_add(1, std::memory_order_relaxed);
                            if (own && between()) return;
                        }
                    };
                    std::vector<std::thread> crew;
                    for (u32 t = 1; t < threads && t < steps; ++t)
                        crew.emplace_back([&look, with = lookers[t].get()] {
                            name_disc_thread();
                            look(*with, false);
                        });
                    for (u32 i = 0; i < steps && threads > 1; ++i) {
                        constexpr u64 PAGE = 4096;
                        if (!needed(i)) {
                            {
                                const std::lock_guard held(turn);
                                stop = true;
                            }
                            brought.notify_all();
                            break;
                        }
                        for (u64 at = from + u64{i} * STEP, end = std::min(at + STEP, size); at < end; at += PAGE) static_cast<void>(*static_cast<const volatile u8 *>(disc.data() + at));
                        {
                            const std::lock_guard held(turn);
                            ready = i + 1;
                        }
                        brought.notify_one();
                        if (between()) break;
                    }
                    look(mine, true);
                    for (std::thread &t : crew) t.join();
                    ended = stop;
                    for (u32 i = 0; i < steps && !ended; ++i) {
                        disc_step &s = looked[i];
                        std::vector<X::found_program> &found = given[i];
                        const u64 at = from + u64{i} * STEP, end = std::min(at + STEP, size);
                        fresh(s.found, 0, s.ends[0], found);
                        in_them += fresh(s.found, s.ends[0], s.ends[1], found), streams += s.streams;
                        in_lzma += fresh(s.found, s.ends[1], s.ends[2], found), lzma_streams += s.lzma_streams;
                        // A list that goes on from the last one of a step before: what that one held last and what this step's
                        // first hold first, looked through together, as one thread has them in one piece.
                        if (s.seam.first != ~0ull && s.seam.first == package_end && !package_tail.empty()) {
                            package_tail.insert(package_tail.end(), s.seam.head.begin(), s.seam.head.end());
                            X::shader_scan scan;
                            std::vector<X::found_program> between;
                            std::vector<u64> again;
                            for (size_t shift = 0; shift < 4 && shift < package_tail.size(); ++shift)
                                scan.forget_places(), scan.look_on_disc(std::span<const u8>(package_tail.data() + shift, package_tail.size() - shift), 0, package_tail.size() - shift, between, again);
                            in_packages += fresh(between, 0, between.size(), found);
                        }
                        in_packages += fresh(s.found, s.ends[2], s.found.size(), found), package_lists += s.package_lists;
                        if (s.package_lists) package_end = s.package_end, package_tail = std::move(s.seam.tail);
                        if (cp.executable_image)
                            for (u64 x = (at + SECTOR - 1) / SECTOR * SECTOR; x + 4 <= end; x += SECTOR) {
                                if (std::memcmp(image + x, "XEX2", 4)) continue;
                                bool with_running = false;
                                const auto asked = std::chrono::steady_clock::now();
                                const std::vector<u8> loaded = cp.executable_image(cp.disc_image.subspan(x, std::min(reach[i] - x, EXECUTABLE_MOST)), {}, with_running);
                                const auto spent = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - asked).count(); };
                                if (loaded.empty()) {
                                    executables_s += spent();
                                    ++executables_shut;
                                    // (The image's bytes: in its security block, which its header's word at 16 places.)
                                    if (const u64 security = x + (u32{image[x + 16]} << 24 | u32{image[x + 17]} << 16 | u32{image[x + 18]} << 8 | image[x + 19]); with_running && security + 8 <= reach[i])
                                        later.emplace_back(u32{image[security + 4]} << 24 | u32{image[security + 5]} << 16 | u32{image[security + 6]} << 8 | image[security + 7], x);
                                    if (reported)
                                        std::fprintf(stderr, "[xenos disc] the executable at byte %llu: not read%s (%.0f ms)\n", static_cast<unsigned long long>(x), with_running ? " yet" : "",
                                                     1000 * spent());
                                    continue;
                                }
                                look_in_executable(loaded, x, found);
                                executables_s += spent();
                            }
                        // (What a stream or an executable read beyond the step goes with the steps it lies in.)
                        if (cp.disc_looked) cp.disc_looked(at, end - at);
                    }
                }
            }
            if (ended) return renderer.disc_read(from, size, true);
            if (!whole) break;
            for (u32 i = 0; i < steps; ++i) {
                programs += given[i].size();
                if (given[i].empty()) continue;
                // (A std::function's target is copied: the programs behind a pointer.)
                auto some = std::make_shared<std::vector<X::found_program>>(std::move(given[i]));
                host.run_aside([some](xenos_renderer &r) { r.programs_on_disc(std::move(*some), false); });
            }
            from += u64{steps} * STEP;
            renderer.disc_read(std::min(from, size), size, false);
            // A line now and then for whoever reads the log: a disc's pass is minutes with nothing else said.
            if (const auto now = std::chrono::steady_clock::now(); from < size && now - told >= std::chrono::seconds(10)) {
                told = now;
                std::fprintf(stderr, "[xenos disc] %llu of %llu MB read, %llu programs so far, %.0f s\n", static_cast<unsigned long long>(from >> 20),
                             static_cast<unsigned long long>(size >> 20), static_cast<unsigned long long>(programs), std::chrono::duration<double>(now - began).count());
            }
        }
        if (!whole) {
            renderer.disc_read(0, 0, true);
            continue;
        }
        read_image = image, read_bytes = size;
        std::fprintf(stderr, "[xenos disc] %llu programs in the %llu MB of the game's disc, read in %.1f s\n", static_cast<unsigned long long>(programs),
                     static_cast<unsigned long long>(size >> 20), std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
        if (streams)
            std::fprintf(stderr, "[xenos disc] %llu of them in the %llu zlib streams on it\n", static_cast<unsigned long long>(in_them), static_cast<unsigned long long>(streams));
        if (lzma_streams)
            std::fprintf(stderr, "[xenos disc] %llu of them in the %llu LZMA streams on it\n", static_cast<unsigned long long>(in_lzma), static_cast<unsigned long long>(lzma_streams));
        if (package_lists)
            std::fprintf(stderr, "[xenos disc] %llu of them in the %llu packed parts of Unreal Engine 3's packages on it\n", static_cast<unsigned long long>(in_packages),
                         static_cast<unsigned long long>(package_lists));
        if (executables || executables_shut)
            std::fprintf(stderr, "[xenos disc] %llu of them in the %llu executables on it, read as the console loads them; %llu more executables not read, %zu of them to try with the running console's keys; %.1f s for all of them\n",
                         static_cast<unsigned long long>(in_executables), static_cast<unsigned long long>(executables), static_cast<unsigned long long>(executables_shut), later.size(),
                         executables_s);
        host.run_aside([](xenos_renderer &r) { r.programs_on_disc({}, true); });
        // Those the flash's keys did not open, once the machine's kernel runs (its drives have read: the hypervisor in RAM is the
        // updated one by then, long before a game's executable is loaded). The largest first, which is the game's; the hypervisor is
        // looked through for the first two alone (a third of a second each, or two for one in LZX), the rest by the keys found.
        std::sort(later.begin(), later.end(), std::greater<>());
        for (bool tried = later.empty(); !tried;) {
            {
                std::unique_lock guard(lock);
                if (wake.wait_for(guard, std::chrono::milliseconds(250), [this] { return quit; })) return;
            }
            if (!cp.drives_read.load(std::memory_order_relaxed)) continue;
            constexpr size_t HYPERVISOR = 0x40000;
            std::vector<u8> hypervisor;
            {
                const std::lock_guard still(cp.ram_moves);
                if (cp.port.ram && cp.port.ram_size >= HYPERVISOR) hypervisor.assign(cp.port.ram, cp.port.ram + HYPERVISOR);
            }
            if (hypervisor.empty()) continue;
            tried = true;
            const auto from = std::chrono::steady_clock::now();
            const u64 before = in_executables, opened_before = executables;
            std::vector<X::found_program> found;
            for (size_t i = 0; i < later.size(); ++i) {
                const std::lock_guard still(cp.disc_moves);
                if (cp.disc_image.data() != image || cp.disc_image.size() != size) break;
                const u64 at = later[i].second, end = cp.disc_needed ? cp.disc_needed(at, at + 1) : size;
                if (!end) continue;
                bool with_running = false;
                const std::vector<u8> loaded = cp.executable_image(cp.disc_image.subspan(at, std::min(end - at, EXECUTABLE_MOST)), i < 2 ? std::span<const u8>(hypervisor) : std::span<const u8>(), with_running);
                if (!loaded.empty()) look_in_executable(loaded, at, found);
                if (cp.disc_looked) cp.disc_looked(at, std::min(end - at, EXECUTABLE_MOST));
            }
            std::fprintf(stderr, "[xenos disc] %llu more programs in %llu executables that the running console's keys opened, %.1f s after its kernel was up\n",
                         static_cast<unsigned long long>(in_executables - before), static_cast<unsigned long long>(executables - opened_before),
                         std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count());
            if (!found.empty()) {
                auto some = std::make_shared<std::vector<X::found_program>>(std::move(found));
                host.run_aside([some](xenos_renderer &r) { r.programs_on_disc(std::move(*some), false); });
            }
        }
    }
}

void xenos_host_renderer::flip_stats::print(const char *when) {
    if (us.empty()) return;
    std::vector<u32> v = us;
    std::sort(v.begin(), v.end());
    const auto at = [&](double p) { return v[std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size())))] / 1000.0; };
    std::fprintf(stderr, "[xenos display] flip to picture ready%s: %llu pictures, p10 %.1f p50 %.1f p90 %.1f p99 %.1f ms, worst %.1f; flips never shown %llu\n", when,
                 static_cast<unsigned long long>(pictures), at(0.1), at(0.5), at(0.9), at(0.99), v.back() / 1000.0, static_cast<unsigned long long>(skipped));
}

void xenos_host_renderer::note_published(u64 flips, u64 flip_at, u64 frame) {
    if (!flips || flips <= flip_times.last) return;
    const u64 now = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
    if (flip_times.last) {
        flip_times.skipped += flips - flip_times.last - 1;
        ++flip_times.pictures;
        flip_times.us.push_back(static_cast<u32>(std::min<u64>(now > flip_at ? (now - flip_at) / 1000 : 0, 10'000'000)));
        static const bool often = test_env("XBOX360_FLIP_STATS") != nullptr;
        if (flip_times.us.size() >= 600) {
            if (often) flip_times.print((" (to refresh " + std::to_string(frame) + ")").c_str());
            flip_times.us.clear();
        }
    }
    flip_times.last = flips;
}

void xenos_host_renderer::film_picture(i32 slot, u64 frame) {
    static const char *const asked = test_env("XBOX360_FILM");
    if (!asked) return;
    if (!film.every) {
        film.path = asked;
        const size_t comma = film.path.find(',');
        unsigned long long from = 0, to = 0, every = 0;
        if (comma == std::string::npos || std::sscanf(asked + comma + 1, "%llu,%llu,%llu", &from, &to, &every) != 3 || !every) {
            std::fprintf(stderr, "[xenos display] XBOX360_FILM=path,from,to,every: not read; nothing filmed\n");
            every = 1, from = to = 0;
        }
        film.path.resize(std::min(comma, film.path.size()));
        film.from = from, film.to = to, film.every = every;
    }
    // One picture a slot of `every` refreshes, the first that comes in it (a game at 20 pictures a second need not draw on
    // the refreshes that begin them).
    if (frame < film.from || frame >= film.to) return;
    const u64 in = (frame - film.from) / film.every;
    if (film.slots_done > in) return;
    film.slots_done = in + 1;
    frame = film.from + in * film.every;
    // (One kept free to compose into, with the one shown: a writer behind misses pictures, the game none.)
    if (film.queue.size() + 2 >= displays.size()) {
        ++film.missed;
        return;
    }
    ++displays[slot].held;
    film.queue.emplace_back(slot, frame);
    if (!film.writer.joinable()) film.writer = std::thread([this] { film_loop(); });
    film.ready.notify_one();
}

void xenos_host_renderer::film_loop() {
    FILE *f = std::fopen(film.path.c_str(), "wb");
    if (!f) std::fprintf(stderr, "[xenos display] XBOX360_FILM: %s could not be opened\n", film.path.c_str());
    std::unique_lock guard(display_lock);
    for (;;) {
        film.ready.wait(guard, [&] { return film.quit || !film.queue.empty(); });
        if (film.queue.empty()) break;
        const auto [slot, frame] = film.queue.front();
        const xenos_renderer::display_image image = displays[slot].image;
        guard.unlock();
        const u32 head[4] = {static_cast<u32>(frame), image.width, image.height, 0};
        const bool ok = f && image.pixels && std::fwrite(head, sizeof head, 1, f) == 1 &&
                        std::fwrite(image.pixels, static_cast<size_t>(image.width) * image.height * 4, 1, f) == 1;
        guard.lock();
        film.queue.pop_front();
        --displays[slot].held;
        ++(ok ? film.written : film.missed);
    }
    if (f) std::fclose(f);
}

void xenos_host_renderer::film_end() {
    if (!film.writer.joinable()) return;
    {
        const std::lock_guard guard(display_lock);
        film.quit = true;
    }
    film.ready.notify_one();
    film.writer.join();
    std::fprintf(stderr, "[xenos display] XBOX360_FILM: %llu pictures written, %llu missed\n", static_cast<unsigned long long>(film.written),
                 static_cast<unsigned long long>(film.missed));
}

i32 xenos_host_renderer::claim_display(const X::present_request &r) {
    std::lock_guard guard(display_lock);
    i32 best = -1;
    // A picture held for a flip goes last, and one a newer picture of the same buffer replaces is held no more.
    for (auto &d : displays)
        if (d.waiting && r.hold && d.address == r.address) d.waiting = false;
    for (i32 slot = 0; slot < static_cast<i32>(displays.size()); ++slot) {
        const display_record &d = displays[slot];
        if (d.composing || d.held || slot == newest_display) continue;
        if (best < 0 || d.waiting < displays[best].waiting || (d.waiting == displays[best].waiting && d.sequence < displays[best].sequence)) best = slot;
    }
    if (best < 0) return best;
    display_record &d = displays[best];
    if (d.sequence && !d.shown && !d.waiting) unshown.fetch_add(1, std::memory_order_relaxed);
    d.composing = true;
    d.waiting = false;
    d.sequence = d.due = 0; // (no picture to choose until published)
    d.ticket = r.ticket;
    d.address = r.address;
    return best;
}

void xenos_host_renderer::publish(i32 slot, const flip &f) {
    display_record &d = displays[slot];
    d.sequence = f.sequence;
    d.flips = f.flips;
    d.due = f.due;
    d.waiting = false;
    d.shown = false;
    d.published = std::chrono::steady_clock::now();
    if (f.due) {
        const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(d.published.time_since_epoch()).count());
        due_lags[due_lags_next++ % due_lags.size()] = now > f.due ? now - f.due : 0;
        if (due_lags_next % 32 == 0) {
            const u32 n = std::min<u32>(due_lags_next, static_cast<u32>(due_lags.size()));
            std::array<u64, 256> sorted = due_lags;
            std::sort(sorted.begin(), sorted.begin() + n);
            due_lag.store(sorted[n * 98 / 100], std::memory_order_relaxed);
            due_lag_p90.store(sorted[n * 90 / 100], std::memory_order_relaxed);
            due_lag_p50.store(sorted[n / 2], std::memory_order_relaxed);
        }
    }
    if (newest_display < 0 || f.sequence > displays[newest_display].sequence || slot == newest_display) newest_display = slot;
    published_sequence = std::max(published_sequence, f.sequence);
    note_published(f.flips, f.flip_at, f.frame);
    film_picture(slot, f.frame);
}

void xenos_host_renderer::expect(u64 sequence, u64 due) {
    if (!due) return;
    dues[dues_next++ % dues.size()] = {sequence, due};
    seen_due = std::max(seen_due, due);
}

bool xenos_host_renderer::show_hook(void *context, u64 ticket, u64 flips, u64 flip_at, u64 due, u64 frame) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    struct request {
        xenos_host_renderer *self;
        flip f;
        bool ok;
    } q{&self, {ticket, 0, flips, flip_at, due, frame}, false};
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        xenos_host_renderer *s = q.self;
        {
            std::lock_guard guard(s->display_lock);
            for (i32 slot = 0; slot < static_cast<i32>(s->displays.size()) && !q.ok; ++slot) {
                const display_record &d = s->displays[slot];
                if (d.ticket != q.f.ticket) continue;
                q.f.sequence = ++s->present_sequence;
                s->expect(q.f.sequence, q.f.due);
                if (d.composing) s->flips_wanted.push_back(q.f);
                else s->publish(slot, q.f);
                q.ok = true;
            }
        }
        if (q.ok) s->display_published.notify_all();
        return 0;
    }, &q);
    return q.ok;
}

X::present_result xenos_host_renderer::present_hook(void *context, const X::present_request &r) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    struct request {
        xenos_host_renderer *self;
        X::present_request r;
        X::present_result what;
    } q{&self, r, X::present_result::no};
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        xenos_host_renderer *s = q.self;
        if (!s->worker) return 0;
        // Every slot composing or held: this frame's picture not composed (the last one stays shown).
        const i32 slot = s->claim_display(q.r);
        if (slot < 0) {
            q.what = X::present_result::full;
            return 0;
        }
        u64 sequence;
        {
            std::lock_guard guard(s->display_lock);
            sequence = q.r.hold ? 0 : ++s->present_sequence; // a held picture's comes with its flip
            if (!q.r.hold) s->expect(sequence, q.r.due);
        }
        const bool share = s->share_display.load(std::memory_order_relaxed);
        // Numbered with the hand-overs (the scan-out's job queues this while the CP hands over).
        const std::lock_guard numbering(s->submit_lock);
        ++s->queued;
        // (A window that shows the image itself takes no pixels but for a screenshot: read_display. XBOX360_FILM takes each picture's.)
        const bool pixels = !share || !s->film.path.empty();
        s->worker->run([s, slot, sequence, share, pixels, r = q.r, core = s->cp](xenos_renderer &renderer) {
            renderer.memory = &core->port;
            std::string error;
            const bool ok = renderer.present(r, static_cast<u32>(slot), share, pixels, [s, slot, &renderer, hold = r.hold, f = flip{r.ticket, sequence, r.flips, r.flip_at, r.due, r.frame}] {
                {
                    std::lock_guard guard(s->display_lock);
                    display_record &d = s->displays[slot];
                    d.composing = false;
                    d.image = renderer.display_info(static_cast<u32>(slot));
                    if (!hold) s->publish(slot, f);
                    else {
                        const auto wanted = std::find_if(s->flips_wanted.begin(), s->flips_wanted.end(), [&](const flip &k) { return k.ticket == f.ticket; });
                        d.waiting = wanted == s->flips_wanted.end();
                        if (!d.waiting) {
                            s->publish(slot, *wanted);
                            s->flips_wanted.erase(wanted);
                        }
                    }
                }
                s->display_published.notify_all();
            }, error);
            if (!ok) {
                static bool told = false;
                if (!told) told = true, std::fprintf(stderr, "%s\n", error.c_str());
                std::lock_guard guard(s->display_lock);
                s->displays[slot].composing = false;
                s->displays[slot].ticket = 0;
                std::erase_if(s->flips_wanted, [&](const flip &k) { return k.ticket == r.ticket; });
                // (No picture comes for its number: who waits for it goes on with the last one.)
                s->published_sequence = std::max(s->published_sequence, sequence);
                s->display_published.notify_all();
            }
            s->presented.store(renderer.presents, std::memory_order_relaxed);
            s->presented_from_gpu.store(renderer.presents_from_gpu, std::memory_order_relaxed);
        });
        q.what = X::present_result::queued;
        return 0;
    }, &q);
    return q.what;
}

bool xenos_host_renderer::take_picture_hook(void *context, u32 *out, u32 stride, u32 width, u32 height, bool wait) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    struct request {
        xenos_host_renderer *self;
        u32 *out;
        u32 stride, width, height;
        bool wait, ok;
    } q{&self, out, stride, width, height, wait, false};
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        xenos_host_renderer *s = q.self;
        if (!s->worker || !q.out) return 0;
        if (q.wait) {
            // The last picture presented, done: every batch before it retired.
            u64 last;
            {
                std::lock_guard guard(s->display_lock);
                last = s->present_sequence;
            }
            u64 ran;
            {
                const std::lock_guard numbering(s->submit_lock);
                ++s->queued;
                ran = s->worker->run([](xenos_renderer &renderer) { renderer.complete(true); });
            }
            s->worker->wait_for(ran);
            std::unique_lock guard(s->display_lock);
            s->display_published.wait_for(guard, std::chrono::milliseconds(200), [&] { return s->published_sequence >= last; });
        }
        std::lock_guard guard(s->display_lock);
        if (s->newest_display < 0) return 0;
        const xenos_renderer::display_image &image = s->displays[s->newest_display].image;
        if (!image.pixels) return 0;
        const u32 columns = std::min(q.width, image.width);
        for (u32 y = 0; y < q.height; ++y) {
            u32 *row = q.out + static_cast<size_t>(y) * q.stride;
            if (y < image.height) {
                std::memcpy(row, image.pixels + static_cast<size_t>(y) * image.width, static_cast<size_t>(columns) * 4);
                std::fill(row + columns, row + q.width, 0xff000000u);
            } else {
                std::fill(row, row + q.width, 0xff000000u);
            }
        }
        q.ok = true;
        return 0;
    }, &q);
    return q.ok;
}

void xenos_host_renderer::take_back_hook(void *context, u8 *ram, const u32 *pages, const u64 *serials, u32 count, bool *done, u64 *wait_for) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    struct request {
        xenos_host_renderer *self;
        u8 *ram;
        const u32 *pages;
        const u64 *serials;
        u32 count;
        bool *done;
        u64 wait_for;
    } r{&self, ram, pages, serials, count, done, 0};
    // (On this thread, outside the VM: the copies are the host's memory. The renderer's own lock, not its worker.)
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        if (q.self->worker) q.self->worker->settled_renderer().take_back(q.ram, q.pages, q.serials, q.count, q.done, q.wait_for);
        return 0;
    }, &r);
    *wait_for = r.wait_for;
}

bool xenos_host_renderer::wait_finished_hook(void *context, u64 submission, u32 most_us) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    if (!most_us) return self.worker && self.worker->settled_renderer().finished_to(submission); // (a look: neither out of the VM nor a sleep)
    struct request {
        xenos_host_renderer *self;
        u64 submission;
        u32 most_us;
        bool ok;
    } r{&self, submission, most_us, false};
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        q.ok = q.self->worker && q.self->worker->settled_renderer().wait_finished(q.submission, q.most_us);
        return 0;
    }, &r);
    return r.ok;
}

bool xenos_host_renderer::release_kept_hook(void *context, u32 begin, u32 end, u32 *out_begin, u32 *out_end, char *why, size_t why_size) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    struct request {
        xenos_host_renderer *self;
        u32 begin, end, out_begin, out_end;
        bool ok;
        char error[240];
    } q{&self, begin, end, 0, 0, false, {}};
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        if (!q.self->worker) {
            std::snprintf(q.error, sizeof q.error, "xenos renderer: kept resolves released with no renderer");
            return 0;
        }
        std::string error;
        q.ok = q.self->run_waited([&q](xenos_renderer &renderer, std::string &e) {
            renderer.memory = &q.self->cp->port;
            return renderer.release_kept(q.begin, q.end, q.out_begin, q.out_end, e);
        }, error);
        if (!q.ok) std::snprintf(q.error, sizeof q.error, "%s", error.c_str());
        return 0;
    }, &q);
    if (!q.ok) std::snprintf(why, why_size, "%s", q.error);
    *out_begin = q.out_begin, *out_end = q.out_end;
    return q.ok;
}

bool xenos_host_renderer::wait_display_since(std::chrono::steady_clock::time_point since, std::chrono::steady_clock::time_point until) {
    std::unique_lock guard(display_lock);
    return display_published.wait_until(guard, until, [&] { return newest_display >= 0 && displays[newest_display].published >= since; });
}

bool xenos_host_renderer::wait_display_due(u64 due_by, std::chrono::steady_clock::time_point until) {
    std::unique_lock guard(display_lock);
    return display_published.wait_until(guard, until, [&] {
        // None due later asked for yet: one more due by then may still come.
        if (seen_due <= due_by) return false;
        u64 target = 0;
        for (const auto &[sequence, due] : dues)
            if (due && due <= due_by) target = std::max(target, sequence);
        return !target || published_sequence >= target;
    });
}

void xenos_host_renderer::mark_shown(u32 slot, u64 sequence) {
    std::lock_guard guard(display_lock);
    if (slot < displays.size() && displays[slot].sequence == sequence) displays[slot].shown = true;
}

bool xenos_host_renderer::acquire_display(host_shown_display &shown, u64 due_by) {
    std::lock_guard guard(display_lock);
    if (newest_display < 0) return false;
    i32 chosen = newest_display;
    if (due_by && displays[newest_display].due > due_by) {
        i32 best = -1;
        for (i32 slot = 0; slot < static_cast<i32>(displays.size()); ++slot) {
            const display_record &r = displays[slot];
            if (r.composing || r.waiting || !r.sequence || !r.due || r.due > due_by) continue;
            if (best < 0 || r.sequence > displays[best].sequence) best = slot;
        }
        if (best >= 0) chosen = best;
    }
    display_record &d = displays[chosen];
    ++d.held;
    shown = {static_cast<u32>(chosen), d.sequence, d.image.generation, d.image.texture, d.image.memory_fd, d.image.memory_size,
             d.image.memory_type, d.image.device_uuid, d.image.width, d.image.height, host_shown_display::sixths_one};
    shown.flips = d.flips;
    return true;
}

void xenos_host_renderer::release_display(u32 slot) {
    std::lock_guard guard(display_lock);
    if (slot < displays.size() && displays[slot].held) --displays[slot].held;
}

bool xenos_host_renderer::read_display(u32 slot, std::vector<u32> &rgba, u32 &width, u32 &height) {
    xenos_renderer::display_image image;
    {
        std::lock_guard guard(display_lock);
        if (slot >= displays.size() || !displays[slot].held) return false;
        image = displays[slot].image;
    }
    if (!image.width || !image.height) return false;
    // Held, so nothing is composed into it. Its words 0xAARRGGBB, copied from the image now where they were not with the picture.
    width = image.width, height = image.height;
    std::vector<u32> read;
    if (!image.pixels) {
        std::string error;
        if (!run_waited([&](xenos_renderer &renderer, std::string &) { return renderer.read_display(slot, read); }, error) || read.size() < size_t{width} * height) return false;
    }
    const u32 *const from = image.pixels ? image.pixels : read.data();
    rgba.resize(size_t{width} * height);
    for (size_t i = 0; i < rgba.size(); ++i) {
        const u32 v = from[i];
        rgba[i] = 0xff000000u | (v & 0xff00u) | (v >> 16 & 0xffu) | (v & 0xffu) << 16;
    }
    return true;
}

void xenos_host_renderer::run_aside(std::function<void(xenos_renderer &)> job) {
    const std::lock_guard numbering(submit_lock);
    const u64 number = ++queued;
    worker->run([this, number, job = std::move(job)](xenos_renderer &renderer) {
        job(renderer);
        const std::lock_guard guard(results_lock);
        results[number] = job_result{true, {}, {}};
    });
}

bool xenos_host_renderer::run_waited(std::function<bool(xenos_renderer &, std::string &)> job, std::string &error) {
    if (!worker) {
        error = "xenos renderer: not attached";
        return false;
    }
    struct outcome {
        bool ok{};
        std::string error;
    };
    auto result = std::make_shared<outcome>();
    std::unique_lock numbering(submit_lock);
    const u64 number = ++queued;
    const u64 ran = worker->run([this, number, result, job = std::move(job)](xenos_renderer &renderer) {
        result->ok = job(renderer, result->error);
        std::lock_guard guard(results_lock);
        results[number] = job_result{true, {}, {}};
    });
    numbering.unlock();
    worker->wait_for(ran);
    if (!result->ok) error = result->error;
    return result->ok;
}

bool xenos_host_renderer::seed(std::shared_ptr<const X::edram_seeds> seeds, std::string &error) {
    return run_waited([seeds](xenos_renderer &renderer, std::string &e) { return renderer.seed_edram(*seeds, e); }, error);
}

void xenos_host_renderer::set_wireframe(bool on) {
    std::string unused;
    run_waited([on](xenos_renderer &renderer, std::string &) {
        renderer.wireframe = on;
        return true;
    }, unused);
}

bool xenos_host_renderer::snapshot_hook(void *context, const char *path, char *why, size_t why_size) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    // On the host, as settle: only this plain request crosses.
    struct request {
        xenos_host_renderer *self;
        const char *path;
        bool ok;
        char error[240];
    } r{&self, path, false, {}};
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        std::string error;
        const std::string where = q.path;
        q.ok = q.self->run_waited([where](xenos_renderer &renderer, std::string &e) { return renderer.snapshot_edram(where, e); }, error);
        if (!q.ok) std::snprintf(q.error, sizeof q.error, "%s", error.c_str());
        return 0;
    }, &r);
    if (!r.ok) std::snprintf(why, why_size, "%s", r.error);
    return r.ok;
}

void xenos_host_renderer::detach() {
    if (const u64 n = presented.load(std::memory_order_relaxed))
        std::fprintf(stderr, "[xenos display] %llu pictures composed on the GPU, %llu of them from the renderer's own copy of the front buffer\n",
                     static_cast<unsigned long long>(n), static_cast<unsigned long long>(presented_from_gpu.load(std::memory_order_relaxed)));
    film_end();
    flip_times.print(" (at the end)");
    program_watcher.stop();
    cp_core.stop();
    if (cp && !machine_gone) cp->renderer = {}, cp->stop_readers = {};
    cp = nullptr;
    worker.reset();
    if (vk) vk->destroy();
    vk.reset();
    results.clear();
}

void xenos_host_renderer::recycler::give(std::shared_ptr<void> &&list) {
    {
        const std::lock_guard guard(lock);
        lists.push_back(std::move(list));
        if (!thread.joinable())
            thread = std::thread([this] {
#if defined(__APPLE__)
                pthread_setname_np("xenos-recycle");
#elif !defined(_WIN32)
                pthread_setname_np(pthread_self(), "xenos-recycle");
#endif
                std::unique_lock guard(lock);
                for (;;) {
                    wake.wait(guard, [this] { return stopping || !lists.empty(); });
                    if (lists.empty()) return;
                    std::shared_ptr<void> next = std::move(lists.front());
                    lists.pop_front();
                    guard.unlock();
                    next.reset();
                    guard.lock();
                }
            });
    }
    wake.notify_one();
}
xenos_host_renderer::recycler::~recycler() {
    {
        const std::lock_guard guard(lock);
        stopping = true;
    }
    wake.notify_one();
    if (thread.joinable()) thread.join();
}

u64 xenos_host_renderer::flush_hook(void *context, X::command_list &commands) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    struct request {
        xenos_host_renderer *self;
        std::shared_ptr<X::command_list> batch;
        u64 job;
    } r{&self, std::make_shared<X::command_list>(std::move(commands)), 0};
    commands.clear();
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        xenos_host_renderer *s = q.self;
        const std::lock_guard numbering(s->submit_lock);
        const u64 number = ++s->queued;
        {
            auto &coming = s->worker->settled_renderer().coming;
            const std::lock_guard held(coming.lock);
            coming.batches.push_back({q.batch});
        }
        q.job = s->worker->run([s, batch = q.batch, number, core = s->cp](xenos_renderer &renderer) mutable {
            {
                const std::lock_guard held(renderer.coming.lock);
                renderer.coming.batches.pop_front();
            }
            job_result result;
            const auto from = std::chrono::steady_clock::now();
            // Its resolves reach RAM when the batch retires, on this thread (a GPU's writes land on
            // their own; the CP waits for them where it must: settle).
            renderer.memory = &core->port;
            renderer.retired_out = &s->retired_serial;
            if (!renderer.let_go) renderer.let_go = [s](std::shared_ptr<void> &&done) { s->done_with.give(std::move(done)); };
            renderer.batch_owner = batch;
            renderer.leave_out_unready = core->leave_out_unready.load(std::memory_order_relaxed);
            result.ok = renderer.draw(*batch, result.stores, result.error);
            renderer.batch_owner.reset();
            s->done_with.give(std::move(batch));
            s->busy_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now() - from).count()), std::memory_order_relaxed);
            s->jobs_done.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard guard(s->results_lock);
            s->results[number] = std::move(result);
        });
        if (q.job != number) std::fprintf(stderr, "xenos renderer: job %llu numbered %llu by the worker\n",
                                          static_cast<unsigned long long>(number), static_cast<unsigned long long>(q.job));
        return 0;
    }, &r);
    return r.job;
}

void xenos_host_renderer::times_hook(void *context, u64 &busy, u64 &jobs, u64 &queue_wait) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    busy = self.busy_ns.load(std::memory_order_relaxed);
    jobs = self.jobs_done.load(std::memory_order_relaxed);
    queue_wait = self.worker ? self.worker->waited_ns() : 0;
}

u64 xenos_host_renderer::retired_serial_hook(void *context) {
    return static_cast<xenos_host_renderer *>(context)->retired_serial.load(std::memory_order_acquire);
}

bool xenos_host_renderer::finished_hook(void *context, u64 job) {
    const auto &self = *static_cast<xenos_host_renderer *>(context);
    return self.worker && self.worker->finished_jobs().load(std::memory_order_acquire) >= job;
}

bool xenos_host_renderer::lost_hook(void *context, char *why, size_t why_size) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    if (!self.vk) return false;
    if (self.lose_at && ++self.blanks_asked == self.lose_at)
        self.host(+[](void *p) {
            static_cast<vk_context *>(p)->lost(VK_ERROR_DEVICE_LOST, "the test switch XBOX360_LOSE_DEVICE");
            return 0;
        }, self.vk.get());
    if (!self.vk->device_lost.load(std::memory_order_acquire)) return false;
    // (Written here, on the machine's thread: nothing allocated.)
    std::snprintf(why, why_size, "the GPU was lost (%s answered VK_ERROR_DEVICE_LOST, VkResult -4): the driver or the system reset it, as they do when it "
                                 "is not through with its work in time", self.vk->lost_by());
    return true;
}

bool xenos_host_renderer::recorded_hook(void *context, u64 job) {
    const auto &self = *static_cast<xenos_host_renderer *>(context);
    return self.worker && self.worker->recorded_jobs().load(std::memory_order_acquire) >= job;
}

u64 xenos_host_renderer::write_later_hook(void *context, u32 at, u32 stored) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    struct request {
        xenos_host_renderer *self;
        u32 at, stored;
        u64 job;
    } r{&self, at, stored, 0};
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        xenos_host_renderer *s = q.self;
        const std::lock_guard numbering(s->submit_lock);
        // The last job queued is a list of these not yet begun: one more on it.
        if (s->open_writes && s->open_writes_job == s->queued) {
            std::lock_guard guard(s->open_writes->lock);
            if (!s->open_writes->started) {
                s->open_writes->writes.emplace_back(q.at, q.stored);
                q.job = s->open_writes_job;
                return 0;
            }
        }
        auto list = std::make_shared<later_writes>();
        list->writes.emplace_back(q.at, q.stored);
        const u64 number = ++s->queued;
        s->open_writes = list;
        s->open_writes_job = number;
        q.job = s->worker->run([s, number, list, core = s->cp](xenos_renderer &renderer) {
            std::vector<std::pair<u32, u32>> writes;
            {
                std::lock_guard guard(list->lock);
                list->started = true;
                writes.swap(list->writes);
            }
            renderer.memory = &core->port;
            for (const auto &[at, stored] : writes) renderer.write_after(at, stored);
            if (core->port.memory_written) core->port.memory_written(core->port.context);
            std::lock_guard guard(s->results_lock);
            s->results[number] = job_result{true, {}, {}};
        });
        return 0;
    }, &r);
    return r.job;
}

bool xenos_host_renderer::settle_hook(void *context, u64 job, u8 *ram, u64 ram_size, char *why, size_t why_size) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    // Everything the host allocated stays on the host: the bytes are written into RAM there, and
    // only this plain request crosses (on EL1 the machine's thread cannot free host memory).
    struct request {
        xenos_host_renderer *self;
        u64 job;
        u8 *ram;
        u64 ram_size;
        bool ok;
        char error[240];
    } r{&self, job, ram, ram_size, false, {}};
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        const auto from = std::chrono::steady_clock::now();
        q.self->worker->wait_for(q.job);
        q.self->wait_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - from).count()), std::memory_order_relaxed);
        job_result result;
        bool found = false;
        u64 first_held = 0, last_held = 0, settled_before = 0;
        size_t held = 0;
        {
            std::lock_guard guard(q.self->results_lock);
            held = q.self->results.size();
            if (held) first_held = q.self->results.begin()->first, last_held = q.self->results.rbegin()->first;
            settled_before = q.self->last_settled;
            // This job's result; earlier jobs' (hand-overs nobody settled) are dropped with it,
            // their first failure kept.
            for (auto it = q.self->results.begin(); it != q.self->results.end() && it->first <= q.job;) {
                if (it->first == q.job) {
                    found = true;
                    std::string earlier = std::move(result.error);
                    result = std::move(it->second);
                    if (!earlier.empty()) {
                        result.ok = false;
                        result.error = std::move(earlier);
                    }
                } else if (!it->second.ok && result.error.empty()) {
                    result.error = it->second.error;
                }
                it = q.self->results.erase(it);
            }
            if (found) q.self->last_settled = std::max(q.self->last_settled, q.job);
            // A job a later one's settle already passed (its result went with that one's, as the
            // loop above drops earlier jobs'): done, nothing of its own left. The CP settles an
            // older job after a newer one where something kept the older one's number (Far Cry 3
            // at fixed timing: job 27019 after 27031, ~frame 2,500); this had stopped the machine.
            else if (q.job <= settled_before && result.error.empty()) result.ok = true;
        }
        if (!result.ok) {
            if (result.error.empty())
                std::snprintf(q.error, sizeof q.error,
                              "xenos renderer: job %llu's result is missing (%zu held, jobs %llu to %llu; the last settled %llu; %llu queued)",
                              static_cast<unsigned long long>(q.job), held, static_cast<unsigned long long>(first_held),
                              static_cast<unsigned long long>(last_held), static_cast<unsigned long long>(settled_before),
                              static_cast<unsigned long long>(q.self->queued));
            else std::snprintf(q.error, sizeof q.error, "%s", result.error.c_str());
            return 0;
        }
        for (const auto &st : result.stores) {
            if (u64{st.address} + st.bytes.size() > q.ram_size) {
                std::snprintf(q.error, sizeof q.error, "xenos renderer: a resolve writes %zu bytes at %08x, outside RAM", st.bytes.size(), st.address);
                return 0;
            }
            std::copy(st.bytes.begin(), st.bytes.end(), q.ram + st.address);
        }
        q.ok = true;
        return 0;
    }, &r);
    if (!r.ok) std::snprintf(why, why_size, "%s", r.error);
    return r.ok;
}
#endif
