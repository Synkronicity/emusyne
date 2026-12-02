#pragma once

#include <atomic>
#include <memory>
#include "helpers/int.h"
#include "symphony_core_api.h"

namespace XBOX {
struct core;
}

namespace XBOX::SYMPHONY {

struct config {
    enum class dsp_mode : u8 {
        lle = 0,
        hle = 1,
    };
    enum class endpoint_mode : u8 {
        headphones = 0,
        speakers = 1,
    };
    enum class legacy_mode : u8 {
        none = 0,
        pro_logic_ii = 1,
    };

    dsp_mode dsp{dsp_mode::lle};
    endpoint_mode endpoint{endpoint_mode::headphones};
    legacy_mode legacy{legacy_mode::none};
    bool eeprom_surround_51{true};
    f32 hle_room_size{0.55f};
    f32 hle_damping{0.28f};
    f32 hle_wet_level{0.35f};
    f32 master_volume{1.0f};
};

struct aci_mix_ring {
    static constexpr u32 capacity = 16384;
    static constexpr u32 mask = capacity - 1;

    std::unique_ptr<f32[]> samples{};
    alignas(64) std::atomic<u32> write_pos{0};
    alignas(64) std::atomic<u32> read_pos{0};

    void ensure_allocated();
    void reset() noexcept;
    void push_stereo(f32 l, f32 r) noexcept;
    u32 pop_stereo(f32 *out, u32 frames) noexcept;
};

struct fe_write_cmd {
    u32 offset{0};
    u32 value{0};
    u8 width{0};
};

struct fe_write_ring {
    static constexpr u32 capacity = 8192;
    static constexpr u32 mask = capacity - 1;

    std::unique_ptr<fe_write_cmd[]> entries{};
    alignas(64) std::atomic<u32> write_pos{0};
    alignas(64) std::atomic<u32> read_pos{0};

    void ensure_allocated();
    void reset() noexcept;
    [[nodiscard]] bool has_space() const noexcept;
    [[nodiscard]] bool push(u32 offset, u8 width, u32 value) noexcept;
    [[nodiscard]] bool pop(fe_write_cmd &out) noexcept;
};

class adapter {
public:
    adapter() = default;
    ~adapter();

    adapter(const adapter &) = delete;
    adapter &operator=(const adapter &) = delete;

    void attach(XBOX::core *board);
    void reset();
    void apply_config(const config &cfg);
    [[nodiscard]] const config &current_config() const noexcept { return cfg_; }

    [[nodiscard]] bool read_fast(u32 offset, u8 width, u32 &value) const noexcept;
    [[nodiscard]] bool write_fast(u32 offset, u8 width, u32 value) noexcept;
    bool read(u32 offset, u8 width, u32 &value);
    bool write(u32 offset, u8 width, u32 value);

    [[nodiscard]] bool irq() const noexcept;
    [[nodiscard]] u64 next_deadline(u64 timing_hz) const noexcept;
    void advance(u64 now, u64 timing_hz);

    [[nodiscard]] bool should_suppress_aci_pcm() noexcept;
    void push_aci_pcm(f32 l, f32 r) noexcept;

private:
    void drain_fe_writes() noexcept;
    void emit_perf_summary() noexcept;
    void step_one_subframe();

    static bool host_ram_read(void *opaque, u32 phys_addr, void *dst, u32 len);
    static bool host_ram_write(void *opaque, u32 phys_addr, const void *src, u32 len);
    static void host_set_irq(void *opaque, bool level);

    XBOX::core *board_{nullptr};
    SymphonyHostBus bus_{};
    SymphonyCoreState *core_{nullptr};
    config cfg_{};
    aci_mix_ring aci_ring_{};
    fe_write_ring fe_write_ring_{};

    u64 sample_ticks_{0};
    u64 sample_remainder_{0};
    u32 sample_counter_{0};
    std::atomic<u32> fast_xgscnt_{0};
    std::atomic<u32> fast_ists_{0};
    bool irq_level_{false};
    bool logged_se_start_{false};
    bool logged_first_subframe_{false};

    std::atomic<u64> perf_fe_queued_{0};
    std::atomic<u64> perf_fe_full_{0};
    u64 perf_lock_writes_{0};
    u64 perf_subframes_{0};
    u64 perf_total_ns_{0};
    u64 perf_max_ns_{0};
    f32 perf_peak_raw_{0.0f};
};

} // namespace XBOX::SYMPHONY
