#pragma once

#include <array>

#include "helpers/int.h"

namespace YMF262 {

struct core {
    static constexpr u32 CLOCK_HZ = 14'318'180;
    static constexpr u32 NATIVE_RATE = CLOCK_HZ / 288;
    static constexpr u32 HOST_RATE = 44'100;

    enum class env_state : u8 { attack, decay, sustain, release };
    struct op_t {
        u32 phase{};
        i32 attenuation{0x3FF};
        i16 output{};
        i16 prior[2]{};
        u8 am_vib_eg_ksr_mul{};
        u8 ksl_tl{0x3F};
        u8 ar_dr{};
        u8 sl_rr{};
        u8 waveform{};
        env_state state{env_state::release};
        bool keyed{};
    };
    struct channel_t {
        u16 f_number{};
        u8 block{};
        u8 feedback{};
        bool additive{};
        bool keyed{};
        bool left{true};
        bool right{true};
    };
    struct timer_t {
        u8 value{};
        bool enabled{};
        bool masked{};
    };

    core();
    void reset();
    [[nodiscard]] u8 read(u8 port) const;
    void write(u8 port, u8 value);
    void write_register(u8 bank, u8 reg, u8 value);
    void generate(f32 &left, f32 &right);
    [[nodiscard]] bool timer_enabled(u8 timer_number) const { return timer[timer_number & 1].enabled; }
    [[nodiscard]] u8 timer_reload(u8 timer_number) const { return timer[timer_number & 1].value; }
    void timer_overflow(u8 timer_number);

private:
    static i32 operator_index(u8 bank, u8 offset);
    static i32 waveform_attenuation(u8 waveform, u16 &phase);
    void update_channel(u8 bank, u8 number);
    void set_key(u8 bank, u8 number, bool key);
    void clock_envelope(op_t &op, const channel_t &ch);
    i16 run_operator(op_t &op, const channel_t &ch, i32 modulation);
    i32 run_2op(u8 channel_number);
    i32 run_4op(u8 channel_number);
    void run_rhythm(i32 &left, i32 &right);
    void generate_native(i32 &left, i32 &right);

    std::array<op_t, 36> op{};
    std::array<channel_t, 18> channel{};
    std::array<std::array<u8, 256>, 2> regs{};
    timer_t timer[2]{};
    u8 address[2]{};
    u8 status{};
    u8 four_op_enable{};
    u8 rhythm{};
    bool opl3_mode{};
    u32 envelope_counter{};
    u32 tremolo_counter{};
    u32 vibrato_counter{};
    u32 noise{1};
    u32 sample_fraction{};
    i32 native_left{};
    i32 native_right{};
    bool operators_active{};
};

} // namespace YMF262
