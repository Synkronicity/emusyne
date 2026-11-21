#pragma once

// A signal delayed by kernel execution is observed on return to userspace.
#if defined(__APPLE__) && defined(__aarch64__)
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/ucontext.h>
#include <time.h>

namespace native_pc_sample {
struct record { uint64_t ticks, pc, frame, sent_ticks; };
static_assert(sizeof(record) == 32);
class sampler;
inline std::atomic<sampler *> active{};
static_assert(std::atomic<sampler *>::is_always_lock_free);
static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);

class sampler {
    static constexpr i32 signal_number = SIGPROF;
    std::unique_ptr<record[]> records_;
    std::thread timer_;
    pthread_t owner_{};
    struct sigaction old_action_{};
    sigset_t old_mask_{};
    std::atomic<bool> stop_{false}, pending_{false};
    std::atomic<uint64_t> size_{0}, sent_ticks_{0}, frame_{0};
    uint64_t capacity_{}, sent_{}, skipped_{}, coalesced_{}, errors_{};
    uint64_t start_ticks_{}, end_ticks_{}, start_unix_ns_{}, owner_cpu0_{}, owner_cpu_ns_{};
    uint64_t timer_cpu_ns_{}, rate_{}, period_ticks_{};
    mach_timebase_info_data_t tb_{};
    std::string path_;
    bool running_{}, full_{};

    static uint64_t clock_ns(clockid_t clock) {
        timespec t{};
        clock_gettime(clock, &t);
        return static_cast<uint64_t>(t.tv_sec) * 1000000000 + static_cast<uint64_t>(t.tv_nsec);
    }

    static void handler(i32, siginfo_t *, void *context) {
        const i32 saved_errno = errno;
        sampler *s = active.load(std::memory_order_acquire);
        if (s && s->pending_.load(std::memory_order_acquire)) {
            const uint64_t i = s->size_.load(std::memory_order_relaxed);
            if (i < s->capacity_) {
                const auto *uc = static_cast<ucontext_t *>(context);
                const uint64_t pc = arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
                s->records_[i] = {mach_absolute_time(), pc,
                    s->frame_.load(std::memory_order_relaxed),
                    s->sent_ticks_.load(std::memory_order_relaxed)};
                s->size_.store(i + 1, std::memory_order_release);
            }
            s->pending_.store(false, std::memory_order_release);
        }
        errno = saved_errno;
    }

    void timer_loop() {
        sigset_t set;
        sigemptyset(&set); sigaddset(&set, signal_number);
        pthread_sigmask(SIG_BLOCK, &set, nullptr);
        const uint64_t cpu0 = clock_ns(CLOCK_THREAD_CPUTIME_ID);
        uint64_t next = start_ticks_ + period_ticks_;
        const uint64_t spin_ticks = static_cast<uint64_t>(20000) * tb_.denom / tb_.numer;
        while (!stop_.load(std::memory_order_acquire)) {
            uint64_t now = mach_absolute_time();
            if (now < next) {
                if (next - now > spin_ticks) mach_wait_until(next - spin_ticks);
                continue;
            }
            skipped_ += (now - next) / period_ticks_;
            next += ((now - next) / period_ticks_ + 1) * period_ticks_;
            if (size_.load(std::memory_order_acquire) >= capacity_) {
                full_ = true;
                break;
            }
            if (pending_.exchange(true, std::memory_order_acq_rel)) {
                ++coalesced_;
                continue;
            }
            sent_ticks_.store(now, std::memory_order_relaxed);
            const i32 error = pthread_kill(owner_, signal_number);
            if (error) { ++errors_; pending_.store(false, std::memory_order_release); break; }
            ++sent_;
        }
        timer_cpu_ns_ = clock_ns(CLOCK_THREAD_CPUTIME_ID) - cpu0;
    }

    void write_output() {
        FILE *f = fopen(path_.c_str(), "wb");
        if (!f) { fprintf(stderr, "[native-pc-sample] output failed: %s\n", strerror(errno)); return; }
        const uint64_t count = size_.load(std::memory_order_acquire);
        const char magic[16] = "NATIVEPCSAMPLE1";
        const uint64_t header[] = {sizeof(record), count, rate_, tb_.numer, tb_.denom,
            start_ticks_, end_ticks_, start_unix_ns_, sent_, skipped_, coalesced_, errors_};
        const bool ok = fwrite(magic, 1, 16, f) == 16 &&
            fwrite(header, sizeof(header), 1, f) == 1 &&
            fwrite(records_.get(), sizeof(record), count, f) == count;
        const bool closed = fclose(f) == 0;
        const f64 seconds = static_cast<f64>(end_ticks_ - start_ticks_) * tb_.numer / tb_.denom / 1e9;
        FILE *meta = fopen((path_ + ".json").c_str(), "w");
        if (meta) {
            fprintf(meta, "{\"format\":1,\"basis\":\"targeted-signal-delivery-not-on-CPU\","
                "\"requested_hz\":%llu,\"delivered\":%llu,\"sent\":%llu,"
                "\"skipped_deadlines\":%llu,\"pending_deadlines\":%llu,"
                "\"send_errors\":%llu,\"wall_seconds\":%.9f,\"delivered_hz\":%.3f,"
                "\"owner_cpu_ns\":%llu,\"timer_cpu_ns\":%llu,\"buffer_full\":%s,"
                "\"output_ok\":%s}\n",
                rate_, count, sent_, skipped_, coalesced_, errors_, seconds,
                seconds > 0 ? count / seconds : 0, owner_cpu_ns_, timer_cpu_ns_,
                full_ ? "true" : "false", ok && closed ? "true" : "false");
            fclose(meta);
        }
        std::vector<uint64_t> pcs;
        pcs.reserve(count);
        for (uint64_t i = 0; i < count; ++i) pcs.push_back(records_[i].pc);
        std::sort(pcs.begin(), pcs.end());
        pcs.erase(std::unique(pcs.begin(), pcs.end()), pcs.end());
        FILE *symbols = fopen((path_ + ".symbols.tsv").c_str(), "w");
        if (symbols) {
            for (uint64_t pc : pcs) {
                Dl_info info{};
                if (dladdr(reinterpret_cast<void *>(pc), &info))
                    fprintf(symbols, "%llx\t%llx\t%s\t%s\n", pc,
                        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(info.dli_fbase)),
                        info.dli_fname ? info.dli_fname : "",
                        info.dli_sname ? info.dli_sname : "<unknown>");
            }
            fclose(symbols);
        }
        fprintf(stderr, "[native-pc-sample] requested=%lluHz delivered=%llu (%.1fHz) "
            "sent=%llu skipped=%llu pending=%llu full=%u output=%s\n",
            rate_, count, seconds > 0 ? count / seconds : 0, sent_, skipped_, coalesced_,
            static_cast<u32>(full_), ok && closed ? "ok" : "FAILED");
    }

public:
    ~sampler() { stop(); }
    bool start(const std::string &path, uint64_t hz, uint64_t capacity = 8u * 1024 * 1024) {
        if (running_ || hz == 0 || hz > 100000 || capacity == 0 || active.load()) return false;
        if (sigaction(signal_number, nullptr, &old_action_) || old_action_.sa_handler != SIG_DFL)
            return false;
        pthread_sigmask(SIG_SETMASK, nullptr, &old_mask_);
        if (sigismember(&old_mask_, signal_number)) return false;
        owner_ = pthread_self();
        records_ = std::make_unique<record[]>(capacity);
        capacity_ = capacity; path_ = path; rate_ = hz;
        mach_timebase_info(&tb_);
        period_ticks_ = std::max<uint64_t>(1, (1000000000 / hz) * tb_.denom / tb_.numer);
        size_ = 0; stop_ = false; pending_ = false;
        sent_ = skipped_ = coalesced_ = errors_ = 0; full_ = false;
        start_unix_ns_ = clock_ns(CLOCK_REALTIME);
        start_ticks_ = mach_absolute_time();
        owner_cpu0_ = clock_ns(CLOCK_THREAD_CPUTIME_ID);
        struct sigaction action{};
        action.sa_sigaction = handler; action.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
        sigemptyset(&action.sa_mask);
        sampler *expected = nullptr;
        if (!active.compare_exchange_strong(expected, this)) return false;
        if (sigaction(signal_number, &action, nullptr)) { active = nullptr; return false; }
        running_ = true;
        try { timer_ = std::thread([this] { timer_loop(); }); }
        catch (...) { stop(); throw; }
        return true;
    }

    void set_frame(uint64_t frame) { frame_.store(frame, std::memory_order_relaxed); }
    void stop() {
        if (!running_) return;
        if (!pthread_equal(owner_, pthread_self())) std::abort();
        stop_.store(true, std::memory_order_release);
        if (timer_.joinable()) timer_.join();
        sigset_t set, pending;
        sigemptyset(&set); sigaddset(&set, signal_number);
        pthread_sigmask(SIG_BLOCK, &set, nullptr);
        sigpending(&pending);
        if (sigismember(&pending, signal_number)) { i32 sig{}; sigwait(&set, &sig); }
        end_ticks_ = mach_absolute_time();
        owner_cpu_ns_ = clock_ns(CLOCK_THREAD_CPUTIME_ID) - owner_cpu0_;
        active.store(nullptr, std::memory_order_release);
        sigaction(signal_number, &old_action_, nullptr);
        pthread_sigmask(SIG_SETMASK, &old_mask_, nullptr);
        running_ = false;
        write_output();
        records_.reset();
    }
};

inline void benchmark_frame_completed(uint64_t run_identity) {
    struct frame_sampler {
        sampler sample;
        uint64_t run{}, completed{}, first{}, last{}, hz{};
        std::string path;
        frame_sampler() {
            const char *p = getenv("PC_BENCH_NATIVE_SAMPLE");
            if (!p || !*p) return;
            path = p;
            auto number = [](const char *key, uint64_t fallback) {
                const char *v = getenv(key);
                if (!v || !*v) return fallback;
                char *end{};
                const auto n = strtoull(v, &end, 10);
                if (*end) std::abort();
                return static_cast<uint64_t>(n);
            };
            hz = number("PC_BENCH_NATIVE_SAMPLE_HZ", 1000);
            first = number("PC_BENCH_NATIVE_SAMPLE_START", 0);
            last = number("PC_BENCH_NATIVE_SAMPLE_END", UINT64_MAX);
            if (!hz || hz > 100000 || first >= last) std::abort();
        }
    };
    thread_local frame_sampler state;
    if (state.path.empty()) return;
    if (state.run != run_identity) {
        state.sample.stop(); state.run = run_identity; state.completed = 0;
    }
    ++state.completed;
    state.sample.set_frame(state.completed);
    if (state.completed == std::max<uint64_t>(1, state.first)) {
        if (!state.sample.start(state.path, state.hz,
                std::max<uint64_t>(8u * 1024 * 1024, state.hz * 240))) {
            fprintf(stderr, "[native-pc-sample] cannot own SIGPROF/target thread\n");
            std::abort();
        }
    }
    if (state.completed == state.last) state.sample.stop();
}
} // namespace native_pc_sample
#else
#include <cstdint>
namespace native_pc_sample { inline void benchmark_frame_completed(uint64_t) {} }
#endif
