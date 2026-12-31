#include "render/xenos_replay_vk.h"

#ifdef JSM_VULKAN
#include <chrono>
#include <ctime>
#include <algorithm>
#include <functional>
#include <array>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <unordered_map>
#include <csignal>
#include <string>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <sys/ucontext.h>
#endif

#include "render/vk_context.h"
#include "helpers/test_env.h"
#include "render/xenos_host_renderer_vk.h"
#include "system/xbox360/xenos_cp.h"
#include "system/xbox360/xenos_draw.h"
#include "system/xbox360/xenos_dump.h"
#include "system/xbox360/xenos_tiling.h"
#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"
#if !defined(_WIN32)
#include <dlfcn.h>
#else
// Windows has no dladdr: code addresses print without a symbol's name.
namespace {
struct Dl_info { const char *dli_sname = nullptr; void *dli_saddr = nullptr; };
[[maybe_unused]] int dladdr(const void *, Dl_info *) { return 0; }
} // namespace
#endif

namespace X = XBOX360::XENOS;

namespace {
constexpr u64 RAM_BYTES = 512ull << 20;

// The front buffer as the scan-out reads it: 32-bit pixels, tiled, blue in the first byte. (The display's ARGB2101010
// format, D1GRPH_CONTROL's, is not in a dump yet: such a front buffer, Halo 3's, comes out in wrong colours.)
bool front_picture(const u8 *ram, u32 address, u32 pitch, u32 height, std::vector<u32> &rgba) {
    if (!pitch || !height || pitch > 8192 || height > 8192) return false;
    rgba.assign(size_t{pitch} * height, 0xff000000u);
    for (u32 y = 0; y < height; ++y)
        for (u32 x = 0; x < pitch; ++x) {
            const u64 at = address + 4ull * X::tiled_offset_2d(x, y, pitch, 2);
            if (at + 4 > RAM_BYTES) continue;
            rgba[size_t{y} * pitch + x] = 0xff000000u | u32{ram[at]} << 16 | u32{ram[at + 1]} << 8 | ram[at + 2];
        }
    return true;
}
// Protected RAM (XBOX360_REPLAY_PROTECT, on by default): every page the replay has not been given (an event's
// reads, the dump's RAM, its own resolves' writes) unreadable; a read of one is one the capture did not note,
// recorded here (the page then opened: the replay goes on with zeros there) and reported at the end.
struct protected_ram {
    u8 *base{};
    size_t page{};
    std::vector<u8> known; // a page given (written or restored)
    struct miss {
        u32 address{};
        long event{};
        u64 pc{};
    };
    static constexpr size_t MISS_LIMIT = 4096;
    miss misses[MISS_LIMIT];
    std::atomic<size_t> missed{0};
    std::atomic<long> event{-1};
#if defined(_WIN32)
    void *handler{}; // the vectored exception handler (AddVectoredExceptionHandler)
#else
    struct sigaction old_segv{}, old_bus{};
#endif
};
protected_ram *g_protected{};

// A page's access: none (unseeded), or read and write.
void protect_page(u8 *page, size_t bytes, bool open) {
#if defined(_WIN32)
    DWORD was = 0;
    VirtualProtect(page, bytes, open ? PAGE_READWRITE : PAGE_NOACCESS, &was);
#else
    mprotect(page, bytes, open ? PROT_READ | PROT_WRITE : PROT_NONE);
#endif
}

size_t host_page_bytes() {
#if defined(_WIN32)
    return 4096; // VirtualProtect's granularity on x86-64 Windows
#else
    return static_cast<size_t>(getpagesize());
#endif
}

// A fault in the replay's RAM: the page given, a first read of an unseeded one noted. False when not the RAM's.
bool note_protected_fault(const u8 *addr, bool write, u64 pc) {
    protected_ram *p = g_protected;
    if (!p || addr < p->base || addr >= p->base + RAM_BYTES) return false;
    const size_t index = static_cast<size_t>(addr - p->base) / p->page;
    protect_page(p->base + index * p->page, p->page, true);
    if (!write && !p->known[index]) {
        const size_t n = p->missed.fetch_add(1, std::memory_order_relaxed);
        if (n < protected_ram::MISS_LIMIT) p->misses[n] = {static_cast<u32>(addr - p->base), p->event.load(std::memory_order_relaxed), pc};
    }
    p->known[index] = 1;
    return true;
}

#if defined(_WIN32)
LONG CALLBACK protected_fault(EXCEPTION_POINTERS *e) {
    const EXCEPTION_RECORD &r = *e->ExceptionRecord;
    if (r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r.NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    // ExceptionInformation: 0 a read, 1 a write, 8 an execute; then the address.
    return note_protected_fault(reinterpret_cast<const u8 *>(r.ExceptionInformation[1]), r.ExceptionInformation[0] == 1,
                                static_cast<u64>(e->ContextRecord->Rip))
               ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
#else
void protected_fault(int sig, siginfo_t *info, void *context) {
    bool write = false;
    u64 pc = 0;
#if defined(__APPLE__) && defined(__aarch64__)
    const auto *uc = static_cast<const ucontext_t *>(context);
    write = (uc->uc_mcontext->__es.__esr >> 6) & 1; // a data abort's WnR
    pc = uc->uc_mcontext->__ss.__pc;
#else
    (void)context;
#endif
    if (note_protected_fault(static_cast<const u8 *>(info->si_addr), write, pc)) return;
    // Not the replay's RAM: as it would have been.
    protected_ram *p = g_protected;
    struct sigaction &old = sig == SIGBUS ? p->old_bus : p->old_segv;
    sigaction(sig, &old, nullptr);
}
#endif

// The live run's retirements (dump_event::retired): the replay's command processor asks its renderer which
// resolves have retired; answered with as many of the replay's own as the live run's renderer had retired as the
// event began (from the replay's first resolve's serial), so the same ones are pending and textures over them are
// read as live read them (from the GPU copy). Where the dump has none recorded, the renderer's own answer.
struct live_retired {
    u64 (*renderer)(void *context){};
    u64 base{}, count{~0ull};
};
live_retired g_live_retired;
u64 replay_retired(void *context) {
    const u64 own = g_live_retired.renderer ? g_live_retired.renderer(context) : 0;
    return g_live_retired.count == ~0ull ? own : g_live_retired.base + g_live_retired.count;
}

// Which pages of RAM are older than a resolve kept on the GPU, as the machine has them for its command processor
// (XBOX360::core::mark_kept, take_back): nothing is trapped here, as no CPU runs; the replay asks before it writes one.
struct kept_record {
    X::core &cp;
    std::vector<std::atomic<u64>> bits{std::vector<std::atomic<u64>>((RAM_BYTES >> 12) / 64)}, serials{std::vector<std::atomic<u64>>(RAM_BYTES >> 12)};
    std::vector<u64> taken = std::vector<u64>((RAM_BYTES >> 12) / 64);
    std::function<void(u32 address, u32 bytes)> give;
    u64 left{}, put{}; // the dump's pages left to the GPU's copy, and those put over it
    explicit kept_record(X::core &c) : cp(c) {
        cp.port.context = this;
        cp.port.kept_bits = bits.data(), cp.port.kept_serials = serials.data();
        X::set_kept_bits(bits.data());
        cp.port.kept_page = [](void *me, u32 physical) { return static_cast<kept_record *>(me)->kept(physical >> 12); };
        cp.port.kept_pages = [](void *me, u32 begin, u32 end, bool on) { static_cast<kept_record *>(me)->mark(begin, end, on, 0, nullptr); };
        cp.port.keep_pages = [](void *me, u32 begin, u32 end, u64 serial, std::vector<u32> *pages) {
            static_cast<kept_record *>(me)->mark(begin, end, true, serial, pages);
        };
        cp.port.take_back = [](void *me, u32 begin, u32 end) { return static_cast<kept_record *>(me)->take_back(begin, end); };
    }
    ~kept_record() { X::set_kept_bits(nullptr); }
    kept_record(const kept_record &) = delete;
    kept_record &operator=(const kept_record &) = delete;
    [[nodiscard]] bool kept(u32 page) const { return (bits[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & 1; }
    [[nodiscard]] bool any(u32 begin, u32 bytes) const {
        for (u32 page = begin >> 12; page <= (begin + bytes - 1) >> 12; ++page)
            if (kept(page)) return true;
        return false;
    }
    void mark(u32 begin, u32 end, bool on, u64 serial, std::vector<u32> *pages) {
        if (end <= begin || begin >= RAM_BYTES) return;
        for (u32 page = begin >> 12; page <= static_cast<u32>(std::min<u64>(u64{end} - 1, RAM_BYTES - 1) >> 12); ++page) {
            const u64 bit = u64{1} << (page & 63);
            if (taken[page >> 6] & bit) {
                taken[page >> 6] &= ~bit;
                if (on && pages) pages->push_back(page);
            }
            if (on && serial) serials[page].store(serial, std::memory_order_relaxed);
            if (on) bits[page >> 6].fetch_or(bit, std::memory_order_acq_rel);
            else bits[page >> 6].fetch_and(~bit, std::memory_order_acq_rel);
        }
    }
    // The pages alone where the renderer can, waited for as the machine waits (the batch being recorded handed over, a
    // conversion put off asked for): false where the whole copies must go into RAM.
    bool take_back(u32 begin, u32 end) {
        const auto &r = cp.renderer;
        const u32 first = begin >> 12, last = static_cast<u32>(std::min<u64>(u64{end} - 1, RAM_BYTES - 1) >> 12);
        if (!r.take_back || !r.wait_finished || end <= begin || last - first >= 256) return false;
        bool handed = false, asked = false;
        for (u32 round = 0; round < 4000; ++round) {
            std::array<u32, 256> pages;
            std::array<u64, 256> newest;
            std::array<bool, 256> done{};
            u32 n = 0;
            for (u32 page = first; page <= last; ++page)
                if (kept(page)) pages[n] = page << 12, newest[n++] = serials[page].load(std::memory_order_relaxed);
            if (!n) return true;
            for (u32 i = 0; give && i < n; ++i) give(pages[i], 0x1000);
            u64 wait_for = 0;
            r.take_back(r.context, cp.port.ram, pages.data(), newest.data(), n, done.data(), &wait_for);
            bool all = true;
            for (u32 i = 0; i < n; ++i) {
                all &= done[i];
                if (!done[i]) continue;
                const u32 page = pages[i] >> 12;
                taken[page >> 6] |= u64{1} << (page & 63);
                bits[page >> 6].fetch_and(~(u64{1} << (page & 63)), std::memory_order_acq_rel);
            }
            if (all) return true;
            if (!wait_for) return false;
            const bool put_off = wait_for == X::renderer_port::TAKE_PUT_OFF;
            if (put_off || wait_for == X::renderer_port::TAKE_UNRECORDED) {
                if (bool &once = put_off ? asked : handed; !once) once = true, cp.hand_kept(begin, end, put_off);
                else r.wait_finished(r.context, ~0ull - 2, 50);
            } else r.wait_finished(r.context, wait_for, 1000);
        }
        return false;
    }
};

} // namespace

int xenos_replay_run(const xenos_replay_options &o, xenos_replay_summary &summary, std::string &error) {
    summary = {};
    // XBOX360_REPLAY_KEEP=1: resolves kept on the GPU, as the live machine keeps them when no dump is made: the paths only they
    // take. In two passes. A dump is made with none kept, so an event's reads hold what its earlier resolves had put into RAM,
    // and what the CPU wrote over them: the first pass, none kept, finds which pages are the CPU's (cpu_pages); the second
    // puts those alone over the GPU's copies.
    std::map<size_t, std::vector<u32>> cpu_pages;
    const bool keep = !o.cpu_pages && !o.sync && std::getenv("XBOX360_REPLAY_KEEP") && std::getenv("XBOX360_REPLAY_KEEP")[0] == '1';
    if (keep) {
        xenos_replay_options looks = o;
        looks.results = nullptr, looks.frame_done = nullptr, looks.resolve_done = nullptr, looks.resolve_bytes = nullptr;
        looks.show.clear(), looks.resolve_trace = looks.draw_trace = false;
        looks.cpu_pages = &cpu_pages;
        if (const int status = xenos_replay_run(looks, summary, error); status == 1) return status;
        size_t pages = 0;
        for (const auto &[event, list] : cpu_pages) pages += list.size();
        std::fprintf(stderr, "xenos-replay: the second pass, resolves kept on the GPU: %zu pages of %zu events' reads are the CPU's, written over a resolve\n", pages,
                     cpu_pages.size());
        summary = {};
    }
    X::dump_file dump;
    if (!dump.load(o.dump, error)) return 1;
    if (dump.register_count != X::REG::REGISTER_COUNT) {
        error = "the dump's register file is " + std::to_string(dump.register_count) + " words, this build's " +
                std::to_string(X::REG::REGISTER_COUNT);
        return 1;
    }
    std::fprintf(stderr, "xenos-replay: %zu events, %zu blobs\n", dump.events.size(), dump.blobs.size());
    // RAM as the console's: zeros (pages made as written), each event's reads put back.
#if defined(_WIN32)
    u8 *ram = static_cast<u8 *>(VirtualAlloc(nullptr, RAM_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!ram) {
#else
    u8 *ram = static_cast<u8 *>(mmap(nullptr, RAM_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
    if (ram == MAP_FAILED) {
#endif
        error = "no memory for RAM";
        return 1;
    }
    struct ram_owner {
        u8 *p;
#if defined(_WIN32)
        ~ram_owner() { VirtualFree(p, 0, MEM_RELEASE); }
#else
        ~ram_owner() { munmap(p, RAM_BYTES); }
#endif
    } owner{ram};
    auto cp = std::make_unique<X::core>();
    cp->port.ram = ram;
    cp->port.ram_size = RAM_BYTES;
    cp->resolve_trace = o.resolve_trace;
    cp->draw_trace = o.draw_trace;
    // XBOX360_REPLAY_PACK=1: with the shader pack XBOX360_SHADER_PACK names, its draws' pipelines chosen as a machine's are (its own, a
    // linked one, its program's open one, the interpreter's); without, each is built at its draw. With XBOX360_PACK_WAIT and
    // XBOX360_OPEN=0 or 2 the exact variants' pictures against the open ones'.
    if (test_env("XBOX360_REPLAY_PACK"))
        if (const char *folder = test_env("XBOX360_SHADER_PACK")) cp->shader_pack_folder = folder;
    xenos_host_renderer renderer;
    renderer.looks_for_programs = false; // (pages of this RAM are locked, for what reads them too soon to be known)
    if (!renderer.attach(*cp)) {
        error = "no renderer";
        return 1;
    }
    if (o.wireframe) renderer.set_wireframe(true);
    cp->async_resolves.store(!o.sync, std::memory_order_relaxed);
    // None kept on the GPU but in a replay's second pass, as none were while the dump was made (core::keep_paused).
    cp->keep_resolves = keep;
    cp->read_keep_budget();
    std::unique_ptr<kept_record> record;
    if (keep) record = std::make_unique<kept_record>(*cp);
    std::fprintf(stderr, "xenos-replay: resolves %s\n", o.sync ? "waited for (XBOX360_REPLAY_SYNC=1)" : "handed over as the machine's are (real time)");
    // The live run's pending resolves (dump_event::retired), where the dump records them and resolves are handed
    // over (XBOX360_REPLAY_LIVE_PENDING=0: the replay's renderer's own).
    // XBOX360_REPLAY_HOLD_PENDING=k (a test of the GPU-copy path): the last k resolves (and memory exports) never
    // retired as the command processor sees it, as a renderer k behind, so the textures read of them are decoded
    // from the GPU copy; the renderer retires them as ever (RAM written). Its pictures against a plain replay's: where
    // they differ, that path.
    // A dump that does not say which were pending in the live run (one of before 2026-12-14): all of the last 64, as on the live
    // machine most are. By the replay's own renderer it was chance whether a draw found a resolve in RAM, where the dumped run's
    // bytes lie over the replay's, or its GPU copy: one build drew two pictures of BioShock Infinite's title.
    const bool says_pending = std::any_of(dump.events.begin(), dump.events.end(), [](const X::dump_event &e) { return e.retired != ~0ull; });
    const char *const held = std::getenv("XBOX360_REPLAY_HOLD_PENDING");
    const u64 hold_pending = o.sync || keep ? 0 : held ? std::strtoull(held, nullptr, 10) : says_pending ? 0 : 64;
    if (hold_pending) std::fprintf(stderr, "xenos-replay: the last %llu resolves held pending (XBOX360_REPLAY_HOLD_PENDING)\n", static_cast<unsigned long long>(hold_pending));
    const bool live_pending = !hold_pending && !o.sync && !keep && [&] {
        const char *v = std::getenv("XBOX360_REPLAY_LIVE_PENDING");
        return (!v || v[0] != '0') && says_pending;
    }();
    if (hold_pending) {
        g_live_retired = {cp->renderer.retired_serial, 0, 0};
        cp->renderer.retired_serial = &replay_retired;
    }
    if (live_pending) {
        g_live_retired = {cp->renderer.retired_serial, 0, ~0ull}; // (a fresh command processor: its first resolve is serial 1)
        cp->renderer.retired_serial = &replay_retired;
        std::fprintf(stderr, "xenos-replay: resolves pending as the live run's were (its retirements recorded)\n");
    }
    // EDRAM as the dump began (edram_seeds), where it was written.
    const std::string seeds_path = o.dump + ".seeds";
    if (o.seeds && std::filesystem::exists(seeds_path)) {
        auto seeds = std::make_shared<X::edram_seeds>();
        std::string why;
        if (!seeds->load(seeds_path, why) || !renderer.seed(seeds, why)) std::fprintf(stderr, "xenos-replay: not seeded: %s\n", why.c_str());
        else summary.seeded = true;
    }
    // RAM as the dump began (DUMP_RAM), where it has it: the guest's bytes before the first event.
    // XBOX360_REPLAY_RAM_SEED=0: from zeros (each event's reads alone, as before 2026-12-14).
    if (const char *v = std::getenv("XBOX360_REPLAY_RAM_SEED"); !v || v[0] != '0') {
        size_t seeded_pages = 0;
        for (const auto &[address, blob] : dump.ram_pages) {
            const auto found = dump.blobs.find(blob);
            if (found == dump.blobs.end() || u64{address} + found->second.size() > RAM_BYTES) continue;
            std::memcpy(ram + address, found->second.data(), found->second.size());
            ++seeded_pages;
        }
        std::fprintf(stderr, "xenos-replay: RAM as the dump began: %zu pages%s\n", seeded_pages,
                     dump.ram_pages.empty() ? " (the dump has none: from zeros)" : "");
    }
    // Every page it has not been given made unreadable (XBOX360_REPLAY_PROTECT=0: not).
    std::unique_ptr<protected_ram> guard;
    if (const char *v = std::getenv("XBOX360_REPLAY_PROTECT"); !v || v[0] != '0') {
        guard = std::make_unique<protected_ram>();
        guard->base = ram;
        guard->page = host_page_bytes();
        guard->known.assign(RAM_BYTES / guard->page, 0);
        for (const auto &[address, blob] : dump.ram_pages)
            if (const auto found = dump.blobs.find(blob); found != dump.blobs.end())
                for (size_t a = address; a < address + found->second.size() && a < RAM_BYTES; a += guard->page) guard->known[a / guard->page] = 1;
        for (size_t i = 0; i < guard->known.size(); ++i)
            if (!guard->known[i]) protect_page(ram + i * guard->page, guard->page, false);
        g_protected = guard.get();
#if defined(_WIN32)
        guard->handler = AddVectoredExceptionHandler(1, protected_fault);
#else
        struct sigaction sa{};
        sa.sa_sigaction = protected_fault;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, &guard->old_segv);
        sigaction(SIGBUS, &sa, &guard->old_bus);
#endif
    }
    // A range about to be written by the replay itself (an event's reads put back): given.
    const auto give = [&](u32 address, u32 bytes) {
        if (!guard || !bytes) return;
        const size_t first = address / guard->page, last = (u64{address} + bytes - 1) / guard->page;
        for (size_t i = first; i <= last && i < guard->known.size(); ++i)
            if (!guard->known[i]) {
                protect_page(ram + i * guard->page, guard->page, true);
                guard->known[i] = 1;
            }
    };
    if (record) record->give = give;
    // A range's bytes in RAM, where a resolve kept on the GPU has newer ones.
    const auto land = [&](u32 address, u64 bytes) {
        char land_why[512] = {};
        if (record && bytes && address < RAM_BYTES && record->any(address, static_cast<u32>(std::min<u64>(bytes, RAM_BYTES - address))) &&
            !cp->release_kept(address & ~0xfffu, static_cast<u32>(std::min<u64>((u64{address} + bytes + 0xfff) & ~u64{0xfff}, RAM_BYTES)), land_why, sizeof land_why))
            std::fprintf(stderr, "xenos-replay: %s\n", land_why);
    };
    std::unordered_map<u64, std::shared_ptr<const X::shader>> shaders;
    const auto shader = [&](u64 blob, bool pixel) -> std::shared_ptr<const X::shader> {
        if (!blob) return nullptr;
        auto &s = shaders[blob ^ pixel];
        if (!s) {
            const auto &bytes = dump.blobs[blob];
            std::vector<u32> words(bytes.size() / 4);
            std::memcpy(words.data(), bytes.data(), words.size() * 4);
            s = X::load_shader(pixel, std::move(words));
        }
        return s;
    };
    struct front_surface {
        u32 address{}, pitch{}, height{};
    } front, last_big;
    // A game that flips between buffers resolves into the one NOT on display and shows it at its next flip: each
    // surface the display has shown at some event of the dump, by its base, with the size its last resolve gave it;
    // and the one on display at the event being replayed. (Far Cry 3: two buffers by turns; its last large 8:8:8:8
    // resolve of a frame is a G-buffer, which is what its replays showed, in a normal map's colours.)
    std::map<u32, front_surface> shown_surfaces;
    for (const auto &e : dump.events)
        if (e.front) shown_surfaces.try_emplace(e.front, front_surface{});
    u32 displayed = 0;
    u64 frame = dump.events.empty() ? 0 : dump.events[0].frame;
    std::vector<u32> rgba;
    const auto frame_done = [&] {
        const front_surface named{o.picture_address, o.picture_pitch, o.picture_height};
        const auto on_display = shown_surfaces.find(displayed);
        const front_surface &flipped = on_display != shown_surfaces.end() ? on_display->second : front;
        const front_surface &shown = named.pitch ? named : front.pitch ? front : flipped.pitch ? flipped : last_big;
        ++summary.frames;
        // (Under protected RAM, a picture over pages the replay was never given is not read: the tool's own
        // read is not the GPU's, and would open them.)
        if (guard && shown.pitch) {
            const u64 bytes = u64{(shown.pitch + 31) & ~31u} * ((shown.height + 31) & ~31u) * 4;
            for (u64 a = shown.address; a < u64{shown.address} + bytes && a < RAM_BYTES; a += guard->page)
                if (!guard->known[a / guard->page]) return;
        }
        if (o.frame_done && shown.pitch) land(shown.address, u64{(shown.pitch + 31) & ~31u} * ((shown.height + 31) & ~31u) * 4);
        if (o.frame_done && shown.pitch && front_picture(ram, shown.address, shown.pitch, shown.height, rgba))
            o.frame_done(frame, shown.pitch, shown.height, rgba);
    };
    const auto skipped = [&](size_t n) {
        return std::any_of(o.skip.begin(), o.skip.end(), [&](const auto &r) { return n >= r.first && n <= r.second; });
    };
    std::vector<std::pair<u32, u32>> resolved;
    char why[1024];
    int status = 0;
    // XBOX360_REPLAY_EVENTS=n: the first n events only (a quick look at a long dump's start).
    static const size_t event_limit = std::getenv("XBOX360_REPLAY_EVENTS") ? std::strtoull(std::getenv("XBOX360_REPLAY_EVENTS"), nullptr, 10) : 0;
    // XBOX360_REPLAY_REPEAT=n (a benchmark): the dump replayed n times over, the GPU kept warm, with
    // XBOX360_RENDER_TIMES's report once a pass (a single replay is a couple of seconds, its GPU clocks
    // still rising: its draws' times varied 4x run to run). Each event restores what it read as ever.
    static const u32 repeat = std::max<u32>(1, std::getenv("XBOX360_REPLAY_REPEAT") ? static_cast<u32>(std::strtoul(std::getenv("XBOX360_REPLAY_REPEAT"), nullptr, 10)) : 1);
    if (repeat > 1) xenos_render_times_quiet();
    // The command processor's own time in each pass's draws (capture and hand-over, the machine's command thread's work
    // for them): its thread's CPU time, said once a pass.
    u64 draw_ns = 0, draws_timed = 0;
    const auto thread_ns = []() -> u64 {
#if defined(_WIN32)
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
#else
        timespec t{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
        return static_cast<u64>(t.tv_sec) * 1'000'000'000ull + static_cast<u64>(t.tv_nsec);
#endif
    };
    const auto say_draw_time = [&](u32 pass) {
        std::fprintf(stderr, "xenos-replay: pass %u: the command processor's draws took %.1f ms of its thread (%llu draws, %.1f us each)\n",
                     pass, static_cast<double>(draw_ns) / 1e6, static_cast<unsigned long long>(draws_timed),
                     draws_timed ? static_cast<double>(draw_ns) / 1e3 / static_cast<double>(draws_timed) : 0.0);
        draw_ns = draws_timed = 0;
    };
    for (u32 pass = 0; pass < repeat; ++pass)
    for (size_t n = 0; n < dump.events.size() && (!event_limit || n < event_limit); ++n) {
        if (o.cancel && o.cancel->load(std::memory_order_relaxed)) break;
        if (n == 0 && pass > 0) {
            if (!cp->finish_commands(why, sizeof why)) {
                error = why;
                status = 1;
                break;
            }
            xenos_render_times_pass(pass - 1);
            say_draw_time(pass - 1);
        }
        if (guard) guard->event.store(static_cast<long>(n), std::memory_order_relaxed);
        if (hold_pending) g_live_retired.count = cp->serial_now() > hold_pending ? cp->serial_now() - hold_pending : 0;
        if (live_pending) {
            g_live_retired.count = dump.events[n].retired;
            // The resolves live had retired, retired here too before the event: their bytes in RAM, as live's were. The
            // command processor reads RAM for a texture over a retired resolve; told live's count while the replay's
            // renderer was behind it, it read RAM those resolves had not yet written (Far Cry 3's cage: the day's ground,
            // decoded long before, ghosted over the night; 2026-12-14). Those live still had pending stay so.
            if (g_live_retired.count != ~0ull && g_live_retired.renderer &&
                g_live_retired.renderer(cp->renderer.context) < g_live_retired.base + g_live_retired.count) {
                char settle_why[512] = {};
                if (!cp->finish_commands(settle_why, sizeof settle_why)) std::fprintf(stderr, "xenos-replay: %s\n", settle_why);
            }
            // Its pending resolves as live's were (the first 30 events where they differ said).
            static u32 told = 0;
            const X::dump_event &le = dump.events[n];
            if (le.pending != ~0u && told < 30) {
                const size_t mine = cp->pending_count(replay_retired(cp->renderer.context));
                if (mine != le.pending) {
                    ++told;
                    std::fprintf(stderr, "xenos-replay: event %zu (frame %llu): %zu resolves pending, the live run %u\n", n,
                                 static_cast<unsigned long long>(le.frame), mine, le.pending);
                }
            }
        }
        cp->frame.store(dump.events[n].frame, std::memory_order_relaxed); // the census's frame ranges, as live's
        const X::dump_event &e = dump.events[n];
        ++summary.events;
        if (e.frame != frame) {
            char settle_why[512] = {};
            if (!cp->finish_commands(settle_why, sizeof settle_why)) std::fprintf(stderr, "xenos-replay: %s\n", settle_why);
            frame_done();
            frame = e.frame;
            front = last_big = {};
        }
        if (e.front) displayed = e.front;
        for (const auto &[index, value] : e.registers)
            if (index < cp->file.size()) cp->file[index] = value;
        cp->set_shaders(shader(e.vs, false), shader(e.ps, true));
        for (const auto &r : e.reads) {
            const auto found = dump.blobs.find(r.blob);
            if (found == dump.blobs.end() || found->second.size() != r.bytes || u64{r.address} + r.bytes > RAM_BYTES) continue;
            if (o.showing(n)) {
                // How the dumped run's bytes differ from what this replay's own work left there.
                size_t differ = 0, first = ~size_t{0};
                give(r.address, r.bytes); // the replay's own read (XBOX360_REPLAY_SHOW), not the GPU's
                for (size_t i = 0; i < r.bytes; ++i)
                    if (ram[r.address + i] != found->second[i]) {
                        ++differ;
                        if (first == ~size_t{0}) first = i;
                    }
                std::fprintf(stderr, "[replay show] event %zu reads %08x, %u bytes: %zu differ from the replay's RAM (first at +%zx)\n", n,
                             r.address, r.bytes, differ, first == ~size_t{0} ? size_t{0} : first);
            }
            const bool own = std::any_of(resolved.begin(), resolved.end(), [&](const auto &d) {
                return u64{r.address} < u64{d.first} + d.second && u64{d.first} < u64{r.address} + r.bytes;
            });
            if (own) {
                give(r.address, r.bytes); // the comparison below is the replay's own read, not the GPU's
                ++summary.own_reads;
                summary.own_bytes += r.bytes;
                for (size_t i = 0; i < r.bytes; ++i) summary.own_differ += ram[r.address + i] != found->second[i];
                // (A page of which an eighth or more differs: the CPU's. Fewer: this renderer's last bits against the live one's.)
                if (o.cpu_pages)
                    for (u64 at = r.address; at < u64{r.address} + r.bytes;) {
                        const u64 end = std::min<u64>((at | 0xfff) + 1, u64{r.address} + r.bytes);
                        u32 differ = 0;
                        for (u64 i = at; i < end; ++i) differ += ram[i] != found->second[i - r.address];
                        if (differ * 8 >= end - at) (*o.cpu_pages)[n].push_back(static_cast<u32>(at >> 12));
                        at = end;
                    }
            }
            if (own && o.own_resolves) continue;
            if (record && r.bytes && record->any(r.address, r.bytes)) {
                // Page by page: one kept stays the GPU's, unless the CPU wrote it since; then its other bytes come first.
                const auto cpus = cpu_pages.find(n);
                for (u64 at = r.address; at < u64{r.address} + r.bytes;) {
                    const u64 end = std::min<u64>((at | 0xfff) + 1, u64{r.address} + r.bytes);
                    const u32 page = static_cast<u32>(at >> 12);
                    const bool gpus = record->kept(page);
                    if (gpus && (cpus == cpu_pages.end() || std::ranges::find(cpus->second, page) == cpus->second.end())) ++record->left;
                    else {
                        if (gpus) ++record->put, land(static_cast<u32>(at), end - at);
                        give(static_cast<u32>(at), static_cast<u32>(end - at));
                        std::memcpy(ram + at, found->second.data() + (at - r.address), end - at);
                    }
                    at = end;
                }
                continue;
            }
            give(r.address, r.bytes);
            std::memcpy(ram + r.address, found->second.data(), r.bytes);
        }
        cp->forget_texture_reads();
        cp->last_resolve = {};
        why[0] = 0;
        const u32 mode = cp->file[X::CTX::RB_MODECONTROL] & 7;
        if (o.showing(n)) {
            {
                const auto fr = [&](u32 r) { return std::bit_cast<float>(cp->file[r]); };
                // SQ_VS_CONST and SQ_PS_CONST (0x2307, 0x2308: each stage's ALU constant base, bits 0-8, and size,
                // bits 12-20; not modelled: the renderer reads 0-255 and 256-511) shown with them.
                std::fprintf(stderr, "[replay show] event %zu: SQ_VS_CONST %08x SQ_PS_CONST %08x\n", n, cp->file[0x2307], cp->file[0x2308]);
                std::fprintf(stderr, "[replay show] event %zu: VTE %08x clip %08x mode %08x depth info %08x depthcontrol %08x vtx %08x woff %08x; viewport scale %g %g %g offset %g %g %g\n", n,
                             cp->file[X::CTX::PA_CL_VTE_CNTL], cp->file[X::CTX::PA_CL_CLIP_CNTL], cp->file[X::CTX::PA_SU_SC_MODE_CNTL],
                             cp->file[X::CTX::RB_DEPTH_INFO], cp->file[X::CTX::RB_DEPTHCONTROL], cp->file[X::CTX::PA_SU_VTX_CNTL],
                             cp->file[X::CTX::PA_SC_WINDOW_OFFSET], fr(X::CTX::PA_CL_VPORT_XSCALE),
                             fr(X::CTX::PA_CL_VPORT_XSCALE + 2), fr(X::CTX::PA_CL_VPORT_XSCALE + 4), fr(X::CTX::PA_CL_VPORT_XSCALE + 1),
                             fr(X::CTX::PA_CL_VPORT_XSCALE + 3), fr(X::CTX::PA_CL_VPORT_XSCALE + 5));
            }
            for (u32 k = 0; k < 2; ++k) {
                const auto sh = shader(k ? e.ps : e.vs, k);
                if (!sh) continue;
                std::fprintf(stderr, "[replay show] event %zu %s shader, %zu words:", n, k ? "pixel" : "vertex", sh->words.size());
                for (size_t i = 0; i < sh->words.size(); ++i) std::fprintf(stderr, "%s%08x", i % 12 ? " " : "\n", sh->words[i]);
                std::fprintf(stderr, "\n");
                // Its listing (UCODE::listing) and the float constants it reads, with their values now.
                const std::span<const u32, X::UCODE::BOOL_COUNT> bools(&cp->file[X::UCODE::BOOL_BASE], X::UCODE::BOOL_COUNT);
                std::vector<u32> used;
                const std::string text = X::UCODE::listing(sh->program, X::UCODE::guards_met(sh->program, bools), &used);
                std::fprintf(stderr, "[replay show] %s shader listing:\n%s", k ? "pixel" : "vertex", text.c_str());
                for (const u32 c : used) {
                    const u32 *v = &cp->file[X::render_command::ALU_BASE + 4 * ((k ? 256 : 0) + c)];
                    std::fprintf(stderr, "[replay show] %s c%u: %g %g %g %g\n", k ? "pixel" : "vertex", c, std::bit_cast<float>(v[0]),
                                 std::bit_cast<float>(v[1]), std::bit_cast<float>(v[2]), std::bit_cast<float>(v[3]));
                }
                // Its vertex fetches: the constant and the first four vertices' dwords there (after the
                // endian swap), as floats and as words.
                for (const auto &st : sh->program.steps) {
                    if (st.what != X::UCODE::step::kind::vertex_fetch) continue;
                    const u32 *f = &cp->file[X::render_command::FETCH_BASE + 2 * st.vfetch.slot];
                    const u32 base = f[0] & ~3u, endian = f[1] & 3;
                    std::fprintf(stderr, "[replay show] vertex fetch slot %u: %08x %08x (address %08x, %u dwords), +%u stride %u format %u:", st.vfetch.slot,
                                 f[0], f[1], base, (f[1] >> 2) & 0xffffff, st.vfetch.offset, st.vfetch.stride, st.vfetch.format);
                    for (u32 v = 0; v < 4; ++v) {
                        std::fprintf(stderr, "\n[replay show]   vertex %u:", v);
                        for (u32 k = 0; k < 4; ++k) {
                            const u64 at = u64{base} + 4ull * (u64{v} * st.vfetch.stride + st.vfetch.offset + k);
                            if (at + 4 > RAM_BYTES) break;
                            u32 w;
                            std::memcpy(&w, ram + at, 4);
                            w = endian == 2 ? std::byteswap(w) : endian == 1 ? ((w & 0x00ff00ffu) << 8 | (w >> 8 & 0x00ff00ffu)) : endian == 3 ? (w << 16 | w >> 16) : w;
                            std::fprintf(stderr, " %08x (%g)", w, std::bit_cast<float>(w));
                        }
                    }
                    std::fprintf(stderr, "\n");
                }
                for (const auto &st : sh->program.steps) {
                    if (st.what != X::UCODE::step::kind::texture_fetch) continue;
                    const u32 *f = &cp->file[X::render_command::FETCH_BASE + 6 * st.tfetch.slot];
                    std::fprintf(stderr, "[replay show] %s texture fetch slot %u (dimension %u): %08x %08x %08x %08x %08x %08x\n",
                                 k ? "pixel" : "vertex", st.tfetch.slot, st.tfetch.dimension, f[0], f[1], f[2], f[3], f[4], f[5]);
                }
            }
            for (u32 c = 0; c < 32; ++c) {
                const u32 *v = &cp->file[X::render_command::ALU_BASE + 4 * (256 + c)];
                std::fprintf(stderr, "[replay show] ps c%u: %g %g %g %g\n", c, std::bit_cast<float>(v[0]), std::bit_cast<float>(v[1]),
                             std::bit_cast<float>(v[2]), std::bit_cast<float>(v[3]));
            }
        }
        if (mode != 6 && skipped(n)) {
            if (o.results) std::fprintf(o.results, "%zu frame %llu draw (skipped)\n", n, static_cast<unsigned long long>(e.frame));
            continue;
        }
        // XBOX360_REPLAY_PSCONST=i:x,y,z,w;... (a debugging aid): pixel shader float constants set so
        // before every draw, to weigh a shader's terms (a light's colour zeroed, an ambient).
        {
            static const std::vector<std::pair<u32, std::array<float, 4>>> overrides = [] {
                std::vector<std::pair<u32, std::array<float, 4>>> v;
                const char *e = std::getenv("XBOX360_REPLAY_PSCONST");
                for (const char *c = e; c && *c;) {
                    char *end{};
                    const u32 i = static_cast<u32>(std::strtoul(c, &end, 10));
                    if (*end != ':') break;
                    std::array<float, 4> f{};
                    c = end + 1;
                    for (u32 k = 0; k < 4; ++k) {
                        f[k] = std::strtof(c, &end);
                        c = *end == ',' ? end + 1 : end;
                    }
                    v.push_back({i, f});
                    if (*c == ';') ++c;
                }
                return v;
            }();
            static const long only = std::getenv("XBOX360_REPLAY_PSCONST_AT") ? std::atol(std::getenv("XBOX360_REPLAY_PSCONST_AT")) : -1; // (that event alone)
            if (only < 0 || static_cast<size_t>(only) == n)
            for (const auto &[i, f] : overrides)
                for (u32 k = 0; k < 4; ++k) cp->file[X::render_command::ALU_BASE + 4 * (256 + i) + k] = std::bit_cast<u32>(f[k]);
        }
        const long draws_before = X::captured_draws();
        const u64 draw_from = thread_ns();
        const bool ran = cp->draw(e.initiator, e.dma_base, e.dma_size, why, sizeof why);
        draw_ns += thread_ns() - draw_from;
        ++draws_timed;
        if (!ran) {
            const bool same = !e.ran && e.why == why;
            if (o.results)
                std::fprintf(o.results, "%zu frame %llu stopped: %s%s\n", n, static_cast<unsigned long long>(e.frame), why,
                             e.ran ? " (the dump ran it)" : same ? " (as dumped)" : "");
            std::fprintf(stderr, "xenos-replay: event %zu (frame %llu) stopped: %s%s\n", n, static_cast<unsigned long long>(e.frame), why,
                         e.ran ? " (the dump ran it)" : same ? " (as the dump did)" : "");
            if (!e.ran && !same) std::fprintf(stderr, "xenos-replay: the dump stopped it with: %s\n", e.why.c_str());
            summary.stopped = "event " + std::to_string(n) + ": " + why;
            status = e.ran ? 3 : 0;
            break;
        }
        if (cp->last_resolve.second) {
            // Its destination as it is now. As the machine runs, its bytes are the renderer's until it is
            // waited for: hashed (results) and written (resolve_bytes) only once waited for, which
            // XBOX360_REPLAY_RESOLVES does here (that replay waits at every resolve, as a synchronous one).
            const auto [at, bytes] = cp->last_resolve;
            resolved.emplace_back(at, bytes);
            // Its destination is the replay's own from here (the dump leaves out what its resolves own): given.
            give(at, bytes);
            bool settled = o.sync;
            if (!settled && o.resolve_bytes) {
                char settle_why[512] = {};
                settled = cp->finish_commands(settle_why, sizeof settle_why);
                if (!settled) std::fprintf(stderr, "xenos-replay: %s\n", settle_why);
                land(at, bytes);
            }
            const u64 hash = settled && u64{at} + bytes <= RAM_BYTES ? XXH3_64bits(ram + at, bytes) : 0;
            if (o.results)
                std::fprintf(o.results, "%zu frame %llu resolve %08x %u bytes %016llx\n", n, static_cast<unsigned long long>(e.frame), at, bytes,
                             static_cast<unsigned long long>(hash));
            ++summary.resolves;
            if (o.resolve_bytes && settled && u64{at} + bytes <= RAM_BYTES) o.resolve_bytes(n, at, ram + at, bytes);
            const u32 base = cp->file[X::CTX::RB_COPY_DEST_BASE] & 0x1ffff000u, pitch = cp->file[X::CTX::RB_COPY_DEST_PITCH] & 0x3fff,
                      height = (cp->file[X::CTX::RB_COPY_DEST_PITCH] >> 16) & 0x3fff;
            const u32 info = cp->file[X::CTX::RB_COPY_DEST_INFO];
            if (e.front && base == e.front) front = {base, pitch, height};
            if (const auto s = shown_surfaces.find(base); s != shown_surfaces.end() && ((info >> 7) & 0x3f) == 6) s->second = {base, pitch, height};
            if (((info >> 7) & 0x3f) == 6 && pitch >= 640 && height >= 360) last_big = {base, pitch, height};
            if (o.resolve_done && ((info >> 7) & 0x3f) == 6 && front_picture(ram, base, pitch, height, rgba)) {
                if ((info >> 24) & 1)
                    for (u32 &px : rgba) px = (px & 0xff00ff00u) | (px & 0xff) << 16 | (px >> 16 & 0xff);
                o.resolve_done(n, e.frame, base, pitch, height, e.picture || (e.front && base == e.front), rgba);
            }
        } else {
            // A draw's number as the extent log and the target dumps count it (none where it was not captured).
            if (o.results) {
                if (mode != 6 && X::captured_draws() > draws_before)
                    std::fprintf(o.results, "%zu frame %llu draw %ld\n", n, static_cast<unsigned long long>(e.frame), draws_before);
                else std::fprintf(o.results, "%zu frame %llu %s\n", n, static_cast<unsigned long long>(e.frame), mode == 6 ? "resolve (no copy)" : "draw");
            }
            ++summary.draws;
        }
        if (!e.ran) {
            if (o.results) std::fprintf(o.results, "%zu: the dump stopped here (%s); the replay ran it\n", n, e.why.c_str());
            std::fprintf(stderr, "xenos-replay: event %zu stopped the dumped run (%s); it runs now\n", n, e.why.c_str());
        }
    }
    if (!cp->finish_commands(why, sizeof why)) {
        error = why;
        status = 1;
    }
    say_draw_time(repeat - 1);
    frame_done();
    if (record)
        std::fprintf(stderr, "xenos-replay: the dump's pages over kept resolves: %llu left to the GPU's copies, %llu the CPU's put over them\n",
                     static_cast<unsigned long long>(record->left), static_cast<unsigned long long>(record->put));
    if (record) {
        const auto &k = cp->kept_release_causes;
        const auto n = [&](u32 i) { return static_cast<unsigned long long>(k[i].load(std::memory_order_relaxed)); };
        std::fprintf(stderr, "xenos-replay: kept resolves put into RAM %llu times: %llu for a shown picture or the CPU's pages, %llu draws, %llu memory exports, "
                             "%llu budget, %llu CP writes, %llu polls\n",
                     n(0) + n(1) + n(2) + n(3) + n(4) + n(5), n(0), n(1), n(2), n(3), n(4), n(5));
    }
    if (cp->keep_resolves)
        std::fprintf(stderr, "xenos-replay: memory exports kept on the GPU: %llu, %llu of them into a copy that held their old bytes; %llu put into RAM after all\n",
                     static_cast<unsigned long long>(cp->exports_kept), static_cast<unsigned long long>(cp->exports_in_place),
                     static_cast<unsigned long long>(cp->exports_released));
    renderer.detach();
    if (guard) {
#if defined(_WIN32)
        if (guard->handler) RemoveVectoredExceptionHandler(guard->handler);
#else
        sigaction(SIGSEGV, &guard->old_segv, nullptr);
        sigaction(SIGBUS, &guard->old_bus, nullptr);
#endif
        g_protected = nullptr;
        const size_t n = std::min(guard->missed.load(), protected_ram::MISS_LIMIT);
        summary.missed_reads = guard->missed.load();
        if (n) {
            // By page: the first event that read it, how many reads. By reader: the function that read (its symbol).
            std::map<u32, std::pair<long, u32>> pages;
            std::map<std::string, u32> readers;
            for (size_t i = 0; i < n; ++i) {
                auto &[first, count] = pages.try_emplace(guard->misses[i].address & ~u32(guard->page - 1), guard->misses[i].event, 0).first->second;
                ++count;
                Dl_info info{};
                const char *name = dladdr(reinterpret_cast<const void *>(guard->misses[i].pc), &info) && info.dli_sname ? info.dli_sname : "?";
                ++readers[name];
            }
            for (const auto &[name, count] : readers)
                std::fprintf(stderr, "xenos-replay:   read by %s: %u\n", name.c_str(), count);
            std::fprintf(stderr, "xenos-replay: %zu reads of RAM the dump did not give (the capture missed them), %zu pages:\n", guard->missed.load(), pages.size());
            size_t shown = 0;
            for (const auto &[page, v] : pages) {
                if (++shown > 40) break;
                std::fprintf(stderr, "xenos-replay:   %08x (first at event %ld)\n", page, v.first);
            }
        } else {
            std::fprintf(stderr, "xenos-replay: no reads of RAM the dump did not give\n");
        }
    }
    return status;
}
#endif
