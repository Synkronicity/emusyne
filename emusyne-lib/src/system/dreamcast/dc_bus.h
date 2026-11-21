#pragma once

#include "helpers/sys_interface.h"
#include "helpers/simplebuf.h"
#include "helpers/elf_helpers.h"
#include "helpers/setbits.h"

#include "dc_debugger.h"
#include "maple/dc_maple.h"
#include "maple/dc_controller.h"
#include "maple/dc_keyboard.h"
#include "maple/dc_mouse.h"
#include "maple/dc_gun.h"
#include "dc_mem.h"
#include "holly/dc_holly.h"
#include "holly/dc_system_bus.h"
#include "helpers/better_irq_multiplexer.h"
#include "dc_gdrom.h"
#include "dc_g2.h"
#include "aica/dc_aica.h"
#include "component/cpu/sh4/sh4.h"

namespace DREAMCAST {


struct core : jsm_system {
    core();
    ~core() override;

    template<u8 sz, bool do_debug>
    u64 mainbus_read(u32 addr) {
        bool success = true;
        u32 full_addr = addr;
        addr &= 0x1FFF'FFFF;
        auto &t = mem.pages[do_debug][sz >> 1][getbits<20, 28>(addr)];
        u64 v = t.read(t.ptr, addr, &success);
        if constexpr(do_debug) {
            dbgloglog(DCD_BUS_READ, DBGLS_TRACE, "RD %08x(%d): %08llx", addr, sz, v);
        }

        if (!success) {
            printf("\nMISSED READ %08x(%d)\n", full_addr, sz);
            static int a = 0;
            if (a++ >= 10) {
                dbg_break("TOO MANY BAD READ", master_cycles);
            }
        }
        return v;
    }

    template<u8 sz, bool do_debug>
    void mainbus_write(u32 addr, u64 val) {
        bool success = true;
        u32 full_addr = addr;
        addr &= 0x1FFF'FFFF;
        auto &t = mem.pages[do_debug][sz >> 1][getbits<20, 28>(addr)];
        t.write(t.ptr, addr, val, &success);
        if (cpu.cached_mode && static_cast<u32>(addr - 0x0C00'0000) < 0x0200'0000)
            cpu.block_store.mark_dirty(addr & 0xFF'FFFF);
        if constexpr(do_debug) {
            dbgloglog(DCD_BUS_WRITE, DBGLS_TRACE, "WR %08x(%d): %08llx", addr, sz, val);
        }

        if (!success) {
            printf("\nMISSED WRITE %08x(%d):%08llx\n", full_addr, sz, val);
            static int a = 0;
            if (a++ >= 10) {
                dbg_break("TOO MANY BAD WRITE", master_cycles);
            }
        }
    }


    void watch_vram(bool pending);
    template<u8 sz> u64 debugger_read(u32 addr);

    void pause_cpu_for(u32 num);

    template<bool do_debug> void run_block(u64 num);
    i32 cycles_left{};
    i32 cpu_pause_cycles{};

    scheduler_t scheduler;
    SH4::core cpu;
    HOLLY::core holly;
    MAPLE::core maple;
    G2 g2;
    GDROM::DRIVE gdrom;
    AICA::core aica;
    simplebuf8 BIOS{};
    bool bios_ok{false}; // dc_boot.bin + dc_flash.bin both loaded. False -> refuse to run the guest (the
    struct {
        BUF exec{};
        bool has{};
        char filename[256]{};
        char path[256]{};
    } sideloaded{};

    MEM mem{};
    void *RAM{};

    u8 wince_tlb_mode{2};
    u8 ti_lazy_mode{2};
    bool disc_wince_approved{};
    char disc_product_id[16]{}; // IP.BIN product number, offset 0x40, 10 chars

    struct {
        u32 broadcast{0}; // 0 -> NTSC{}, 1 -> PAL{}, 2 -> PAL/M{}, 3 -> PAL/N{}, 4 -> default
        u32 language{1}; // 0 -> JP{}, 1 -> EN{}, 2 -> DE{}, 3 -> FR{}, 4 -> SP{}, 5 -> IT{}, 6 -> default
        u32 region{1}; // 0 -> JP{}, 1 -> USA{}, 2 -> EU{}, 3 -> default
    } settings{};

    struct {
        u64 frame_start_cycle{};
    } clock{};
    struct {
        simplebuf8 buf{};
        u32 state{}; // AMD/JEDEC write command FSM
    } flash{};
    u8 *flash_mem{};
    void write_flash(u32 addr, u8 val);
    void ensure_flash_bound();

    bool rtc_seeded{};
    u32 rtc_base{};
    void sync_rtc();
    rtc_datetime rtc_seed_datetime();
    void sync_aica_rtc();

    bool flash_fixed{};
    void fixup_flash();

    void set_audio_ring(audio_output_ring *ring) final;
    void audio_rings_ready() final;
    void setup_audio();

#if DC_SUBSYS_TIMING
    u64 dbg_run_cached{}, dbg_run_slow{};
    u64 dbg_t_sh4{};
#endif

    u64 master_cycles{};

    void new_frame(u64 clockc);
    void schedule_frame(u64 start_clock, bool is_first);

    void vblank(u64 clk, bool status);
    void hblank(u64 clk, bool status);

    u64 read_io_g1(u32 addr, u8 sz, bool *success);
    void write_io_g1(u32 addr, u8 sz, u64 val, bool *success);
    u64 read_io_g2(u32 addr, u8 sz, bool *success);
    void write_io_g2(u32 addr, u8 sz, u64 val, bool *success);

    bool described_inputs{};
    struct {
        physical_io_device chassis{};
        physical_io_device optical_drive{};
        physical_io_device program_loader{};
        physical_io_device display{};
        physical_io_device flash{};
        physical_io_device rtc{};
        physical_io_device audio{};
        physical_io_device vmu_audio{};
    } pios{};
    void do_sideload();

private:
    void setup_mmap();
    bool bring_up_hw_fastmem();
    void mmu_relayout_now();
#if DC_DUMPRAM || DC_HASHLOG || DC_HASHCHK
    void log_frame_ram();
#endif
#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS
    void frame_stats(u64 dbg_sh4_before, u64 dbg_arm_before);
#endif
    bool want_hostmem{true};
    bool want_sq_burst{true};
    bool want_premap{true};
    void mmap_range(u32 range_start, u32 range_end, u32 do_debug, u32 sz, void *ptr, MEM_READ_FUNC rf, MEM_WRITE_FUNC wf);
    void mmap_io_range(u32 range_start, u32 range_end, u32 do_debug, u32 sz, void *ptr, MEM_READ_FUNC rf, MEM_WRITE_FUNC wf);

    void CPU_state_after_boot_rom();
    void RAM_state_after_boot_rom();
    elf_symbol_list32 elf_symbols{};


public:
    u64 read_flash(u32 addr, u8 sz);
    DBG_START
        cvec_ptr<debugger_view> console_view{};
        DBG_LOG_VIEW_SIMPLE
        DBG_CPU_REG_START(sh4)
            *R[16],
            *PC, *PR, *GBR, *VBR,
            *SR, *SSR, *SPC,
            *MACH, *MACL, *FPUL, *FPSCR
        DBG_CPU_REG_END(sh4)
        DBG_IMAGE_VIEWS_START
            MDBG_IMAGE_VIEW(sysinfo)
            MDBG_IMAGE_VIEW(texture)
            MDBG_IMAGE_VIEW(render_debug)
        DBG_IMAGE_VIEWS_END
        DBG_COMMAND_LIST_VIEW(cmd_list)

        /*DBG_WAVEFORM2_START1
            DBG_WAVEFORM2_MAIN
            DBG_WAVEFORM2_BRANCH(channels, 24)
            DBG_WAVEFORM2_BRANCH(cd, 2)
            DBG_WAVEFORM2_BRANCH(reverb, 8)
        DBG_WAVEFORM2_END1*/
        DBG_MEMORY_VIEW

    DBG_END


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
    void option_changed(const char* key, i32 value) final;
    //void save_state(serialized_state &state) final;
    //void load_state(serialized_state &state, deserialize_ret &ret) final;
    bool get_current_rtc_epoch(i64 &epoch_out) final;
    bool set_current_rtc_epoch(i64 epoch) final;
    bool set_current_rtc_local(i64 local_seconds) final;
    void persistent_stores_bound() final { ensure_flash_bound(); fixup_flash(); }
    void setup_debugger_interface(debugger_interface &intf) final;
    void sideload(multi_file_set& mfs) final;

public:
    SYSTEM_BUS sb{this};
    struct {
        u32 SB_GDSTAR{};  // 0x005F7404
        u32 SB_GDLEN{};  // 0x005F7408
        u32 SB_GDDIR{};  // 0x005F740C
        u32 SB_GDEN{};  // 0x005F7414
        u32 SB_GDST{};  // 0x005F7418
        u32 SB_GDLEND{}; // 0x005F74F8: bytes transferred by the last GD-DMA
        u32 SB_G1RRC{};  // 0x005F7480
        u32 SB_G1RWC{};  // 0x005F7484
        u32 SB_G1FRC{};  // 0x005F7488
        u32 SB_G1FWC{};  // 0x005F748C
        u32 SB_G1CRC{};  // 0x005F7490
        u32 SB_G1CWC{};  // 0x005F7494
        u32 SB_G1GDRC{};  // 0x005F74A0
        u32 SB_G1GDWC{};  // 0x005F74A4
        u32 SB_G1CRDYC{};  // 0x005F74B4
        union {  // SB_GDAPRO
            struct {
                u32 bottom_address : 8;
                u32 top_address : 7;
            };
            u32 u{};
        } SB_GDAPRO;  // 0x005F74B8
    } g1{};
};

}
