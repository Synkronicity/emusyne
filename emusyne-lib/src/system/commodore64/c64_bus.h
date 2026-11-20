#pragma once

#include "helpers/int.h"
#include "helpers/debug.h"
#include "helpers/physical_io.h"
#include "helpers/cvec.h"
#include "helpers/sys_interface.h"

#include "component/cpu/m6502/m6502.h"
#include "component/cpu/m6502/m6502_opcodes.h"
#include "component/cpu/m6502/m6502_disassembler.h"
#include "component/audio/m6581/m6581.h"
#include "component/misc/m6526/m6526.h"

#include "c64_keyboard.h"
#include "c64_joypad.h"
#include "c64_clock.h"
#include "c64_mem.h"
#include "vic2.h"


namespace C64 {

struct core : jsm_system {
    explicit core(jsm::regions in_region);
    //clock clock{};
    MEM mem;
    M6581::core sid;
    VIC2::core vic2;
    M6502::core cpu{M6502::decoded_opcodes};
    u64 scheduler_clock{};
    scheduler_t scheduler{&scheduler_clock};
    u8 phase_irq{};
    M6526::chip cia1{}, cia2{};
    KEYBOARD keyboard;
    JOYPORT joy1, joy2; // Port 1 - CIA1 PRB bits 0-4, Port 2 - CIA1 PRA bits 0-4

    struct {
        physical_io_device chassis{};
        physical_io_device program_loader{};
        physical_io_device display{};
        physical_io_device audio{};
        physical_io_device light_pen{};
    } pios{};
    bool light_pen_enabled{};
    struct {
        bool low{}, triggered{};
        bool pending{};
    } light_pen{};
    void update_light_pen_line();
    void latch_light_pen(u16 x, u16 y);
    void light_pen_new_frame();
    void sample_light_pen_pixel();
    static void light_pen_edge(void *ptr, u64 key, u64 clock, u32 jitter);

    void update_IRQ(u32 device_num, u8 level);
    void update_NMI(u32 device_num, u8 level);

    void run_block();
    template<bool do_debug> void run_phase();
    template<bool do_debug> static void scheduled_run(void *ptr, u64 ticks, u64 clock, u32 jitter);
    static void scanline_boundary(void *ptr, u64 key, u64 clock, u32 jitter);
    static void tod_tick(void *ptr, u64 key, u64 clock, u32 jitter);
    void schedule_tod(u64 clock);
    u32 tod_fraction{};
    template<bool do_debug> void run_cpu(u8 sampled_irq);

    u32 IRQ_F{};
    u32 NMI_F{};

    struct {
        BUF buf{};
        u16 addr{};
        bool present;
    } sideload_data{};

    u8 open_bus{};
    jsm::systems kind{};
    jsm::regions region{};
    jsm::display_standards display_standard{jsm::display_standards::NTSC};
    u64 master_clock{};

    u8 read_io1(u8 addr, u8 old, bool has_effect);
    u8 read_io2(u8 addr, u8 old, bool has_effect);

    void write_io1(u8 addr, u8 val);
    void write_io2(u8 addr, u8 val);
    void write_testbench(u8 val);
    void schedule_first();
    i32 reset_PC_to{-1};
    void complete_sideload();

    struct {
        bool result_written{};
        u8 result{};
    } testbench{};

private:

    void load_prg(multi_file_set &mfs);
public:

    // Debug/glue code
    DBG_START
        DBG_CPU_REG_START1 *A, *X, *Y, *P, *S, *PC DBG_CPU_REG_END1
        DBG_MEMORY_VIEW

        DBG_LOG_VIEW_SIMPLE

        DBG_IMAGE_VIEWS_START
            MDBG_IMAGE_VIEW(sysinfo)
        DBG_IMAGE_VIEWS_END

        DBG_WAVEFORM_START1
            DBG_WAVEFORM_CHANS(3)
            DBG_WAVEFORM_MAIN
        DBG_WAVEFORM_END1

    DBG_EVENT_VIEW
    DBG_END

    struct {
        double master_cycles_per_audio_sample{},  master_cycles_per_max_sample{}, master_cycles_per_min_sample{};
        double next_sample_cycle_max{}, next_sample_cycle_min{}, next_sample_cycle{};
        audio_output_ring *output_ring{};
        u64 cycles{};
    } audio{};

    struct {
        bool described_inputs{false};
    } jsm{};

    void setup_crt(JSM_DISPLAY &d);
    void setup_audio();
    void setup_keyboard();
    void play() final;
    void pause() final;
    void stop() final;
    void get_framevars(framevars& out) final;
    void reset() final;
    void killall();
    u32 finish_frame() final;
    u32 finish_scanline() final;
    u32 step_master(u32 howmany) final;
    void load_BIOS(multi_file_set& mfs) final;
    void enable_tracing();
    void disable_tracing();
    void describe_io() final;
    bool populate_hardware_session(emulation_session &session, u64 root_id, session_error &error) final;
    void save_state(serialized_state &state) final;
    void load_state(serialized_state &state, deserialize_ret &ret) final;
    void set_audio_ring(audio_output_ring *ring) final;
    void setup_debugger_interface(debugger_interface &intf) final;
    bool prepare_testbench() final;
    bool get_testbench_result(u8 &result) const final;
    void sideload(multi_file_set& mfs) final;
    void runtime_sideload(multi_file_set& mfs) final;
};

}
