#pragma once

#include <vector>

#include "helpers/int.h"
#include "helpers/hardware_catalog.h"
#include "helpers/sys_interface.h"
#include "helpers/physical_io.h"
#include "helpers/debugger/debugger.h"
#include "helpers/scheduler.h"

#include "component/misc/via6522/via6522.h"
#include "component/misc/apple_adb/apple_adb.h"
#include "component/misc/z8530/z8530.h"
#include "component/cpu/m680x0-fast/m680x0.h"
#include "component/scsi/ncr53c96.h"
#include "component/misc/apple_iwm/apple_iwm.h"
#include "component/floppy/mac_floppy.h"

#include "system/mac/quadra/quadra.h"

namespace macquadra {
attachment_port_binding bind_adb_port(void *device, catalog_id port_id);

struct core : jsm_system {
    explicit core(const system_config &config);
    ~core() override = default;

    u32 finish_frame() override;
    u32 finish_scanline() override;
    u32 step_master(u32 howmany) override;
    void power_on() override;
    void reset() override;
    void load_BIOS(multi_file_set &mfs) override;
    void describe_io() override;
    void get_framevars(framevars &out) override;
    void option_changed(const char *key, i32 value) override;

    i64 cpu_divider{5};
    i64 block_cycles{128};

    u16 bus_read16(u32 addr, u8 fc, bool has_effect, u8 uds = 1, u8 lds = 1);
    void bus_write16(u32 addr, u16 val, u8 uds = 1, u8 lds = 1);
    u16 io_read16(u32 offset, bool has_effect, u8 uds = 1, u8 lds = 1);
    void io_write16(u32 offset, u16 val, u8 uds = 1, u8 lds = 1);

    M68x::core<M68K_M68040> cpu{false};

    std::vector<u8> RAM;
    u32 ram_limit{}; // the machine's actual RAM; past it is open bus
    void ram_resize_mb(u32 mb);
    std::vector<u8> ROM;
    std::vector<u8> VRAM;

    // ROM overlay: at reset the ROM answers reads at 0 (the CPU fetches its initial
    // SP/PC vectors from it); the first access inside the real ROM window switches RAM in.
    bool overlay{true};

    VIA6522::chip via1{};
    VIA6522::chip via2{};

    // DAFB: the Swatch, the video timing generator at +0x100: the OS spins on its
    // interrupt status during boot. +0x04 enables sources (bit0 VBL, bit2 cursor scanline);
    // +0x08 reads the status, same bit assignment; +0x0c/+0x14 clear the cursor/VBL flags;
    // +0x18 picks the cursor's scanline. The ROM programs the video timing into the
    // horizontal/vertical param registers, +0x24..+0x48 and +0x4c..+0x64: vtotal is VFPEQ in
    // half-lines, htotal is HPIX in pixel clocks.
    struct {
        u32 regs[0x100]{}; // 0xF9800000-0xF98003FF
        u32 swatch_mode{}, int_enable{}, int_status{};
        u32 cursor_line{}, anim_line{};
        u32 hparams[10]{}; // HSERR..HPIX, +0x24 stepping by 4
        u32 vparams[7]{}; // VHLINE..VFPEQ, +0x4c stepping by 4
        u32 scanline{};
        // Defaults are the ROM's 640x480 1bpp boot mode.
        u32 fb_base{0}, fb_width{640}, fb_height{480}, fb_depth{1}, fb_stride{80};
        u32 clut[256]{};
        u32 clut_addr{}; // RAMDAC address latch; write-index auto-increments
        u8 clut_rgb[3]{}; // partial R,G,B being clocked into one CLUT entry
        u8 clut_stage{};
    } dafb{};
    u32 dafb_swatch_read(u32 reg, bool has_effect);
    void dafb_swatch_write(u32 reg, u32 val);
    void dafb_reg_write(u32 byter, u32 val); // DAFB base/stride (0x00-0x1F) + AC842 RAMDAC (0x200+)
    void dafb_line_tick();
    void dafb_recalc_irq();
    void dafb_scanout();

    struct {
        physical_io_device chassis{};
        physical_io_device hard_disk{};
        physical_io_device optical_drive{};
        physical_io_device floppy{};
        physical_io_device display{};
        physical_io_device audio{};
        physical_io_device pram{};
    } pios{};
    JSM_DISPLAY *crt{};
    cvec_ptr<physical_io_device> display_ptr{}, chassis_ptr{};
    cvec_ptr<physical_io_device> hd_drive_ptr{}, cd_drive_ptr{}; // SCSI HD (ID0) + CD-ROM (ID3)
    cvec_ptr<physical_io_device> floppy_drive_ptr{};
    physical_io_device *audio_device{};
    bool initialize_chassis(physical_io_device &pio);
    bool initialize_hard_disk(physical_io_device &pio);
    bool initialize_optical_drive(physical_io_device &pio);
    bool initialize_floppy_drive(physical_io_device &pio);
    bool initialize_display(physical_io_device &pio);
    bool initialize_audio(physical_io_device &pio);
    bool initialize_pram(physical_io_device &pio);

    // NuBus slot interrupts, ACTIVE LOW: a clear bit means that slot is asserting. The
    // OS reads the state through VIA2 port A (0x80 | state) to find which slot needs
    // service, and VIA2's CA1 carries the wire-OR of them all. DAFB is slot $F, so on-board
    // video shares this path with real cards rather than owning an IPL of its own.
    u8 nubus_irq_state{0xFF};
    void nubus_slot_interrupt(u8 slot, bool asserted);

    // EASC, "Batman", 343S1036. Its two byte FIFOs feed independent left/right channels;
    // the IRQ line goes to VIA2 CB1 inverted.
    struct {
        u16 cap_a{}, cap_b{};
        u8 status{0x0F};
        u8 fifo_a[0x400]{}, fifo_b[0x400]{};
        u16 rd_a{}, wr_a{}, rd_b{}, wr_b{};
        f32 last_left{}, last_right{};
        u32 src_accum_a{}, src_accum_b{};
        u32 src_step_a{1}, src_step_b{1};
        u8 fifo_control_a{}, fifo_control_b{};
        u8 irq_enable_a{1}, irq_enable_b{1};
        i16 xa_s0[2]{}, xa_s1[2]{};
        u8 xa_coeff[2][8]{};
        u8 xa_param[2]{}, xa_pos[2]{}, xa_byte[2]{}, xa_subpos[2]{};
        u8 mode{};
        audio_output_ring *ring{};
    } easc{};
    u16 easc_read16(u32 offset, bool has_effect);
    void easc_write16(u32 offset, u16 val, u8 uds, u8 lds);
    void easc_drain_one();
    void audio_rings_ready() final;

    // SWIM powers up as an IWM: every access toggles a soft switch (reg 0-7 = phase lines,
    // 8-15 = control lines, odd sets / even clears, line = reg>>1); with q6+q7 up an inactive
    // write lands in the IWM mode register, whose low 5 bits READ BACK through the status
    // register. The ROM's floppy-chip probe writes mode 0x17 and spins until status echoes it.
    // Writing the 1,0,1,1 bit-0x40 pattern to reg 15 flips the chip into ISM mode
    // (mode reg bit 6), where regs 4-7, phases/setup/mode-clear/mode-set, live and reads
    // come from 12-15.
    struct {
        u8 phases{}, iwm_control{}, iwm_mode{}, iwm_status{};
        u8 ism_mode{}, ism_setup{};
        u8 ism_param[16]{};
        u8 ism_param_idx{};
        u8 ism_switch_count{};
    } swim{};
    u8 swim_access(u32 reg, u8 data, bool write, bool has_effect);
    void swim_ism_phases(u8 data); // ISM phases reg -> CA/LSTRB drive lines
    void swim_ism_mode_effects(u8 prev_mode); // ISM mode reg -> enable/select/headsel/FIFO
    bool swim_mount_floppy(const char *path);

    // RTC 343-0042 on VIA1 port B (PB0 data, PB1 clock, PB2 /enable): serial command protocol +
    // 256-byte XPRAM. On real hardware the XPRAM is battery-backed, so a machine that has booted
    // before carries a valid PRAM, signature + checksum, and the ROM boots straight through; a
    // fresh/dead-battery machine reads invalid PRAM and the ROM re-inits it to defaults before
    // continuing.
    struct {
        u8 state{};
        u8 cmd{}, xpaddr{};
        u8 data_byte{}, bit_count{}, data_dir{}, data_out{};
        u8 data_latch{}, clk{}, enb{1};
        u8 pram[256]{};
        u8 seconds[4]{};
        u8 write_protect{};
    } rtc{};
    void rtc_port_write(u8 portb, u8 ddrb);

    // Z8530 SCC. Its IRQ line feeds IPL4. The System-7 AppleTalk/LocalTalk probe drives it hard:
    // loopback POST, then a real Tx/Ext-status ISR chain.
    SCC::chip scc{};
    u8 scc_ctrl_read(u32 chan);
    void scc_ctrl_write(u32 chan, u8 val);
    u8 scc_data_read(u32 chan);
    void scc_data_write(u32 chan, u8 val);

    // ADB. The Quadra reaches the bus through a small transceiver, the "ADB modem", that
    // converts between the VIA1 shift register and ADB's bit-serial line; the OS-visible
    // protocol is the classic VIA state machine. VIA1 PB4/PB5 carry the state, PB3 its
    // interrupt, active low, and bytes move through VIA1's SR under the transceiver's
    // clock. State 0 = Mac is sending a command; 1/2 = even/odd data byte; 3 = idle.
    // Devices: keyboard at address 2, mouse at address 3, Apple's power-on defaults.
    APPLE_ADB::ADB<APPLE_ADB::modem, VIA6522::chip> adb{};
    struct {
        bool ready{};
        bool applied{};
        i32 last_x{};
        i32 last_y{};
    } mouse_io{};
    void apply_absolute_mouse();
    persistent_store *pram_store{};
    void pram_write_through(u32 i, u8 v);
    void persistent_stores_bound() final;

    void rtc_shift(u8 bit);
    void rtc_command(u8 byte);
    void field_interrupts();

    // TurboSCSI: an NCR 53C96 behind DAFB's decode. The register file is at IO +0xF000,
    // offset >> 4 picks the register, and DAFB provides a pseudo-DMA window just above it
    // at +0xF100. Its IRQ goes to VIA2 CB2.
    SCSI::ncr53c96 scsi{};
    static void scsi_irq_cb(void *ptr, u8 level);

    struct {
        u64 cycles{};
        u64 mclock{};
        i64 via_accum{};
        u8 tick_pulse{};
        bool described_inputs{};
        u64 master_frame{};
    } jsm2{};

    scheduler_t scheduler{&jsm2.mclock};
    template<bool do_debug> static void run_block(void *ptr, u64 num_cycles, u64 clock, u32 jitter);
    void devices_catchup(i64 done, i64 mdone);
    static void ev_sample(void *ptr, u64 key, u64 clock, u32 jitter); // EASC 22.257kHz
    static void ev_tick(void *ptr, u64 key, u64 clock, u32 jitter); // 60.15Hz VIA1 CA1 pulse
    static void ev_line(void *ptr, u64 key, u64 clock, u32 jitter);
    static void ev_frame(void *ptr, u64 key, u64 clock, u32 jitter);
    void schedule_root_events();
    struct {
        i64 next_sample_tc{}; i64 sample_frac{};
        i64 next_tick_tc{};   i64 tick_frac{};
        i64 next_line_tc{};   i64 line_frac{};
    } evt{};

    struct {
        struct { u64 cycles_per_second{}; } timing;
        u64 master_cycles{};
    } clock{};

    APPLE_IWM::IWM<APPLE_IWM::swim, core, floppy::mac::DISC> iwm{this, 1};
};
} // namespace macquadra
