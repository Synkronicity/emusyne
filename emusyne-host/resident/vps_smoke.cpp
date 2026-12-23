// Several VPs waking each other (kvm_runtime.h), as the Xbox 360's threads do: a few tokens go round between them, each VP asleep
// (resident_idle_until_woken) wherever it holds none. A wake lost leaves a token with a VP that sleeps on, and in the end all sleep:
// the run fails where no token has moved for two seconds.
//
// usage: kvm-vps-smoke [seconds, 10] [VPs, 9] [tokens, 3]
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
    std::atomic<unsigned> prepared{};
    std::atomic<bool> go{};
    std::vector<std::thread> threads;
    for (unsigned v = 1; v < vps; ++v)
        threads.emplace_back([&] {
            if (!kvm::prepare_vcpu_thread()) std::exit(1);
            prepared.fetch_add(1);
            while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (kvm::enter(&run, nullptr) != 0) std::exit(1);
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
    const int rc = kvm::enter(&run, nullptr);
    watch.join();
    for (auto &t : threads) t.join();
    std::printf("kvm-vps-smoke: %u VPs, %u tokens, %llu moves in %.0f s, none lost\n", vps, tokens, static_cast<unsigned long long>(moves()), seconds);
    return rc;
}
