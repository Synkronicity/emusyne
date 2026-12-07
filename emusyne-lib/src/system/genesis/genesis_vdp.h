#pragma once

#include <vector>

#include "helpers/int.h"
#include "helpers/physical_io.h"

#include "genesis_bus.h"
#include "genesis_debugger.h"

namespace genesis {
struct core;

namespace VDP {

enum vertical_scroll_modes {
    VSM_fullscreen = 0,
    VSM_pixel16 = 1
};

enum horizontal_scroll_modes {
    HSM_fullscreen = 0,
    HSM_invalid = 1,
    HSM_pixel8 = 2,
    HSM_perpixel = 3
};

enum interlace_modes{
    IM_none = 0,
    IM_normal_res = 1,
    IM_double_res = 3
};

enum slot_kinds {
    slot_hscroll_data=1,
    slot_layer_a_mapping,
    slot_layer_a_pattern,
    slot_layer_b_mapping,
    slot_layer_b_pattern,
    slot_layer_b_pattern_first_trigger,
    slot_layer_b_pattern_trigger,
    slot_sprite_mapping,
    slot_sprite_pattern,
    slot_external_access,
    slot_refresh_cycle
};

enum FIFO_target {
    ft_VRAM,
    ft_VSRAM,
    ft_CRAM
};
struct sprite_pixel {
    u32 has_px{}, color{}, priority{};
};
struct slice;
struct core {
    explicit core(genesis::core *bus_in);// : scheduler(scheduler_in), bus(bus_in) {}

    u16 mainbus_read(u32 addr, u16 old, u16 mask, bool has_effect);;
    template<bool do_debug> void mainbus_write(u32 addr, u16 val, u16 mask);
    template<bool do_debug> void do_cycle();
    u8 z80_read(u32 addr, u8 old, bool has_effect);
    template<bool do_debug>void z80_write(u32 addr, u8 val);
    void reset();
    template<bool do_debug> void vblank(bool new_value);
    void schedule_first();
    void reschedule_from_state();
    void restore_display_state();
    void register_scheduler_callbacks(scheduler_t &s);
    static void new_frame(void* ptr, u64 key, u64 cur_clock, u32 jitter);
    static void schedule_scanline(void *ptr, u64 key, u64 clock, u32 jitter);
    template<bool do_debug> void new_scanline(u64 cur_clock);
    static void gen_z80_interrupt_off(void *ptr, u64 key, u64 clock, u32 jitter);
    template<bool do_debug> static void raise_vblank_irq(void *ptr, u64 key, u64 clock, u32 jitter);
    template<bool do_debug> void render_line_fast();
    template<bool do_debug> static void render_line_event(void *ptr, u64 key, u64 clock, u32 jitter);
private:
    [[nodiscard]] bool fifo_empty() const;
    [[nodiscard]] bool fifo_overfull() const;
    [[nodiscard]] bool fifo_full() const;
    void fifo_push(u32 target, u32 address, u16 val);
    template<bool do_debug> void fifo_run_slot();
    template<bool do_debug> void fifo_force_drain_one();
    template<bool do_debug> void commit_data_write(u32 target, u32 address, u16 val);
    void recalc_window();
    template<bool do_debug> void write_vdp_reg(u16 rn, u16 val);
    void print_scroll_info();
    void smooth_interlace_fields();
    template<bool do_debug> void dma_run_if_ready();
    template<bool do_debug> void write_data_port(u16 val, bool is_cpu);
    void render_sprites();
    void get_line_hscroll(u32 line_num, u32 *planes);
    void get_vscrolls(int column, u32 *planes);
    [[nodiscard]] u16 VRAM_read(u32 addr) const {
        return VRAM[addr & 0x7FFF];
    }
    void set_m68k_dtack();
    template<bool do_debug>
    void VRAM_write(u16 addr, u16 val)
    {
        if constexpr(do_debug) {
            DBG_EVENT(DBG_GEN_EVENT_WRITE_VRAM);
        }
        VRAM[addr & 0x7FFF] = val;
    }

    [[nodiscard]] u16 VRAM_read_byte(u16 addr) const;
    template<bool do_debug> void VRAM_write_byte(u16 addr, u16 val);
    [[nodiscard]] u16 VSRAM_read(u16 addr) const;
    template<bool do_debug> void VSRAM_write(u16 addr, u16 val);
    template<bool do_debug> void VSRAM_write_byte(u16 addr, u16 val);
    [[nodiscard]] u16 CRAM_read(u16 addr) const;
    template<bool do_debug> void CRAM_write(u16 addr, u16 val);
    template<bool do_debug> void CRAM_write_byte(u16 addr, u16 val);
    [[nodiscard]] u16 read_counter() const;
    [[nodiscard]] u32 fast_infer_slot() const;
    [[nodiscard]] bool fast_infer_hblank() const;
    void init_slot_tables();
    void update_vcounter_jump();
    template<bool do_debug> static void handle_iack(void* ptr);
    void set_clock_divisor() const;
    void latch_hcounter();
    template<bool do_debug> void do_vcounter();
    void hblank(u32 new_value);
    void set_sc_array();
    void dma_source_inc();
    template<bool do_debug> void dma_load();
    template<bool do_debug> void dma_fill();
    template<bool do_debug> void dma_copy();
    template<bool do_debug> void write_control_port(u16 val, u16 mask);
    static void schedule_frame(void *ptr, u64 key, u64 clock, u32 jitter);
    u16 read_control_port(u16 old, bool has_effect);
    u16 read_data_port(u16 old, u16 mask);
    void render_to_ringbuffer(u32 plane, slice *slice, u32 pattern_pos, u32 pattern_max);
    [[nodiscard]] u32 window_transitions_off() const;
    [[nodiscard]] u32 window_transitions_on() const;
    [[nodiscard]] bool in_window() const;
    void fetch_slice(u32 nt_base_addr, u32 col, u32 vscroll, slice *slice, u32 plane_num);
    u32 fetch_sprites(struct spr_out *sprites, u32 vcount, u32 field, u32 sprites_max_on_line);
    template<bool do_debug> void output_16();
    template<bool do_debug> void render_left_column();
    template<bool do_debug> void render_16_more();

public:
    [[nodiscard]] bool hblank_now() const; // the HBLANK status bit, also the 32X's HBLK
    sprite_pixel sprite_line_buf[320];
    u16 *cur_output{};
    bool interlace_smooth{}; // display option: no combing where the two double-res fields differ
    std::vector<u16> field_history[2]; // last field of each parity, as rendered
    cvec_ptr<physical_io_device> display_ptr{};
    JSM_DISPLAY *display{};
    u32 cur_pixel{};

    struct {
        u32 bus_locked{};
        u32 interlace_field{};
        bool vblank{};
        bool h40{};
        u32 fast_h40{};

        u32 x_scan_stride{};

        i32 z80_irq_clocks{};

        u32 plane_a_table_addr{}, plane_b_table_addr{}, window_table_addr{};
        u32 sprite_table_addr{};

        u32 bg_color{};

        u32 blank_left_8_pixels{};
        u32 counter_latch{};
        u16 counter_latch_value{};
        u32 enable_overlay{}, enable_display{};
        u32 vram_mode{};
        u32 cell30{}; // 30 cell mode (PAL)
        u32 mode5{};
        vertical_scroll_modes vscroll_mode{}; // 1 = 16-pixel columns{}, 0 = one word for whole screen
        horizontal_scroll_modes hscroll_mode{};
        interlace_modes interlace_mode{};
        u32 enable_shadow_highlight{};

        u32 hscroll_addr{};

        u32 foreground_width{}, foreground_height{};
        u32 foreground_width_mask{}, foreground_height_mask{};
        u32 foreground_width_mask_pixels{}, foreground_height_mask_pixels{};

        u32 enable_th_interrupts{};

        u32 window_h_pos{};
        u32 window_v_pos{};
        u32 window_RIGHT{};
        u32 window_DOWN{};
    } io{};

    struct {
        struct {
            u8 counter{};
            u32 enable{};
            u32 pending{};
            u8 reload{};
        } hblank{};

        struct {
            u32 enable{};
            u32 pending{};
        } vblank{};
        u32 delay{};
    } irq{};

    struct {
        u32 address{}; // in words
        u32 latch{};
        u32 ready{};
        u32 pending{};
        u32 increment{};
        u32 target{};
    } command{};

    struct {
        u16 len{};
        u32 source_address{};
        u32 active{}, enable{};
        u32 locked{};
        u32 fill_pending{}, fill_value{};
        u32 mode{};
    } dma{};

    u32 sprite_collision{}, sprite_overflow{};
    u32 cycle{};

    // there's...h32{}, h40{}, vblank/off
    slot_kinds slot_array[4][212]{};

    u32 sc_slot{};
    u32 sc_array{}, sc_skip{};

    u16 CRAM[64]{}; // 64 colors total on screen + background
    u16 VSRAM[40]{}; // one entry for each of up to 40 tiles
    u16 VRAM[32768]{}; // 64K VRAM

    struct genesis_vdp_fifo {
        struct genesis_vdp_fifo_slot {
            u32 target{};
            u32 accesses{};
            u32 addr{};
            u16 val{};
        } slots[5]{};
        u32 len{};
        u32 head{};

        struct genesis_vdp_prefetch {
            u32 UDS{}, LDS{};
            u32 addr{};
            u16 val{};
        } prefetch{};
    } fifo{};

    struct {
        u32 screen_x{};
        u32 screen_y{};
        u32 sprite_mappings{};
        u32 sprite_patterns{};
        u32 dot_overflow{};
    } line{};

    char term_out[16384]{}; // YES This is memory unsafe.
    char *term_out_ptr{};

    struct {
        u32 hscroll[3]{}; // HSCROLL for planes A and B{}, de-negativized. and for window...
        u32 vscroll_latch[2]{}; // per-line vscroll latch
        u32 fine_x[2]{};
        int column{};
    } fetcher{};

    struct {
        struct genesis_vdp_pixel_buf {
            u32 has{};
            u32 color{};
            u32 priority{};
            u32 bg_table_x{}, bg_table_y{}; // absolute X & Y output{}, as seen in the background table
        } buf[32]{};
        u32 head{};
        u32 tail{};
        i32 num{};
    } ringbuf[2]{};

    struct {
        struct genesis_vdp_debug_row {
            u32 h40{};
            u32 hscroll[2]{};
            u32 vscroll[2][21]{};
            u32 hscroll_mode{}, vscroll_mode{};
            u32 video_mode{};
            u32 pixel_timing[320]{};
        } output_rows[240]{};

        u32 px_displayed[2][3][32768]{};
    } debug{};

    struct {
        u32 h40{};
    } latch{};

    struct {
        u32 left_col{}, right_col{};
        u32 top_row{}, bottom_row{};
        u32 nt_base{};
    } window{};

    bool z80_writer{};
    genesis::core *bus;
    DBG_EVENT_VIEW_ONLY;
};

extern template void core::do_cycle<true>();
extern template void core::do_cycle<false>();

}
}
