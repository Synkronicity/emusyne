#pragma once
#include <chrono>
#include <array>
#include "el1_mapping_profile.h"
#include "el1_profile.h"
#include <atomic>
#include <cerrno>
#include <mutex>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace el1::pc_profile {
inline std::mutex control_mutex;
inline profile_status control_status;
inline std::atomic<bool> start_requested{}, stop_requested{};
inline std::atomic<bool> sampling{}, sample_due{}, sampler_stop{}, sampler_done{true};
inline std::atomic<uint64_t> due_ticks{}, sampler_skipped{};
struct sample {
    uint64_t frame, ticks, deadline, pc, lr, sp, pstate;
    std::array<uint64_t, 32> callers{};
    uint32_t depth{};
};
struct interval {
    uint64_t count{}, ticks{};
};
class capture {
    std::string path_;
    std::vector<sample> samples_;
    std::map<uint64_t, interval> exits_;
    mach_timebase_info_data_t tb_{};
    uint64_t first_{}, last_{}, hz_{}, frame_{}, period_{};
    uint64_t start_{}, unix_ns_{}, end_{}, run_start_{}, host_start_{}, host_kind_{};
    uint64_t run_ticks_{}, frame_ticks_{}, frame_start_{}, skipped_{}, failures_{};
    uint64_t stack_low_{}, stack_high_{};
    bool configured_{}, started_{}, active_{}, full_{}, finished_{};
    uint32_t max_seconds_{};
    static constexpr size_t capacity = 1'000'000;
    bool check(hv_return_t rc) {
        if (rc == HV_SUCCESS)
            return true;
        ++failures_;
        fprintf(stderr, "[el1-profile] Hypervisor API failed: %#x\n", static_cast<unsigned>(rc));
        std::abort();
    }

    uint64_t ns(uint64_t ticks) const { return ticks * tb_.numer / tb_.denom; }
    static uint64_t number(const char *key, uint64_t fallback) {
        const char *text = getenv(key);
        if (!text)
            return fallback;
        char *end{};
        const auto value = strtoull(text, &end, 10);
        if (!*text || *end)
            std::abort();
        return value;
    }

    void finish_host(uint64_t now) {
        if (!host_start_)
            return;
        auto &bin = exits_[host_kind_];
        ++bin.count;
        bin.ticks += now - host_start_;
        host_start_ = 0;
    }

    void start_sampler(hv_vcpu_t vcpu) {
        sampler_stop.store(false, std::memory_order_release);
        sampler_done.store(false, std::memory_order_release);
        sampler_skipped.store(0, std::memory_order_relaxed);
        std::thread([vcpu, next = start_ + period_, period = period_]() mutable {
            pthread_setname_np("el1-pc-sampler");
            while (!sampler_stop.load(std::memory_order_acquire)) {
                mach_wait_until(next);
                if (sampler_stop.load(std::memory_order_acquire)) break;
                if (sampling.load(std::memory_order_acquire) && !sample_due.load(std::memory_order_acquire)) {
                    due_ticks.store(next, std::memory_order_relaxed);
                    sample_due.store(true, std::memory_order_release);
                    hv_vcpus_exit(&vcpu, 1);
                }
                next += period;
                if (const auto now = mach_absolute_time(); now >= next) {
                    const auto behind = (now - next) / period + 1;
                    sampler_skipped.fetch_add(behind, std::memory_order_relaxed);
                    next += behind * period;
                }
            }
            sampler_done.store(true, std::memory_order_release);
        }).detach();
    }

    void stop_sampler() {
        sampler_stop.store(true, std::memory_order_release);
        while (!sampler_done.load(std::memory_order_acquire)) std::this_thread::yield();
        sample_due.store(false, std::memory_order_release);
    }
    void publish(profile_state state, const std::string &error = {}) {
        std::lock_guard lock(control_mutex);
        if (state != profile_state::recording || control_status.state != profile_state::stopping)
            control_status.state = state;
        control_status.path = path_;
        control_status.error = error;
        control_status.samples = samples_.size();
        control_status.first_frame = first_;
        control_status.last_frame = frame_;
        control_status.elapsed_ns = started_ ? ns((finished_ ? end_ : mach_absolute_time()) - start_) : 0;
    }

    void end_interval(hv_vcpu_t vcpu) {
        if (!active_) return;
        const auto now = mach_absolute_time();
        finish_host(now);
        frame_ticks_ += now - frame_start_;
        sampling.store(false, std::memory_order_release);
        mapping_profile::active = false;
        active_ = false;
    }

    bool output_error(const std::string &file) {
        const std::string message = "Cannot save " + file + ": " + std::strerror(errno);
        std::fprintf(stderr, "[el1-profile] %s\n", message.c_str());
        publish(profile_state::failed, message);
        return false;
    }

    bool close_output(FILE *file, const std::string &path) {
        const bool failed = std::ferror(file);
        const int write_error = failed ? errno : 0;
        const int close_result = std::fclose(file);
        if (!failed && !close_result) return true;
        if (failed) errno = write_error ? write_error : EIO;
        return output_error(path);
    }

  public:
    void set_stack(uint64_t low, size_t bytes) { stack_low_ = low; stack_high_ = low + bytes; }
    void poll(hv_vcpu_t vcpu) {
        if (stop_requested.exchange(false, std::memory_order_acq_rel)) {
            start_requested.store(false, std::memory_order_release);
            if (started_ && !finished_) stop(vcpu);
            else {
                finished_ = true;
                std::lock_guard lock(control_mutex);
                control_status.state = profile_state::idle;
            }
        } else if (started_ && !finished_ && max_seconds_ &&
                   ns(mach_absolute_time() - start_) >= static_cast<uint64_t>(max_seconds_) * 1'000'000'000) {
            stop(vcpu);
        }
    }

    void begin_frame(hv_vcpu_t vcpu, uint64_t frame) {
        poll(vcpu);
        if (!configured_ || start_requested.load(std::memory_order_acquire)) {
            std::lock_guard lock(control_mutex);
            if (start_requested.exchange(false, std::memory_order_acq_rel) &&
                control_status.state == profile_state::armed) {
                const auto low = stack_low_, high = stack_high_;
                *this = capture{};
                stack_low_ = low;
                stack_high_ = high;
                configured_ = true;
                path_ = control_status.path;
                hz_ = control_status.hz;
                max_seconds_ = control_status.max_seconds;
                first_ = frame;
                last_ = UINT64_MAX;
                mach_timebase_info(&tb_);
                period_ = std::max<uint64_t>(1, 1000000000ull * tb_.denom / tb_.numer / hz_);
            } else if (!configured_) {
                configured_ = true;
                const char *path = getenv("EL1_PC_PROFILE");
                if (!path || !*path) return;
                path_ = path;
                first_ = number("EL1_PC_PROFILE_START", 7300);
                last_ = number("EL1_PC_PROFILE_END", 10950);
                hz_ = number("EL1_PC_PROFILE_HZ", 1000);
                if (path_[0] != '/' || first_ >= last_ || !hz_ || hz_ > 10000)
                    std::abort();
                mach_timebase_info(&tb_);
                period_ = std::max<uint64_t>(1, 1000000000ull * tb_.denom / tb_.numer / hz_);
                if (!finished_) {
                    control_status.state = profile_state::armed;
                    control_status.path = path_;
                    control_status.hz = hz_;
                    control_status.max_seconds = 0;
                }
            }
        }
        if (path_.empty() || finished_ || frame < first_)
            return;
        if (frame >= last_) {
            stop(vcpu);
            return;
        }
        frame_ = frame;
        if (!started_) {
            samples_.reserve(capacity);
            unix_ns_ = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
            start_ = mach_absolute_time();
            mapping_profile::data = {};
            started_ = true;
            start_sampler(vcpu);
            publish(profile_state::recording);
        }
        active_ = true;
        mapping_profile::active = true;
        frame_start_ = mach_absolute_time();
        sampling.store(true, std::memory_order_release);
    }

    void end_frame(hv_vcpu_t vcpu) {
        if (!active_)
            return;
        end_interval(vcpu);
        if (full_) stop(vcpu);
        else poll(vcpu);
        if (!finished_) {
            std::lock_guard lock(control_mutex);
            control_status.samples = samples_.size();
            control_status.last_frame = frame_;
            control_status.elapsed_ns = ns(mach_absolute_time() - start_);
        }
    }

    void before_run(hv_vcpu_t vcpu) {
        if (!active_)
            return;
        auto now = mach_absolute_time();
        finish_host(now);
        run_start_ = mach_absolute_time();
    }

    bool after_run(hv_vcpu_t vcpu, const hv_vcpu_exit_t &exit) {
        if (!active_)
            return false;
        const auto now = mach_absolute_time();
        run_ticks_ += now - run_start_;
        host_start_ = now;
        const auto ec =
            exit.reason == HV_EXIT_REASON_EXCEPTION ? (exit.exception.syndrome >> 26) & 63 : 0;
        host_kind_ = (static_cast<uint64_t>(exit.reason) << 24) | ec;
        if (exit.reason == HV_EXIT_REASON_EXCEPTION && ec == 0x16) {
            const auto hvc = exit.exception.syndrome & 0xffff;
            host_kind_ |= hvc << 8;
            if (hvc == 4) {
                uint64_t syscall{};
                check(hv_vcpu_get_reg(vcpu, HV_REG_X16, &syscall));
                host_kind_ |= (syscall & 0xffffffffull) << 32;
            }
        }
        if (exit.reason != HV_EXIT_REASON_CANCELED || !sample_due.exchange(false, std::memory_order_acq_rel))
            return false;
        if (max_seconds_ && ns(now - start_) >= static_cast<uint64_t>(max_seconds_) * 1'000'000'000) {
            stop(vcpu);
            return true;
        }
        if (samples_.size() < capacity) {
            sample row{frame_, now, due_ticks.load(std::memory_order_relaxed), 0, 0, 0, 0};
            check(hv_vcpu_get_reg(vcpu, HV_REG_PC, &row.pc));
            check(hv_vcpu_get_reg(vcpu, HV_REG_LR, &row.lr));
            check(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL1, &row.sp));
            check(hv_vcpu_get_reg(vcpu, HV_REG_CPSR, &row.pstate));
            uint64_t fp{};
            check(hv_vcpu_get_reg(vcpu, HV_REG_FP, &fp));
            const auto lower = std::max(row.sp, stack_low_);
            while (row.depth < row.callers.size() && stack_high_ >= 16 &&
                   fp >= lower && fp <= stack_high_ - 16 && !(fp & 15)) {
                uint64_t frame[2];
                std::memcpy(frame, reinterpret_cast<const void *>(fp), sizeof frame);
                if (!frame[1]) break;
                row.callers[row.depth++] = frame[1] - 4; // saved return PC -> call site
                if (frame[0] <= fp) break;
                fp = frame[0];
            }
            samples_.push_back(row);
        } else
            full_ = true;
        return true;
    }

    void stop(hv_vcpu_t vcpu) {
        if (!started_ || finished_)
            return;
        end_interval(vcpu);
        stop_sampler();
        skipped_ = sampler_skipped.load(std::memory_order_relaxed);
        end_ = mach_absolute_time();
        finished_ = true;
        if (last_ == UINT64_MAX) last_ = frame_ + 1;
        publish(profile_state::saving);
        FILE *f = fopen(path_.c_str(), "wx");
        if (!f) { output_error(path_); return; }
        fprintf(f, "frame,unix_ns,pc,lr,sp,pstate,late_ns,callers\n");
        for (const auto &s : samples_) {
            fprintf(f, "%llu,%llu,%llx,%llx,%llx,%llx,%llu,", s.frame,
                    unix_ns_ + ns(s.ticks - start_), s.pc, s.lr, s.sp, s.pstate,
                    s.ticks >= s.deadline ? ns(s.ticks - s.deadline) : 0);
            for (uint32_t n = 0; n < s.depth; ++n)
                fprintf(f, "%s%llx", n ? ";" : "", s.callers[n]);
            fputc('\n', f);
        }
        if (!close_output(f, path_)) return;
        FILE *meta = fopen((path_ + ".json").c_str(), "wx");
        if (!meta) { output_error(path_ + ".json"); return; }
        fprintf(meta,
                "{\"basis\":\"EL1 PC at sampler-forced exits (hv_vcpus_exit); elapsed intervals include preemption\","
                "\"requested_hz\":%llu,\"first_frame\":%llu,\"end_frame\":%llu,\"samples\":%zu,"
                "\"skipped_deadlines\":%llu,\"errors\":%llu,\"full\":%s,\"wall_ns\":%llu,"
                "\"frame_ns\":%llu,\"hv_run_ns\":%llu,\"last_frame_seen\":%llu,\"exits\":[",
                hz_, first_, last_, samples_.size(), skipped_, failures_, full_ ? "true" : "false",
                ns(end_ - start_), ns(frame_ticks_), ns(run_ticks_), frame_);
        bool comma = false;
        for (const auto &[kind, bin] : exits_) {
            fprintf(meta, "%s{\"kind\":%llu,\"count\":%llu,\"host_ns\":%llu}", comma ? "," : "",
                    kind, bin.count, ns(bin.ticks));
            comma = true;
        }
        fprintf(meta, "]}\n");
        if (!close_output(meta, path_ + ".json")) return;
        FILE *mapping = fopen((path_ + ".mapping.json").c_str(), "wx");
        if (!mapping) { output_error(path_ + ".mapping.json"); return; }
        const auto &m = mapping_profile::data;
        fprintf(mapping, "{\"basis\":\"instrumented resident stage-1 elapsed time; includes preemption\",\"operations\":[");
        const mapping_profile::operation ops[] = {m.map, m.protect, m.unmap};
        const char *names[] = {"map", "protect", "unmap"};
        for (unsigned n = 0; n < 3; ++n)
            fprintf(mapping, "%s{\"name\":\"%s\",\"calls\":%llu,\"pages\":%llu,\"ns\":%llu}",
                    n ? "," : "", names[n], ops[n].calls, ops[n].pages, ns(ops[n].ticks));
        fprintf(mapping, "],\"noop\":%llu,\"install\":%llu,\"revoke\":%llu,\"permission\":%llu,"
                         "\"rebind\":%llu,\"table\":%llu,\"leaf_walks\":%llu,\"allocations\":%llu,"
                         "\"tlbi_page\":%llu,\"tlbi_all\":%llu}\n",
                m.noop, m.install, m.revoke, m.permission, m.rebind, m.table, m.leaf_walks, m.allocations,
                m.tlbi_page, m.tlbi_all);
        if (!close_output(mapping, path_ + ".mapping.json")) return;
        std::vector<uint64_t> pcs;
        for (const auto &s : samples_) {
            pcs.push_back(s.pc);
            pcs.push_back(s.lr);
            for (uint32_t n = 0; n < s.depth; ++n) pcs.push_back(s.callers[n]);
        }
        std::sort(pcs.begin(), pcs.end());
        pcs.erase(std::unique(pcs.begin(), pcs.end()), pcs.end());
        FILE *symbols = fopen((path_ + ".symbols.tsv").c_str(), "wx");
        if (!symbols) { output_error(path_ + ".symbols.tsv"); return; }
        for (auto pc : pcs) {
            Dl_info info{};
            if (dladdr(reinterpret_cast<void *>(pc), &info))
                fprintf(symbols, "%llx\t%llx\t%llx\t%s\t%s\n", pc,
                        reinterpret_cast<uint64_t>(info.dli_fbase),
                        reinterpret_cast<uint64_t>(info.dli_saddr),
                        info.dli_fname ? info.dli_fname : "",
                        info.dli_sname ? info.dli_sname : "?");
        }
        if (!close_output(symbols, path_ + ".symbols.tsv")) return;
        fprintf(stderr, "[el1-profile] samples=%zu skipped=%llu errors=%llu full=%u\n",
                samples_.size(), skipped_, failures_, static_cast<unsigned>(full_));
        publish(profile_state::complete);
    }
};
inline capture session;
struct frame_scope {
    hv_vcpu_t vcpu;
    frame_scope(hv_vcpu_t v, uint64_t frame) : vcpu(v) { session.begin_frame(v, frame); }
    ~frame_scope() { session.end_frame(vcpu); }
};
} // namespace el1::pc_profile

namespace el1 {
bool start_profile(const std::string &path, uint32_t hz, uint32_t max_seconds) {
    if (path.empty() || path[0] != '/' || !hz || hz > 10000 ||
        !max_seconds || max_seconds > 3600) return false;
    std::lock_guard lock(pc_profile::control_mutex);
    auto &status = pc_profile::control_status;
    if (status.state != profile_state::idle && status.state != profile_state::complete &&
        status.state != profile_state::failed) return false;
    status = {};
    status.path = path;
    status.hz = hz;
    status.max_seconds = max_seconds;
    status.state = profile_state::armed;
    pc_profile::stop_requested.store(false, std::memory_order_release);
    pc_profile::start_requested.store(true, std::memory_order_release);
    return true;
}

void stop_profile() {
    std::lock_guard lock(pc_profile::control_mutex);
    auto &status = pc_profile::control_status;
    if (status.state != profile_state::armed && status.state != profile_state::recording) return;
    status.state = profile_state::stopping;
    pc_profile::stop_requested.store(true, std::memory_order_release);
}

profile_status get_profile_status() {
    std::lock_guard lock(pc_profile::control_mutex);
    return pc_profile::control_status;
}
} // namespace el1
