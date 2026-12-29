// Several VPs waking each other (KVM's runtime and WHP's), as the Xbox 360's threads do: a few tokens go round between them, each VP asleep
// (resident_idle_until_woken) wherever it holds none. A wake lost leaves a token with a VP that sleeps on, and in the end all sleep:
// the run fails where no token has moved for two seconds.
// With no tokens (0) each VP takes the right to write from a page of its own and writes it, over and over: its fault gives the right
// back and resumes through resume_fault_context, while every edit stops the other VPs wherever they are, in that resume too. Each
// checks its registers across the fault, on KVM every second time the YMM registers. A VP whose state another's stop wrote over leaves the VM by a fault nobody claims. All write
// one shared page too, which VP 0 closes and opens: once closed (its edit returned) no write may reach it, or a VP ran on a
// translation from before. Each pair of VPs has a window of its own too (window_used), whose edits flush only those two:
// the even one closes and opens it as VP 0 does the shared page, and wakes the odd one, which sleeps now and then.
//
// usage: kvm-vps-smoke or whp-vps-smoke [seconds, 10] [VPs, 9] [tokens, 3; 0: edits]
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "../whp/whp_runtime.h"
namespace rt = whp;
#define VPS_SMOKE "whp-vps-smoke"
#else
#include <cpuid.h>
#include "../kvm/kvm_runtime.h"
namespace rt = kvm;
#define VPS_SMOKE "kvm-vps-smoke"
#endif
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace {
constexpr unsigned MOST = rt::max_vps;
struct alignas(64) box { std::atomic<uint32_t> tokens{}; };
struct alignas(64) counter { std::atomic<uint64_t> moves{}; };
std::array<box, MOST> boxes;
std::array<counter, MOST> counters;
std::atomic<bool> stop{};
std::atomic<unsigned> inside{};
unsigned vps = 9;

int run(void *) {
    const unsigned self = rt::current_vp();
    rt::prepare_resident_vp();
    inside.fetch_add(1);
    while (inside.load() < vps) __builtin_ia32_pause();
    uint64_t random = 0x9e3779b97f4a7c15ull * (self + 1);
    while (!stop.load(std::memory_order_acquire)) {
        // As the 360's threads: work looked for by a plain load, then a sleep, its wake cleared, and looked for again.
        if (!boxes[self].tokens.load(std::memory_order_acquire)) {
            rt::resident_idle_until_woken();
            rt::resident_woke();
            continue;
        }
        boxes[self].tokens.fetch_sub(1);
        random ^= random << 13, random ^= random >> 7, random ^= random << 17;
        for (unsigned n = random >> 40 & 63; n; --n) __builtin_ia32_pause();
        const unsigned to = (self + 1 + (random >> 20) % (vps - 1)) % vps;
        // First a wake for nothing, then the token and its wake a moment later: it comes as `to` clears the first and looks.
        rt::resident_wake_vp(to);
        for (uint64_t until = __builtin_ia32_rdtsc() + (random >> 28) % 12000; __builtin_ia32_rdtsc() < until;) {}
        boxes[to].tokens.fetch_add(1);
        rt::resident_wake_vp(to);
        counters[self].moves.fetch_add(1, std::memory_order_relaxed);
    }
    for (unsigned v = 0; v < vps; ++v) rt::resident_wake_vp(v);
    return 0;
}
constexpr size_t PAGE = 4096;
unsigned char *pages; // each VP's, a page apart
std::atomic<unsigned> wrong{}, late{};
unsigned char *shared_page;
std::atomic<bool> shared_open{true};
unsigned char *pair_pages; // each pair's window, a page apart
struct alignas(64) gate { std::atomic<bool> open{true}; };
std::array<gate, MOST> pair_open;
std::atomic<unsigned> pair_late{};
bool on_fault(void *, rt::fault_context &context) {
    static rt::fault_context kept[MOST];
    if (context.error >= 0x10000) return false;
    if (!(context.error & 1)) return rt::fill_memory(context.address);
    if (context.address - reinterpret_cast<uint64_t>(shared_page) < PAGE) { // closed: written again once it opens
        while (!shared_open.load(std::memory_order_acquire) && !stop.load()) __builtin_ia32_pause();
        return true;
    }
    const auto pair_page = reinterpret_cast<uint64_t>(pair_pages) + 2 * PAGE * (rt::current_vp() / 2);
    if (context.address - pair_page < PAGE) {
        while (!pair_open[rt::current_vp() / 2].open.load(std::memory_order_acquire) && !stop.load()) __builtin_ia32_pause();
        return true;
    }
    const auto page = reinterpret_cast<uint64_t>(pages) + 2 * PAGE * rt::current_vp();
    if (context.address - page >= PAGE) return false;
    // Handled in C on the interrupted stack, then resumed from a copy, as the 360's adapter does.
    rt::fault_context &mine = kept[rt::current_vp()] = context;
    rt::resume_in_c(context, &mine, +[](rt::fault_context *saved) {
        rt::protect_memory(saved->address & ~uint64_t{PAGE - 1}, PAGE, true, true);
        rt::resume_fault_context(saved);
    });
    return true;
}
// One turn at the pair's window.
bool pair_turn(unsigned self, uint64_t n) {
    unsigned char *const page = pair_pages + 2 * PAGE * (self / 2);
    auto *const word = reinterpret_cast<std::atomic<uint64_t> *>(page + 64 * (self & 1));
    if (self & 1) {
        for (unsigned k = 0; k < 50; ++k) word->store(n * 50 + k, std::memory_order_relaxed);
        if (n % 16 == 0) rt::resident_idle_until_woken(), rt::resident_woke();
        return true;
    }
    auto &open = pair_open[self / 2].open;
    open.store(false);
    if (!rt::protect_memory(reinterpret_cast<uint64_t>(page), PAGE, true, false)) return false;
    const volatile uint64_t &theirs = *reinterpret_cast<const volatile uint64_t *>(page + 64);
    const uint64_t was = theirs;
    rt::resident_wake_vp(self + 1);
    for (const uint64_t until = __builtin_ia32_rdtsc() + 5000; __builtin_ia32_rdtsc() < until;) {}
    if (theirs != was) pair_late.fetch_add(1);
    const bool opened = rt::protect_memory(reinterpret_cast<uint64_t>(page), PAGE, true, true);
    open.store(true, std::memory_order_release);
    return opened;
}
#if !defined(_WIN32)
// The write to the closed page with all sixteen YMM registers loaded, their upper halves by turns all zero, all full, or one of them
// full. None may change across the fault. And zero ones come back unused (XGETBV of 1, bit 2): where they are written, even with
// zeros, every SSE instruction among AVX code waits for them until the next VZEROUPPER.
std::atomic<unsigned> vectors_changed{}, halves_in_use{};
bool can_check_vectors() {
    unsigned a = 0, b = 0, c = 0, d = 0;
    return __builtin_cpu_supports("avx") && __get_cpuid_count(0xd, 1, &a, &b, &c, &d) && (a & 4);
}
const bool check_vectors = can_check_vectors();
void write_with_vectors(unsigned char *page, uint64_t value, uint64_t n) {
    uint64_t in[16][4], out[16][4];
    const unsigned kind = n / 2 % 3, alone = n / 6 % 16;
    for (unsigned r = 0; r < 16; ++r) {
        const bool full = kind == 1 || (kind == 2 && r == alone);
        in[r][0] = n * 17 + r, in[r][1] = ~(n * 19 + r);
        in[r][2] = full ? n * 23 + r + 1 : 0, in[r][3] = full ? ~(n * 29 + r) : 0;
    }
    uint32_t used = 0;
    asm volatile(".irp r, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n"
                 "vmovdqu 32*\\r(%[in]), %%ymm\\r\n"
                 ".endr\n"
                 "movq %[value], (%[page])\n"
                 "xgetbv\n"
                 ".irp r, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n"
                 "vmovdqu %%ymm\\r, 32*\\r(%[out])\n"
                 ".endr\n"
                 "vzeroupper"
                 : "=a"(used) : [in] "r"(in), [out] "r"(out), [page] "r"(page), [value] "r"(value), "c"(1)
                 : "memory", "cc", "rdx", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12",
                   "xmm13", "xmm14", "xmm15");
    if (std::memcmp(in, out, sizeof in)) vectors_changed.fetch_add(1);
    if (!kind && (used & 4)) halves_in_use.fetch_add(1);
}
#endif
int edit(void *) {
    const unsigned self = rt::current_vp();
    rt::prepare_resident_vp();
    const bool paired = (self ^ 1) < vps;
    // (Each says so before it writes there; first by itself, then both named by the later: here both at once, the numbers their own.)
    if (paired) rt::window_used(pair_pages + 2 * PAGE * (self / 2), PAGE, 3u << (self & ~1u), self);
    inside.fetch_add(1);
    while (inside.load() < vps) __builtin_ia32_pause();
    unsigned char *const page = pages + 2 * PAGE * self;
    for (uint64_t n = 1; !stop.load(std::memory_order_acquire); ++n) {
        if (!rt::protect_memory(reinterpret_cast<uint64_t>(page), PAGE, true, false)) return 1;
        uint64_t a = n * 3, b = n * 5, c = n * 7, d = ~n;
#if !defined(_WIN32)
        if (check_vectors && (n & 1)) write_with_vectors(page, a, n);
        else
#endif
        asm volatile("movq %0, (%4)" : "+r"(a), "+r"(b), "+r"(c), "+r"(d) : "r"(page) : "memory", "cc");
        if (a != n * 3 || b != n * 5 || c != n * 7 || d != ~n || *reinterpret_cast<uint64_t *>(page) != n * 3) wrong.fetch_add(1);
        counters[self].moves.fetch_add(1, std::memory_order_relaxed);
        if (paired && !pair_turn(self, n)) return 1;
        auto *const word = reinterpret_cast<std::atomic<uint64_t> *>(shared_page + 64 * self);
        if (self) for (unsigned k = 0; k < 50; ++k) word->store(n * 50 + k, std::memory_order_relaxed);
        else {
            shared_open.store(false);
            // Every second time with another edit in one hold: seen by the others before the hold ends, as each alone is.
            if (n & 1) rt::hold_edits(true);
            bool closed = rt::protect_memory(reinterpret_cast<uint64_t>(shared_page), PAGE, true, false);
            if (n & 1) closed &= rt::protect_memory(reinterpret_cast<uint64_t>(page), PAGE, true, true), rt::hold_edits(false);
            if (!closed) return 1;
            std::array<uint64_t, MOST> was{};
            const auto *const words = reinterpret_cast<const volatile uint64_t *>(shared_page);
            for (unsigned v = 0; v < vps; ++v) was[v] = words[8 * v];
            for (const uint64_t until = __builtin_ia32_rdtsc() + 5000; __builtin_ia32_rdtsc() < until;) {}
            for (unsigned v = 0; v < vps; ++v) if (words[8 * v] != was[v]) late.fetch_add(1);
            if (!rt::protect_memory(reinterpret_cast<uint64_t>(shared_page), PAGE, true, true)) return 1;
            shared_open.store(true, std::memory_order_release);
        }
    }
    if (self) return 0;
    shared_open.store(true); // (by VP 0 alone: another, done first, had opened it while VP 0 still took it for closed)
    rt::protect_memory(reinterpret_cast<uint64_t>(shared_page), PAGE, true, true);
    return 0;
}
// Whole pages the VM may use.
unsigned char *memory(size_t bytes) {
#if defined(_WIN32)
    void *const at = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!at || !rt::add_memory(at, bytes, true)) std::printf(VPS_SMOKE ": FAILED: no memory\n"), std::exit(1);
    return static_cast<unsigned char *>(at);
#else
    return static_cast<unsigned char *>(std::aligned_alloc(PAGE, bytes));
#endif
}
uint64_t moves() {
    uint64_t n = 0;
    for (const auto &c : counters) n += c.moves.load();
    return n;
}
} // namespace

int main(int argc, char **argv) {
    const double seconds = argc > 1 ? std::strtod(argv[1], nullptr) : 10;
    if (argc > 2) vps = static_cast<unsigned>(std::strtoul(argv[2], nullptr, 10));
    const unsigned tokens = argc > 3 ? static_cast<unsigned>(std::strtoul(argv[3], nullptr, 10)) : 3;
    if (vps < 2 || vps > MOST) return std::printf("2 to %u VPs\n", MOST), 2;
    if (!rt::available()) return std::printf(VPS_SMOKE ": no hypervisor: skipped\n"), 77;
    if (!rt::initialize() || !rt::set_resident_timer_handler([](void *, uint64_t, uint64_t, const rt::timer_registers &) -> uint64_t { return 0; }, nullptr))
        return 1;
#if defined(_WIN32)
    if (!rt::add_runtime_modules()) return 1;
#endif
    int (*const what)(void *) = tokens ? &run : &edit;
    if (!tokens) {
        pages = memory(2 * PAGE * MOST);
        for (size_t n = 0; n < 2 * PAGE * MOST; ++n) pages[n] = 0;
        pair_pages = memory(2 * PAGE * MOST);
        for (size_t n = 0; n < 2 * PAGE * MOST; ++n) pair_pages[n] = 0;
        shared_page = memory(PAGE);
        for (size_t n = 0; n < PAGE; ++n) shared_page[n] = 0;
        rt::set_fault_handler(nullptr, &on_fault);
    }
    std::atomic<unsigned> prepared{};
    std::atomic<bool> go{};
    std::vector<std::thread> threads;
    for (unsigned v = 1; v < vps; ++v)
        threads.emplace_back([&] {
            if (!rt::prepare_vcpu_thread()) std::exit(1);
            prepared.fetch_add(1);
            while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (rt::enter(what, nullptr) != 0) std::printf(VPS_SMOKE ": FAILED: a VP left the VM\n"), std::fflush(stdout), std::_Exit(1);
        });
    while (prepared.load() < vps - 1) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    for (unsigned t = 0; t < tokens; ++t) boxes[t % vps].tokens.fetch_add(1);
    std::thread watch([&] {
        const auto began = std::chrono::steady_clock::now();
        uint64_t last = 0;
        auto moved = began;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            const auto now = std::chrono::steady_clock::now();
            if (const uint64_t n = moves(); n != last) last = n, moved = now;
            const double at = std::chrono::duration<double>(now - began).count();
            if (now - moved > std::chrono::seconds(2)) {
                std::printf(VPS_SMOKE ": FAILED: every VP asleep after %llu moves, %.1f s; tokens waiting:", static_cast<unsigned long long>(last), at);
                for (unsigned v = 0; v < vps; ++v) std::printf(" %u", boxes[v].tokens.load());
                std::printf("\n");
                std::fflush(stdout);
                std::_Exit(1);
            }
            if (at >= seconds) break;
        }
        stop.store(true);
        for (unsigned v = 0; v < vps; ++v) rt::resident_wake_vp(v);
    });
    go.store(true);
    const int rc = rt::enter(what, nullptr);
    if (rc) std::printf(VPS_SMOKE ": FAILED: VP 0 left the VM\n"), std::fflush(stdout), std::_Exit(1);
    watch.join();
    for (auto &t : threads) t.join();
    const auto done = static_cast<unsigned long long>(moves());
    if (tokens) std::printf(VPS_SMOKE ": %u VPs, %u tokens, %llu moves in %.0f s, none lost\n", vps, tokens, done, seconds);
    else {
        const rt::vp_stats n = rt::get_vp_stats();
        std::printf(VPS_SMOKE ": %u VPs, %llu edits and faults in %.0f s, %u wrong, %u late writes, %u late in a pair's window; %llu flushes at an entry, %llu of them KVM's\n", vps, done,
                    seconds, wrong.load(), late.load(), pair_late.load(), static_cast<unsigned long long>(n.entry_flushes), static_cast<unsigned long long>(n.host_flushes));
    }
#if !defined(_WIN32)
    if (!tokens && check_vectors) {
        std::printf(VPS_SMOKE ": %u times a YMM register changed across a fault, %u times zero upper halves came back in use\n", vectors_changed.load(),
                    halves_in_use.load());
        if (vectors_changed.load() || halves_in_use.load()) return 1;
    }
#endif
    return wrong.load() || late.load() || pair_late.load() ? 1 : 0;
}
