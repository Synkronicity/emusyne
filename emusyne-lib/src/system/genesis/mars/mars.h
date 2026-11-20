#pragma once
#include "helpers/int.h"
#include "helpers/scheduler.h"
#include "component/mcu/sh7604/sh7604.h"

#include "m32x_vdp.h"
#include "m32x_pwm.h"

struct audio_output_ring;
struct serialized_state;

namespace genesis {

struct core;

static constexpr u32 PWM_AUDIO_RATE = 44100;

struct MARS {
    explicit MARS(core *gen_in);

    core *gen{};

    SH7604::core msh2;
    SH7604::core ssh2;

    u8 bios_68k[0x100]{};
    u8 bios_m[0x800]{};
    u8 bios_s[0x400]{};
    u8 sdram[0x40000]{};
    u8 fb[2][0x20000]{};

    bool have_bios{};
    u32 vector_l4{};

    struct {
        bool fm{};
        bool ren{};
        bool adapter_reset{};
        bool aden{};
        bool hen{};
        bool cart_absent{};
        bool segatv_dram{};
        u16 bank{};

        u8 hcount{};

        struct {
            bool en_v{}, en_h{}, en_cmd{}, en_pwm{};
            bool pend_vres{}, pend_v{}, pend_h{}, pend_cmd{}, pend_pwm{};
        } sh[2]{};

        u16 comm[8]{};

        bool dreq_rv{};
        bool dreq_dma{};
        bool dreq_68s{};
        u32 dreq_src{};
        u32 dreq_dst{};
        u16 dreq_len{};

        u16 fifo[8]{};
        u32 fifo_count{}, fifo_rd{}, fifo_wr{};
    } sys{};

    M32X_VDP vdp{};
    M32X_PWM pwm{};

    audio_output_ring *pwm_ring{};
    f32 pwm_held_l{}, pwm_held_r{};

    void reset();
    void serialize(serialized_state &state);
    void deserialize(serialized_state &state);
    void reschedule_from_state();
    void register_scheduler_callbacks();

    void load_bios(const u8 *g, size_t gn, const u8 *m, size_t mn, const u8 *s, size_t sn);

    void attach(scheduler_t *md_scheduler);

    void set_interleave(i32 sh2_cycles);

    void set_boot_interleave(i32 sh2_cycles, i32 frames);

    void refresh_interleave();

    template<u8 sz, bool do_debug>
    [[nodiscard]] u64 sh2_read(u32 phys, bool master, bool *success);
    template<u8 sz, bool do_debug>
    void sh2_write(u32 phys, u64 val, bool master, bool *success);

    [[nodiscard]] bool m68k_claims(u32 addr) const;
    [[nodiscard]] u16 m68k_read(u32 addr, u16 old, u16 mask, bool has_effect);
    void m68k_write(u32 addr, u16 val, u16 mask);

    void raise_vres(u32 idx);
    void raise_v(u32 idx);
    void raise_h(u32 idx);
    void raise_cmd(u32 idx);
    void raise_pwm(u32 idx);

    void vdp_composite_line(u16 *md_line, u32 line, bool h40);
    void vdp_active_line(u32 line);
    void vdp_vblank_line();
    void vdp_enter_vblank();

    u64 fb_fill_done{};
    [[nodiscard]] bool fen_ext_busy(u64 now_u) const;

    // Shared external bus: the two SH2s arbitrate one bus to SDRAM/ROM/FB.
    u64 bus_until{};
    u64 wr_end[2]{};
    // FB writes post through the adapter's write FIFO, ~4 deep. The writer stalls only when
    // the FIFO is full, on the OLDEST entry's drain.
    u64 fb_q[2][4]{};
    u32 fb_q_pos[2]{};
    u64 fb_drain_end[2]{};
    u32 bus_last_owner{2};
    u64 bus_touch[2]{};
    // Ownership changes pay a flat, address-independent HANDOFF plus the target device's setup:
    // ROM/FB/comm sit behind more glue than SDRAM.
    u32 bus_contend(u32 idx, u64 now, u32 occ, bool is_write, u32 dev_setup = 0);
    u32 fb_post(u32 idx, u64 now, u32 occ, u32 dev_setup);

    u32 block_sh2{33};
    u32 block_period_mclk{77};

    u32 steady_block_sh2{33};
    u32 boot_interleave{0};
    u32 boot_interleave_frames{0};
    u32 frames_since_reset{0};

    u64 sh2_next_fire{}, pwm_next_fire{};

private:
    struct sh2_port { MARS *mars; bool master; };
    sh2_port port_m{};
    sh2_port port_s{};

    template<u8 sz, bool do_debug>
    static u64 sh2_rd_thunk(void *p, u32 a, bool *ok);
    template<u8 sz, bool do_debug>
    static void sh2_wr_thunk(void *p, u32 a, u64 v, bool *ok);
    static u32 sh2_access_cost(void *p, u32 phys, u8 kind, u8 sz);
    static void fill_memaccess(SH7604::memaccess_t &m, sh2_port *port);

    void wire_sh2_bus();
    void do_autofill(u64 now_u);

    void apply_per_game_defaults();

    void fifo_push(u16 v);
    [[nodiscard]] u16 fifo_pop();
    void assert_dreq0();

    u32 hint_counter{};
    u32 pwm_tm_div{};

    u64 pwm_next_period{};
    u64 pwm_audio_period_mclk{};

    static void run_sh2s(void *ptr, u64 key, u64 clock, u32 jitter);
    static void pwm_sample(void *ptr, u64 key, u64 clock, u32 jitter);

    void recompute_irl(u32 idx);

    [[nodiscard]] u16 sys_word_read_sh2(u32 off, u32 idx);
    void sys_word_write_sh2(u32 off, u16 val, u32 idx);
    [[nodiscard]] u16 sys_word_read_md(u32 off);
    void sys_word_write_md(u32 off, u16 val);
    [[nodiscard]] u16 sys_word_read_shared(u32 off, u16 old, u64 t);
    void sys_word_write_shared(u32 off, u16 val, u16 mask, u64 t);

    struct comm_hist_t {
        struct { u64 t; u16 v; } e[8];
        u32 n;
        u16 base;
    };
    comm_hist_t comm_hist[8]{};
    [[nodiscard]] u64 sh2_time_u(u32 idx) const;
    [[nodiscard]] u16 comm_read(u32 port, u64 t) const;
    void comm_write(u32 port, u64 t, u16 val, u16 mask);

    [[nodiscard]] u64 sys_read_sh2(u32 off, u8 sz, u32 idx, bool *ok);
    void sys_write_sh2(u32 off, u8 sz, u64 val, u32 idx, bool *ok);
};

}
