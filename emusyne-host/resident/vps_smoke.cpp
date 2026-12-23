// Several VPs waking each other (kvm_runtime.h), as the Xbox 360's threads do: a few tokens go round between them, each VP asleep
// (resident_idle_until_woken) wherever it holds none. A wake lost leaves a token with a VP that sleeps on, and in the end all sleep:
// the run fails where no token has moved for two seconds.
// With no tokens (0) each VP takes the right to write from a page of its own and writes it, over and over: its fault gives the right
// back and resumes through resume_fault_context, while every edit stops the other VPs wherever they are, in that resume too. Each
// checks its registers across the fault. A VP whose state another's stop wrote over leaves the VM by a fault nobody claims. All write
// one shared page too, which VP 0 closes and opens: once closed (its edit returned) no write may reach it, or a VP ran on a
// translation from before.
//
// usage: kvm-vps-smoke [seconds, 10] [VPs, 9] [tokens, 3; 0: edits]
#include "kvm_runtime.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

namespace {
constexpr unsigned MOST = kvm::max_vps;
struct alignas(64) box { std::atomic<uint32_t> tokens{}; };
struct alignas(64) counter { std::atomic<uint64_t> moves{}; };
std::array<box, MOST> boxes;
std::array<counter, MOST> counters;
std::atomic<bool> stop{};
std::atomic<unsigned> inside{};
unsigned vps = 9;

int run(void *) {
    const unsigned self = kvm::current_vp();
    kvm::prepare_resident_vp();
    inside.fetch_add(1);
    while (inside.load() < vps) __builtin_ia32_pause();
    uint64_t random = 0x9e3779b97f4a7c15ull * (self + 1);
    while (!stop.load(std::memory_order_acquire)) {
        // As the 360's threads: work looked for by a plain load, then a sleep, its wake cleared, and looked for again.
        if (!boxes[self].tokens.load(std::memory_order_acquire)) {
            kvm::resident_idle_until_woken();
            kvm::resident_woke();
            continue;
        }
        boxes[self].tokens.fetch_sub(1);
        random ^= random << 13, random ^= random >> 7, random ^= random << 17;
        for (unsigned n = random >> 40 & 63; n; --n) __builtin_ia32_pause();
        const unsigned to = (self + 1 + (random >> 20) % (vps - 1)) % vps;
        // First a wake for nothing, then the token and its wake a moment later: it comes as `to` clears the first and looks.
        kvm::resident_wake_vp(to);
        for (uint64_t until = __builtin_ia32_rdtsc() + (random >> 28) % 12000; __builtin_ia32_rdtsc() < until;) {}
        boxes[to].tokens.fetch_add(1);
        kvm::resident_wake_vp(to);
        counters[self].moves.fetch_add(1, std::memory_order_relaxed);
    }
    for (unsigned v = 0; v < vps; ++v) kvm::resident_wake_vp(v);
    return 0;
}
constexpr size_t PAGE = 4096;
unsigned char *pages; // each VP's, a page apart
std::atomic<unsigned> wrong{}, late{};
unsigned char *shared_page;
std::atomic<bool> shared_open{true};
bool on_fault(void *, kvm::fault_context &context) {
    static kvm::fault_context kept[MOST];
    if (context.error >= 0x10000) return false;
    if (!(context.error & 1)) return kvm::fill_memory(context.address);
    if (context.address - reinterpret_cast<uint64_t>(shared_page) < PAGE) { // closed: written again once it opens
        while (!shared_open.load(std::memory_order_acquire) && !stop.load()) __builtin_ia32_pause();
        return true;
    }
    const auto page = reinterpret_cast<uint64_t>(pages) + 2 * PAGE * kvm::current_vp();
    if (context.address - page >= PAGE) return false;
    // Handled in C on the interrupted stack, then resumed from a copy, as the 360's adapter does.
    kvm::fault_context &mine = kept[kvm::current_vp()] = context;
    kvm::resume_in_c(context, &mine, +[](kvm::fault_context *saved) {
        kvm::protect_memory(saved->address & ~uint64_t{PAGE - 1}, PAGE, true, true);
        kvm::resume_fault_context(saved);
    });
    return true;
}
int edit(void *) {
    const unsigned self = kvm::current_vp();
    kvm::prepare_resident_vp();
    inside.fetch_add(1);
    while (inside.load() < vps) __builtin_ia32_pause();
    unsigned char *const page = pages + 2 * PAGE * self;
    for (uint64_t n = 1; !stop.load(std::memory_order_acquire); ++n) {
        if (!kvm::protect_memory(reinterpret_cast<uint64_t>(page), PAGE, true, false)) return 1;
        uint64_t a = n * 3, b = n * 5, c = n * 7, d = ~n;
        asm volatile("movq %0, (%4)" : "+r"(a), "+r"(b), "+r"(c), "+r"(d) : "r"(page) : "memory", "cc");
        if (a != n * 3 || b != n * 5 || c != n * 7 || d != ~n || *reinterpret_cast<uint64_t *>(page) != n * 3) wrong.fetch_add(1);
        counters[self].moves.fetch_add(1, std::memory_order_relaxed);
        auto *const word = reinterpret_cast<std::atomic<uint64_t> *>(shared_page + 64 * self);
        if (self) for (unsigned k = 0; k < 50; ++k) word->store(n * 50 + k, std::memory_order_relaxed);
        else {
            shared_open.store(false);
            if (!kvm::protect_memory(reinterpret_cast<uint64_t>(shared_page), PAGE, true, false)) return 1;
            std::array<uint64_t, MOST> was{};
            const auto *const words = reinterpret_cast<const volatile uint64_t *>(shared_page);
            for (unsigned v = 0; v < vps; ++v) was[v] = words[8 * v];
            for (const uint64_t until = __builtin_ia32_rdtsc() + 5000; __builtin_ia32_rdtsc() < until;) {}
            for (unsigned v = 0; v < vps; ++v) if (words[8 * v] != was[v]) late.fetch_add(1);
            if (!kvm::protect_memory(reinterpret_cast<uint64_t>(shared_page), PAGE, true, true)) return 1;
            shared_open.store(true, std::memory_order_release);
        }
    }
    shared_open.store(true);
    kvm::protect_memory(reinterpret_cast<uint64_t>(shared_page), PAGE, true, true);
    return 0;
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
    if (!kvm::available()) return std::printf("kvm-vps-smoke: no KVM: skipped\n"), 77;
    if (!kvm::initialize() || !kvm::set_resident_timer_handler([](void *, uint64_t, uint64_t, const kvm::timer_registers &) -> uint64_t { return 0; }, nullptr))
        return 1;
    int (*const what)(void *) = tokens ? &run : &edit;
    if (!tokens) {
        pages = static_cast<unsigned char *>(std::aligned_alloc(PAGE, 2 * PAGE * MOST));
        for (size_t n = 0; n < 2 * PAGE * MOST; ++n) pages[n] = 0;
        shared_page = static_cast<unsigned char *>(std::aligned_alloc(PAGE, PAGE));
        for (size_t n = 0; n < PAGE; ++n) shared_page[n] = 0;
        kvm::set_fault_handler(nullptr, &on_fault);
    }
    std::atomic<unsigned> prepared{};
    std::atomic<bool> go{};
    std::vector<std::thread> threads;
    for (unsigned v = 1; v < vps; ++v)
        threads.emplace_back([&] {
            if (!kvm::prepare_vcpu_thread()) std::exit(1);
            prepared.fetch_add(1);
            while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (kvm::enter(what, nullptr) != 0) std::printf("kvm-vps-smoke: FAILED: a VP left the VM\n"), std::fflush(stdout), std::_Exit(1);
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
                std::printf("kvm-vps-smoke: FAILED: every VP asleep after %llu moves, %.1f s; tokens waiting:", static_cast<unsigned long long>(last), at);
                for (unsigned v = 0; v < vps; ++v) std::printf(" %u", boxes[v].tokens.load());
                std::printf("\n");
                std::fflush(stdout);
                std::_Exit(1);
            }
            if (at >= seconds) break;
        }
        stop.store(true);
        for (unsigned v = 0; v < vps; ++v) kvm::resident_wake_vp(v);
    });
    go.store(true);
    const int rc = kvm::enter(what, nullptr);
    if (rc) std::printf("kvm-vps-smoke: FAILED: VP 0 left the VM\n"), std::fflush(stdout), std::_Exit(1);
    watch.join();
    for (auto &t : threads) t.join();
    const auto done = static_cast<unsigned long long>(moves());
    if (tokens) std::printf("kvm-vps-smoke: %u VPs, %u tokens, %llu moves in %.0f s, none lost\n", vps, tokens, done, seconds);
    else {
        const kvm::vp_stats n = kvm::get_vp_stats();
        std::printf("kvm-vps-smoke: %u VPs, %llu edits and faults in %.0f s, %u wrong, %u late writes; %llu flushes at an entry, %llu of them KVM's\n", vps, done,
                    seconds, wrong.load(), late.load(), static_cast<unsigned long long>(n.entry_flushes), static_cast<unsigned long long>(n.host_flushes));
    }
    return wrong.load() || late.load() ? 1 : 0;
}
