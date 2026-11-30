#pragma once

#include <vector>
#include "helpers/physical_io.h"
#include "helpers/better_irq_multiplexer.h"
#include "helpers/debugger/debuggerdefs.h"
#include "helpers/sys_interface.h"

#include "component/cpu/r3000/r3000.h"

#include "helpers/scheduler.h"
#include "helpers/debugger/debugger.h"

#include "ps1_clock.h"
#include "gpu/ps1_gpu.h"
#include "ps1_spu.h"
#include "ps1_dma.h"
#include "peripheral/ps1_sio.h"
#include "peripheral/ps1_digital_pad.h"
#include "peripheral/ps1_memcard.h"
#include "ps1_timers.h"
#include "cdrom/ps1_cdrom.h"
#include "ps1_mdec.h"
#include "ps1_mem.h"

namespace PS1 {

static constexpr char IRQnames[11][50] = { "VBlank", "GPU", "CDROM", "DMA", "TMR0", "TMR1", "TMR2", "SIO0", "SIO1", "SPU", "LightPen" };
enum IRQ {
    IRQ_VBlank = 0,
    IRQ_GPU = 1,
    IRQ_CDROM = 2,
    IRQ_DMA = 3,
    IRQ_TMR0 = 4,
    IRQ_TMR1 = 5,
    IRQ_TMR2 = 6,
    IRQ_SIO0 = 7,
    IRQ_SIO1 = 8,
    IRQ_SPU = 9,
    IRQ_PIOLightpen = 10
};

enum DMA_ports {
    DP_MDEC_in,
    DP_MDEC_out,
    DP_GPU,
    DP_cdrom,
    DP_SPU,
    DP_PIO,
    DP_OTC
};

enum scheduler_callback_ids : u32 {
    PSCB_sample_audio = 1,
    PSCB_debug_audio_max,
    PSCB_debug_audio_med,
    PSCB_debug_audio_min,
    PSCB_vblank,
    PSCB_hblank,
    PSCB_frame,
    PSCB_timer_irq_down,
    PSCB_timer_overflow_0,
    PSCB_timer_overflow_1,
    PSCB_timer_overflow_2,
    PSCB_dma_dreq_0 = 16,
    PSCB_dma_chop_0 = 24,
    PSCB_dma_done_0 = 32,
    PSCB_mdec_copy_out = 40,
    PSCB_spu_fifo_transfer,
    PSCB_cdrom_read,
    PSCB_cdrom_command_start,
    PSCB_cdrom_command_end,
    PSCB_cdrom_command_step_3,
    PSCB_sio_exchange_byte,
};

enum scheduler_cancellation_ids : u32 {
    PSCP_timer_0 = 1,
    PSCP_dma_dreq_0 = 4,
    PSCP_dma_chop_0 = 11,
    PSCP_dma_done_0 = 18,
    PSCP_mdec = 25,
    PSCP_spu_fifo,
    PSCP_cdrom_read,
    PSCP_cdrom_command,
    PSCP_sio,
    PSCP_cdrom_pending,
};

struct core : jsm_system {
    core(bool is_ntsc = true);
    void option_changed(const char *key, i32 value) override;
    template<bool do_debug = false> u32 mainbus_read(u32 addr, u8 sz);
    template<bool do_debug = false> void mainbus_write(u32 addr, u8 sz, u32 val);
    u32 mainbus_peek32(u32 addr) const;
    u64 calculate_timer1_hblank(u32 diff);
    void setup_dotclock();
    void kernel_call_hook();
    void dotclock_change();
    void set_irq(IRQ from, u32 level) { (this->*set_irq_handler)(from, level); }
    template<bool do_debug> void set_irq_as(IRQ from, u32 level);
    void (core::*set_irq_handler)(IRQ from, u32 level){&core::set_irq_as<false>};
    void select_debug_handlers(bool do_debug);
    void schedule_frame(u64 start_clock, u32 is_first);
    void amidog_print_console();
    void BIOS_patch_reset();
    void BIOS_patch(u32 addr, u32 val);
    void setup_IRQs();
    void present_screen();
    void present_384();
    void present_other();
    void skip_BIOS();
    void sideload_EXE(BUF *w);
    void setup_audio();
    void setup_cdrom();
    void sample_audio();
    void prepare_output_frame();
    [[nodiscard]] u64 clock_current() const;

    IRQ_multiplexer_b IRQ_multiplexer;
    CLOCK clock;
    scheduler_t scheduler;
    u64 scheduler_device_id{1};
    R3000::core cpu;
    SIO::SIO0 sio0;
    SIO::SIO1 sio1;
    TIMER timers[3]{};
    CDROM::core cdrom;
    MDEC mdec;

    bool already_scheduled{};
    i64 cycles_left{};

    BUF sideloaded{};

    GPU::core gpu;
    SPU::core spu;

    static constexpr u32 GPU_CAP_RING = 16;
    struct GPU_FRAME_CAPTURE {
        std::vector<u8> baseline;
        std::vector<u32> words;
        u32 seq{};
        bool flip_aligned{};
        bool valid{};
    };
    struct {
        bool enabled{};
        bool have_baseline{};
        std::vector<u8> baseline;
        std::vector<u32> inflight;
        u32 last_disp_x{0xFFFFFFFF}, last_disp_y{0xFFFFFFFF};
        u32 vblanks_since{};
        u32 seq_ctr{};
        GPU_FRAME_CAPTURE ring[GPU_CAP_RING];
        u32 ring_head{}, ring_count{};
        i32 inspect_sel{-1};
        i32 sel_cmd{-1};
        GPU::core *inspect{};
        u32 *draw_tag{};
        std::vector<GPU::GP0_CMD_REC> rec;
        std::vector<u8> disabled;
        u64 cl_gen{};
        i32 cl_sel{-2};
    } gpu_cap;

    void gpu_capture_set(bool on);
    void gpu_capture_on_new_frame();
    void gpu_capture_on_flip(u32 disp_x, u32 disp_y);
    void gpu_capture_finalize(bool flip_aligned);
    bool gpu_replay_capture(GPU_FRAME_CAPTURE &cap, bool build_rec);
    bool gpu_replay_inspect();
    GPU_FRAME_CAPTURE *gpu_cap_selected();

    u32 vblank_display_start{};
    void break_on_flip();

    struct {
        bool described_inputs{};
        i64 cycles_left{};
    } jsm{};
    MEM mem{};
    DMA dma;

    u64 dotclock();
    u64 time_til_next_hblank(u64 clk);

    struct {
        bool cached_isolated{};
        u32 spu_delay{};
    } io{};

    struct controller_port_state {
        core *owner{};
        u32 index{};
        SIO::digital_gamepad *attached{};
    } controller_ports[2]{};

    struct memory_card_port_state {
        core *owner{};
        u32 index{};
        SIO::memcard *attached{};
    } memory_card_ports[2]{};
    struct {
        physical_io_device chassis{};
        physical_io_device optical_drive{};
        physical_io_device program_loader{};
        physical_io_device display{};
        physical_io_device audio{};
    } pios{};

    struct {
        double master_cycles_per_audio_sample{},  master_cycles_per_min_sample{}, master_cycles_per_max_sample{}, master_cycles_per_med_sample{};
        double next_sample_cycle_max{}, next_sample_cycle_min{}, next_sample_cycle{}, next_sample_cycle_med{};
        audio_output_ring *output_ring{};
        bool nosolo{};
        u64 cycles{};
        double cycles_per_frame{};
    } audio{};


    void setup_mmap();
    void mmap_range(u32 range_start, u32 range_end, u32 do_debug, u32 sz, void *ptr, MEM_READ_FUNC rf, MEM_WRITE_FUNC wf);
    void mmap_io_range(u32 range_start, u32 range_end, u32 do_debug, u32 sz, void *ptr, MEM_READ_FUNC rf, MEM_WRITE_FUNC wf);

    DBG_START
        cvec_ptr<debugger_view> console_view{};
        DBG_LOG_VIEW_SIMPLE
        DBG_IMAGE_VIEWS_START
            MDBG_IMAGE_VIEW(sysinfo)
            MDBG_IMAGE_VIEW(vram)
            MDBG_IMAGE_VIEW(render_inspect)
            MDBG_IMAGE_VIEW(texture)
        DBG_IMAGE_VIEWS_END
        DBG_COMMAND_LIST_VIEW(cmd_list)

        DBG_WAVEFORM2_START1
            DBG_WAVEFORM2_MAIN
            DBG_WAVEFORM2_BRANCH(channels, 24)
            DBG_WAVEFORM2_BRANCH(cd, 2)
            DBG_WAVEFORM2_BRANCH(reverb, 8)
        DBG_WAVEFORM2_END1
        DBG_MEMORY_VIEW
    DBG_END

public:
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
    bool populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) final;
    void save_state(serialized_state &state) final;
    void load_state(serialized_state &state, deserialize_ret &ret) final;
    void register_scheduler_callbacks();
    bool have_sched_section{};
    void set_audio_ring(audio_output_ring *ring) final;
    void setup_debugger_interface(debugger_interface &intf) final;
    void sideload(multi_file_set& mfs) final;
};

inline scheduler_event_identity scheduler_identity(core &machine, u32 callback_id) {
    return {
        .device_id = &machine.scheduler_device_id,
        .callback_id = callback_id,
    };
}
}
