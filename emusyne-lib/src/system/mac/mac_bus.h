#pragma once

#include "helpers/int.h"
#include "helpers/hardware_catalog.h"
#include "helpers/sys_interface.h"
#include "helpers/debug.h"
#include "helpers/physical_io.h"
#include "helpers/debugger/debugger.h"

#include "component/misc/via6522/via6522.h"
#include "component/cpu/m680x0-fast/m680x0.h"
#include "component/floppy/mac_floppy.h"

#include "mac_iwm.h"
#include "mac_clock.h"
#include "mac_display.h"
#include "mac_via.h"
#include "component/misc/apple_adb/apple_adb.h"
#include "mac_rtc.h"
#include "mac.h"
#include "mac_device_interfaces.h"

namespace mac {

attachment_port_binding bind_input_port(void *device, catalog_id port_id);

struct core : jsm_system {
    explicit core(variants variant);
    ~core();
    void set_sound_output(u32 set_to);
    template<bool do_debug> void step_CPU();
    void set_cpu_irq();
    void step_eclock();
    template<bool do_debug> void step_bus();
    template<bool do_debug> void run_scanline_bus();
    void set_m68k_speed_mode(bool on);
    template<bool do_debug> void run_speed_block(i64 cpu_budget);
    void option_changed(const char *key, i32 value) final;
    u16 mainbus_read_iwm(u32 addr, u16 mask, u16 old, bool has_effect);
    void mainbus_write_iwm(u32 addr, u16 mask, u16 val);
    u16 mainbus_read_scc(u32 addr, u16 mask, u16 old, bool has_effect);
    void mainbus_write_scc(u32 addr, u16 mask, u16 val);
    void write_RAM(u32 addr, u16 mask, u16 val);
    u16 read_ROM(u32 addr, u16 mask, u16 old);
    u16 read_RAM(u32 addr, u16 mask, u16 old) const;
    void mainbus_write(u32 addr, u32 UDS, u32 LDS, u16 val);
    u16 mainbus_read(u32 addr, u32 UDS, u32 LDS, u16 old, bool has_effect);

    variants kind{};
    M68x::core<M68K_M68000> cpu{false};
    CLOCK clock{};
    DISPLAY display{this};
    VIA via{this};
    IWM iwm;
    // ADB, on the SE and later. The 128K/512K/Plus use the M0110 keyboard on this same shift
    // register instead.
    APPLE_ADB::ADB<APPLE_ADB::classic, VIA> adb{};
    RTC rtc{this};

    struct {
        struct {
            u8 aData{}, a_ctl{}, bData{}, b_ctl{};
        } regs{};
    } scc{};

    struct {
        bool loaded_symbols{};
        char path[500]{};
    } dasm;
    void load_symbols(debugger_interface &dif);

    struct {
        i64 cycles_left;
        bool described_inputs;
    } jsm{};

    struct {
        struct {
            u32 on{};
        } io{};
        audio_output_ring *ring{};
    } sound{};
    struct {
        physical_io_device chassis{};
        physical_io_device keyboard{};
        physical_io_device floppy{};
        physical_io_device display{};
        physical_io_device trackball{};
        physical_io_device audio{};
    } pios{};
    physical_io_device *audio_device{};
    bool initialize_chassis(physical_io_device &pio);
    bool initialize_keyboard(physical_io_device &pio);
    bool initialize_floppy_drive(physical_io_device &pio);
    bool initialize_display(physical_io_device &pio);
    bool initialize_trackball(physical_io_device &pio);
    bool initialize_audio(physical_io_device &pio);
    void audio_rings_ready() final;

    u16 *ROM{};
    u16 *RAM{};
    bool ram_contended{}; // by display
    u32 ROM_size{}, ROM_mask{};
    u32 RAM_size{}, RAM_mask{};

    cvec_ptr<physical_io_device> disc_drive;
    mac_device::m0110_keyboard_connection attached_keyboard{};
    mac_device::classic_mouse_connection attached_mouse{};

    struct {
        bool ready{};
        bool applied{};
        i32 last_x{}, last_y{};
    } mouse_io{};
    void apply_mouse();
    mac_device::mouse_sample sample_mouse() const;

    struct {
        u8 queue[32]{};
        u8 head{}, tail{}, count{};
        u32 prev_state[100]{};
    } kbd_io{};
    void apply_keyboard();
    u8 keyboard_cmd(u8 cmd);

    struct {
        bool ROM_overlay{};
        u32 eclock{};

        struct {
            u16 last_read_data{};
        } cpu{};

        struct {
            bool via{}, scc{}, iswitch{};
        } irq{};
    } io{};

    DBG_START
    DBG_EVENT_VIEW
    DBG_CPU_REG_START1
        *D[8], *A[8],
        *PC, *USP, *SSP, *SR,
        *supervisor, *trace,
        *IMASK, *CSR, *IR, *IRC
    DBG_CPU_REG_END1
    struct {
        cvec_ptr<debugger_view> view{};
    } source_listing;
    DBG_END

    void setup_crt(JSM_DISPLAY &d);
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
    void power_on() final;
    void enable_tracing();
    void disable_tracing();
    void describe_io() final;
    void save_state(serialized_state &state) final;
    void load_state(serialized_state &state, deserialize_ret &ret) final;
    void setup_debugger_interface(debugger_interface &intf) final;
    //void sideload(multi_file_set& mfs) final;
};


}
