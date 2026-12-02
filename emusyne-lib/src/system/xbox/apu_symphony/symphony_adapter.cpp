#include "symphony_adapter.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include "system/xbox/xbox_bus.h"

namespace XBOX::SYMPHONY {
namespace {
[[nodiscard]] inline f32 soft_clip_sample(f32 x) noexcept {
    if (!(x == x)) return 0.0f;
    constexpr f32 knee = 0.92f;
    constexpr f32 headroom = 1.0f - knee;
    const f32 ax = std::fabs(x);
    if (ax <= knee) return x;
    const f32 shaped = knee + headroom * std::tanh((ax - knee) * (1.0f / headroom));
    return std::copysign(shaped, x);
}
} // namespace

void aci_mix_ring::ensure_allocated() {
    if (!samples) {
        samples = std::make_unique<f32[]>(static_cast<size_t>(capacity) * 2u);
    }
}

void aci_mix_ring::reset() noexcept {
    write_pos.store(0, std::memory_order_relaxed);
    read_pos.store(0, std::memory_order_relaxed);
}

void aci_mix_ring::push_stereo(f32 l, f32 r) noexcept {
    f32 *const buf = samples.get();
    if (!buf) return;
    const u32 w = write_pos.load(std::memory_order_relaxed);
    const u32 r_pos = read_pos.load(std::memory_order_acquire);
    if (w - r_pos >= capacity) return;
    const size_t idx = static_cast<size_t>(w & mask) * 2u;
    buf[idx] = l;
    buf[idx + 1u] = r;
    write_pos.store(w + 1u, std::memory_order_release);
}

u32 aci_mix_ring::pop_stereo(f32 *out, u32 frames) noexcept {
    const f32 *const buf = samples.get();
    if (!buf || !frames) return 0;
    const u32 r = read_pos.load(std::memory_order_relaxed);
    const u32 w = write_pos.load(std::memory_order_acquire);
    const u32 avail = w - r;
    const u32 count = std::min(frames, avail);
    for (u32 i = 0; i < count; ++i) {
        const size_t idx = static_cast<size_t>((r + i) & mask) * 2u;
        out[static_cast<size_t>(i) * 2u] = buf[idx];
        out[static_cast<size_t>(i) * 2u + 1u] = buf[idx + 1u];
    }
    read_pos.store(r + count, std::memory_order_release);
    return count;
}

void fe_write_ring::ensure_allocated() {
    if (!entries) {
        entries = std::make_unique<fe_write_cmd[]>(capacity);
    }
}

void fe_write_ring::reset() noexcept {
    write_pos.store(0u, std::memory_order_relaxed);
    read_pos.store(0u, std::memory_order_relaxed);
}

bool fe_write_ring::has_space() const noexcept {
    if (!entries) return false;
    const u32 w = write_pos.load(std::memory_order_relaxed);
    const u32 r = read_pos.load(std::memory_order_acquire);
    return (w - r) < capacity;
}

bool fe_write_ring::push(u32 offset, u8 width, u32 value) noexcept {
    fe_write_cmd *const buf = entries.get();
    if (!buf) return false;
    const u32 w = write_pos.load(std::memory_order_relaxed);
    const u32 r = read_pos.load(std::memory_order_acquire);
    if ((w - r) >= capacity) return false;
    buf[w & mask] = fe_write_cmd{offset, value, width};
    write_pos.store(w + 1u, std::memory_order_release);
    return true;
}

bool fe_write_ring::pop(fe_write_cmd &out) noexcept {
    const fe_write_cmd *const buf = entries.get();
    if (!buf) return false;
    const u32 r = read_pos.load(std::memory_order_relaxed);
    const u32 w = write_pos.load(std::memory_order_acquire);
    if (r == w) return false;
    out = buf[r & mask];
    read_pos.store(r + 1u, std::memory_order_release);
    return true;
}

adapter::~adapter() {
    emit_perf_summary();
    if (core_) {
        symphony_apu_destroy(core_);
        core_ = nullptr;
    }
}

void adapter::attach(XBOX::core *board) {
    board_ = board;
    aci_ring_.ensure_allocated();
    fe_write_ring_.ensure_allocated();
    bus_.opaque = this;
    bus_.ram_size = XBOX::core::ram_size;
    bus_.ram_read = &adapter::host_ram_read;
    bus_.ram_write = &adapter::host_ram_write;
    bus_.set_irq = &adapter::host_set_irq;
    if (!core_) {
        core_ = symphony_apu_create(&bus_);
    }
    fast_ists_.store(core_ ? symphony_apu_ists(core_) : 0u, std::memory_order_release);
    apply_config(cfg_);
}

void adapter::reset() {
    emit_perf_summary();
    sample_ticks_ = 0;
    sample_remainder_ = 0;
    sample_counter_ = 0;
    fast_xgscnt_.store(0u, std::memory_order_release);
    fast_ists_.store(0u, std::memory_order_release);
    irq_level_ = false;
    logged_se_start_ = false;
    logged_first_subframe_ = false;
    aci_ring_.reset();
    fe_write_ring_.reset();
    if (core_) {
        symphony_apu_reset(core_);
        fast_ists_.store(symphony_apu_ists(core_), std::memory_order_release);
    }
    apply_config(cfg_);
}

void adapter::apply_config(const config &cfg) {
    cfg_ = cfg;
    if (core_) {
        symphony_apu_set_mode(
            core_,
            cfg_.dsp == config::dsp_mode::lle,
            cfg_.eeprom_surround_51,
            cfg_.endpoint == config::endpoint_mode::headphones,
            static_cast<u8>(cfg_.legacy),
            cfg_.hle_room_size,
            cfg_.hle_damping,
            cfg_.hle_wet_level);
    }
}

bool adapter::read_fast(u32 offset, u8 width, u32 &value) const noexcept {
    if (!core_ || width != 4u) return false;
    switch (offset) {
        case 0x20010u:
            if (!fe_write_ring_.has_space()) return false;
            value = 0x80u;
            return true;
        case 0x200Cu:
            value = fast_xgscnt_.load(std::memory_order_acquire);
            return true;
        case 0x1000u:
            value = fast_ists_.load(std::memory_order_acquire);
            return true;
        default:
            return false;
    }
}

bool adapter::write_fast(u32 offset, u8 width, u32 value) noexcept {
    // Route FE_CONTROL PIO methods (0x20000..0x20007) through the locked path
    // so FECTL HALTED -> FREE_RUNNING transitions wake apu_thread immediately.
    if (!core_ || offset < 0x20008u || offset >= 0x22000u) return false;
    if (width != 1u && width != 2u && width != 4u) return false;
    if (fe_write_ring_.push(offset, width, value)) {
        perf_fe_queued_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }
    perf_fe_full_.fetch_add(1u, std::memory_order_relaxed);
    return false;
}

void adapter::drain_fe_writes() noexcept {
    if (!core_) return;
    fe_write_cmd cmd{};
    bool drained_any = false;
    while (fe_write_ring_.pop(cmd)) {
        symphony_apu_mmio_write(core_, cmd.offset, cmd.width, cmd.value);
        drained_any = true;
    }
    if (drained_any) {
        fast_ists_.store(symphony_apu_ists(core_), std::memory_order_release);
        const bool now_irq = symphony_apu_irq_level(core_);
        if (now_irq != irq_level_) {
            irq_level_ = now_irq;
            if (board_) board_->apu_irq_changed();
        }
    }
}

void adapter::emit_perf_summary() noexcept {
    const u64 subframes = perf_subframes_;
    const u64 total_ns = perf_total_ns_;
    const u64 max_ns = perf_max_ns_;
    const u64 fe_q = perf_fe_queued_.exchange(0u, std::memory_order_relaxed);
    const u64 fe_full = perf_fe_full_.exchange(0u, std::memory_order_relaxed);
    const u64 lock_wr = perf_lock_writes_;
    const f32 peak_raw = perf_peak_raw_;

    perf_lock_writes_ = 0;
    perf_subframes_ = 0;
    perf_total_ns_ = 0;
    perf_max_ns_ = 0;
    perf_peak_raw_ = 0.0f;

    if (subframes <= 100u) return;

    uint64_t gp_cycles_sum = 0u;
    uint64_t gp_cap_hits = 0u;
    if (core_) {
        symphony_apu_get_gp_perf(core_, &gp_cycles_sum, &gp_cap_hits);
    }
    const double avg_us = (static_cast<double>(total_ns) / static_cast<double>(subframes)) * 1e-3;
    const double max_us = static_cast<double>(max_ns) * 1e-3;
    const u64 gp_cyc_avg = gp_cycles_sum / subframes;

    std::fprintf(stderr,
                 "[symphony-perf] subframes=%llu avg=%.1fus max=%.1fus (gp_cyc_avg=%llu gp_cap_hits=%llu) fe_q=%llu fe_full=%llu lock_wr=%llu peak_raw=%.3f\n",
                 static_cast<unsigned long long>(subframes),
                 avg_us,
                 max_us,
                 static_cast<unsigned long long>(gp_cyc_avg),
                 static_cast<unsigned long long>(gp_cap_hits),
                 static_cast<unsigned long long>(fe_q),
                 static_cast<unsigned long long>(fe_full),
                 static_cast<unsigned long long>(lock_wr),
                 static_cast<double>(peak_raw));
}

bool adapter::read(u32 offset, u8 width, u32 &value) {
    if (!core_) {
        value = 0;
        return false;
    }
    drain_fe_writes();
    return symphony_apu_mmio_read(core_, offset, width, &value);
}

bool adapter::write(u32 offset, u8 width, u32 value) {
    if (!core_) return false;
    ++perf_lock_writes_;
    const bool was_fe_halted = symphony_apu_fe_halted(core_);
    drain_fe_writes();
    const bool was_running = symphony_apu_se_running(core_);
    const bool ok = symphony_apu_mmio_write(core_, offset, width, value);
    if (ok && (offset & ~3u) == 0x200Cu && value == 0u) {
        sample_counter_ = 0;
        sample_remainder_ = 0;
        fast_xgscnt_.store(0u, std::memory_order_release);
    }
    fast_ists_.store(symphony_apu_ists(core_), std::memory_order_release);
    const bool now_irq = symphony_apu_irq_level(core_);
    if (now_irq != irq_level_) {
        irq_level_ = now_irq;
        if (board_) board_->apu_irq_changed();
    }
    const bool unhalted_fe = was_fe_halted && !symphony_apu_fe_halted(core_);
    if (!was_running && symphony_apu_se_running(core_) && board_) {
        const u64 now = board_->now();
        sample_ticks_ = now;
        sample_remainder_ = 0;
        if (!logged_se_start_) {
            logged_se_start_ = true;
            std::fprintf(stderr,
                         "[symphony] First SE start (xcntmode=%u, sample_ticks=%llu)\n",
                         symphony_apu_xcntmode(core_),
                         static_cast<unsigned long long>(sample_ticks_));
        }
        if (board_->apu_host.thread.enabled) {
            board_->apu_publish_horizon(now);
            board_->apu_kick();
        } else if (!board_->stopped.valid) {
            board_->schedule_deadline(board_->apu_deadline());
            board_->cpu.refresh_scheduler_deadline();
        }
    } else if (unhalted_fe && board_ && board_->apu_host.thread.enabled) {
        board_->apu_publish_horizon(board_->now());
        board_->apu_kick();
    }
    return ok;
}

bool adapter::irq() const noexcept {
    return core_ ? symphony_apu_irq_level(core_) : false;
}

bool adapter::should_suppress_aci_pcm() noexcept {
    if (!core_ || !board_) return false;
    u32 gp_phys = 0, gp_len = 0, ep_phys = 0, ep_len = 0;
    if (!symphony_apu_get_fifo0_ranges(core_, &gp_phys, &gp_len, &ep_phys, &ep_len)) {
        return false;
    }
    const bool suppress =
        (gp_len > 0u && board_->aci_pcm_ring_contains(gp_phys, gp_len)) ||
        (ep_len > 0u && board_->aci_pcm_ring_contains(ep_phys, ep_len));
    if (suppress) {
        aci_ring_.reset();
    }
    return suppress;
}

void adapter::push_aci_pcm(f32 l, f32 r) noexcept {
    aci_ring_.push_stereo(l, r);
}

u64 adapter::next_deadline(u64 timing_hz) const noexcept {
    if (!core_ || !symphony_apu_se_running(core_) || !timing_hz) {
        return static_cast<u64>(std::numeric_limits<i64>::max());
    }
    const u64 remaining_samples = 32u - (sample_counter_ & 31u);
    const unsigned __int128 target_ticks = static_cast<unsigned __int128>(remaining_samples) * timing_hz;
    const unsigned __int128 numerator = target_ticks > sample_remainder_ ? (target_ticks - sample_remainder_) : 0u;
    const u64 delta = static_cast<u64>((numerator + 47'999u) / 48'000u);
    return sample_ticks_ + delta;
}

void adapter::advance(u64 now, u64 timing_hz) {
    if (!core_ || !timing_hz || (board_ && board_->apu_stopped())) return;
    drain_fe_writes();
    if (!symphony_apu_se_running(core_)) {
        if (now > sample_ticks_) sample_ticks_ = now;
        sample_remainder_ = 0;
        return;
    }
    if (now <= sample_ticks_) return;

    // Cap catch-up work per advance() slice to 16 subframes (512 samples = 10.67 ms)
    // so host stalls never hold apu_lock for tens of milliseconds or flood audio_ring
    // past audiowrap's 100 ms latency cap.
    const u64 max_catchup_ticks = static_cast<u64>(
        (static_cast<unsigned __int128>(512u) * timing_hz + 47'999u) / 48'000u);
    if (now - sample_ticks_ > max_catchup_ticks) {
        const u64 drop_end = now - max_catchup_ticks;
        const unsigned __int128 dropped_total =
            static_cast<unsigned __int128>(drop_end - sample_ticks_) * 48'000u + sample_remainder_;
        const u64 dropped_samples = static_cast<u64>(dropped_total / timing_hz);
        sample_remainder_ = static_cast<u64>(dropped_total % timing_hz);
        sample_ticks_ = drop_end;
        if (dropped_samples > 0u) {
            const u32 delta = static_cast<u32>(dropped_samples);
            sample_counter_ += delta;
            symphony_apu_advance_xgscnt(core_, delta);
            fast_xgscnt_.fetch_add(delta, std::memory_order_release);
        }
    }

    do {
        const u64 end = std::min(now, next_deadline(timing_hz));
        if (end > sample_ticks_) {
            if (symphony_apu_se_running(core_)) {
                const unsigned __int128 total =
                    static_cast<unsigned __int128>(end - sample_ticks_) * 48'000u + sample_remainder_;
                const u64 samples = static_cast<u64>(total / timing_hz);
                sample_remainder_ = static_cast<u64>(total % timing_hz);
                const bool frame = samples + (sample_counter_ & 31u) >= 32u;
                sample_counter_ += static_cast<u32>(samples);
                if (samples > 0u) {
                    const u32 delta = static_cast<u32>(samples);
                    symphony_apu_advance_xgscnt(core_, delta);
                    fast_xgscnt_.fetch_add(delta, std::memory_order_release);
                }
                if (frame) {
                    step_one_subframe();
                }
            } else {
                sample_remainder_ = 0;
            }
            sample_ticks_ = end;
        }
        if (end >= now) break;
    } while (!board_ || !board_->apu_stopped());
}

void adapter::step_one_subframe() {
    if (!core_) return;
    drain_fe_writes();

    const auto t0 = std::chrono::steady_clock::now();

    float ch6[32][6]{};
    symphony_apu_step_subframe(core_, ch6);
    fast_ists_.store(symphony_apu_ists(core_), std::memory_order_release);

    const bool now_irq = symphony_apu_irq_level(core_);
    if (now_irq != irq_level_) {
        irq_level_ = now_irq;
        if (board_) board_->apu_irq_changed();
    }

    f32 aci_pcm[64];
    const u32 aci_frames = aci_ring_.pop_stereo(aci_pcm, 32u);
    for (u32 i = 0; i < aci_frames; ++i) {
        ch6[i][0] += aci_pcm[i * 2u];
        ch6[i][1] += aci_pcm[i * 2u + 1u];
    }

    f32 subframe_peak = 0.0f;
    for (u32 i = 0; i < 32u; ++i) {
        for (u32 c = 0; c < 6u; ++c) {
            const f32 a = std::fabs(ch6[i][c]);
            if (a > subframe_peak) subframe_peak = a;
        }
    }
    if (subframe_peak > perf_peak_raw_) perf_peak_raw_ = subframe_peak;

    const auto finish_perf = [&]() noexcept {
        const auto t1 = std::chrono::steady_clock::now();
        const u64 elapsed_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        ++perf_subframes_;
        perf_total_ns_ += elapsed_ns;
        if (elapsed_ns > perf_max_ns_) perf_max_ns_ = elapsed_ns;
    };

    audio_output_ring *const ring = board_ ? board_->audio_ring : nullptr;
    if (!ring) {
        finish_perf();
        return;
    }

    ring->set_input_rate(48'000u);
    const f32 vol = cfg_.master_volume;

    const bool discrete_51 = ring->channels == 6u &&
                             cfg_.eeprom_surround_51 &&
                             cfg_.endpoint == config::endpoint_mode::speakers &&
                             cfg_.legacy == config::legacy_mode::none;

    if (discrete_51) {
        // Symphony SMPTE (0=FL, 1=FR, 2=FC, 3=LFE, 4=RL, 5=RR) ->
        // Emusyne AC-3  (0=L,  1=C,  2=R,  3=Ls,  4=Rs, 5=LFE)
        f32 out6[32][6];
        for (u32 i = 0; i < 32u; ++i) {
            out6[i][0] = soft_clip_sample(ch6[i][0] * vol);
            out6[i][1] = soft_clip_sample(ch6[i][2] * vol);
            out6[i][2] = soft_clip_sample(ch6[i][1] * vol);
            out6[i][3] = soft_clip_sample(ch6[i][4] * vol);
            out6[i][4] = soft_clip_sample(ch6[i][5] * vol);
            out6[i][5] = soft_clip_sample(ch6[i][3] * vol);
        }
        ring->push_frames(&out6[0][0], 32u);
        if (!logged_first_subframe_) {
            logged_first_subframe_ = true;
            std::fprintf(stderr,
                         "[symphony] First subframe pushed to audio_ring (channels=%u, eeprom_5_1=%u, dsp=%s, endpoint=%s)\n",
                         ring->channels,
                         cfg_.eeprom_surround_51 ? 1u : 0u,
                         cfg_.dsp == config::dsp_mode::lle ? "lle" : "hle",
                         cfg_.endpoint == config::endpoint_mode::speakers ? "speakers" : "headphones");
        }
        finish_perf();
        return;
    }

    float out2[32][2]{};
    if (cfg_.eeprom_surround_51 && cfg_.endpoint == config::endpoint_mode::headphones) {
        symphony_binaural_downmix_f32(core_, ch6, out2);
    } else if (cfg_.eeprom_surround_51 && cfg_.legacy == config::legacy_mode::pro_logic_ii) {
        symphony_prologic_downmix_f32(core_, ch6, out2);
    } else {
        constexpr f32 k = 0.70710678f;
        const f32 norm = cfg_.eeprom_surround_51 ? 0.58f : 1.0f;
        for (u32 i = 0; i < 32u; ++i) {
            out2[i][0] = (ch6[i][0] + k * (ch6[i][2] + ch6[i][4])) * norm;
            out2[i][1] = (ch6[i][1] + k * (ch6[i][2] + ch6[i][5])) * norm;
        }
    }

    for (u32 i = 0; i < 32u; ++i) {
        out2[i][0] = soft_clip_sample(out2[i][0] * vol);
        out2[i][1] = soft_clip_sample(out2[i][1] * vol);
    }

    if (ring->channels == 6u) {
        f32 out6[32][6];
        for (u32 i = 0; i < 32u; ++i) {
            out6[i][0] = out2[i][0];
            out6[i][1] = 0.0f;
            out6[i][2] = out2[i][1];
            out6[i][3] = 0.0f;
            out6[i][4] = 0.0f;
            out6[i][5] = 0.0f;
        }
        ring->push_frames(&out6[0][0], 32u);
    } else if (ring->channels == 2u) {
        ring->push_frames(&out2[0][0], 32u);
    }

    if (!logged_first_subframe_) {
        logged_first_subframe_ = true;
        std::fprintf(stderr,
                     "[symphony] First subframe pushed to audio_ring (channels=%u, eeprom_5_1=%u, dsp=%s, endpoint=%s)\n",
                     ring->channels,
                     cfg_.eeprom_surround_51 ? 1u : 0u,
                     cfg_.dsp == config::dsp_mode::lle ? "lle" : "hle",
                     cfg_.endpoint == config::endpoint_mode::speakers ? "speakers" : "headphones");
    }
    finish_perf();
}

bool adapter::host_ram_read(void *opaque, u32 phys_addr, void *dst, u32 len) {
    auto *const self = static_cast<adapter *>(opaque);
    if (!self || !self->board_) {
        if (dst && len) std::memset(dst, 0, len);
        return false;
    }
    auto &b = *self->board_;
    auto *out = static_cast<u8 *>(dst);
    bool ok = true;
    while (len > 0) {
        u32 chunk = std::min(len, 4096u - (phys_addr & 4095u));
        const u32 physical = b.ram_backing_address(phys_addr);
        if (physical <= XBOX::core::ram_size - chunk) {
            while (chunk < len) {
                const u32 next_page_chunk = std::min(len - chunk, 4096u);
                const u32 next_physical = b.ram_backing_address(phys_addr + chunk);
                if (next_physical != physical + chunk ||
                    physical > XBOX::core::ram_size - (chunk + next_page_chunk)) {
                    break;
                }
                chunk += next_page_chunk;
            }
            b.apu_settle(physical, chunk, false);
            std::memcpy(out, b.ram_data() + physical, chunk);
        } else {
            std::memset(out, 0, chunk);
            ok = false;
        }
        phys_addr += chunk;
        out += chunk;
        len -= chunk;
    }
    return ok;
}

bool adapter::host_ram_write(void *opaque, u32 phys_addr, const void *src, u32 len) {
    auto *const self = static_cast<adapter *>(opaque);
    if (!self || !self->board_) return false;
    auto &b = *self->board_;
    const auto *in = static_cast<const u8 *>(src);
    bool ok = true;
    while (len > 0) {
        u32 chunk = std::min(len, 4096u - (phys_addr & 4095u));
        const u32 physical = b.ram_backing_address(phys_addr);
        if (physical <= XBOX::core::ram_size - chunk) {
            while (chunk < len) {
                const u32 next_page_chunk = std::min(len - chunk, 4096u);
                const u32 next_physical = b.ram_backing_address(phys_addr + chunk);
                if (next_physical != physical + chunk ||
                    physical > XBOX::core::ram_size - (chunk + next_page_chunk)) {
                    break;
                }
                chunk += next_page_chunk;
            }
            b.apu_store(physical, in, chunk);
        } else {
            ok = false;
        }
        phys_addr += chunk;
        in += chunk;
        len -= chunk;
    }
    return ok;
}

void adapter::host_set_irq(void *opaque, bool level) {
    auto *const self = static_cast<adapter *>(opaque);
    if (!self) return;
    if (self->irq_level_ != level) {
        self->irq_level_ = level;
        if (self->board_) self->board_->apu_irq_changed();
    }
}

} // namespace XBOX::SYMPHONY
