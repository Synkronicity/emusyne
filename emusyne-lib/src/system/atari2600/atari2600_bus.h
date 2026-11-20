#pragma once

#include "helpers/int.h"
#include "helpers/sys_interface.h"

#include "component/controller/atari2600/atari2600_controller.h"
#include "component/cpu/m6502/m6502.h"
#include "component/cpu/m6502/m6502_opcodes.h"
#include "component/misc/m6532/m6532.h"

#include "cart.h"
#include "tia.h"

namespace atari2600 {

struct CPU_bus {
    union {
        struct {
            u16 _0_6: 7;
            u16 a7: 1;
            u16 _8: 1;
            u16 a9: 1;
            u16 _2: 2;
            u16 a12: 1;
        };
        u32 u{};
    } Addr{};
    u8 D{};
    u32 RW{};
};

struct core : jsm_system {
    //struct atari2600_clock clock{};
    //struct atari2600_bus bus{};
    core();
    M6502::core cpu{M6502::decoded_opcodes};
    M6532 riot{};
    TIA tia{};

    template<bool do_debug> void CPU_run_cycle();
    template<bool do_debug> void master_cycle();
    template<bool do_debug> void run_scanline();
    template<bool do_debug> void run_frame();

    struct controller_port_state {
        core *owner{};
        u32 index{};
        CONTROLLER *attached{};
    } controller_ports[2]{};

    bool described_inputs{};
    struct {
        physical_io_device chassis{};
        physical_io_device cartridge{};
        physical_io_device display{};
    } pios{};

    CPU_bus cpu_bus{};

    i32 cycles_left{};
    bool display_enabled{};
    bool pal{}; // PAL region (50Hz, 312 lines, PAL palette)
    u64 master_clock{};

    CART cart{};

    struct {
        bool reset{};
        bool select{};
        bool color{};
        u8 p0_difficulty{};
        u8 p1_difficulty{};
    } case_switches{};

    DBG_START
        DBG_EVENT_VIEW
        DBG_CPU_REG_START1 *A, *X, *Y, *P, *S, *PC DBG_CPU_REG_END1
        DBG_MEMORY_VIEW
        DBG_LOG_VIEW_SIMPLE
    DBG_END

private:
    void latch_inputs();

    void serialize_console(serialized_state &state);
    void serialize_cpu(serialized_state &state);
    void serialize_riot(serialized_state &state);
    void serialize_tia(serialized_state &state);
    void deserialize_console(serialized_state &state);
    void deserialize_cpu(serialized_state &state);
    void deserialize_riot(serialized_state &state);
    void deserialize_tia(serialized_state &state);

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
    void setup_debugger_interface(debugger_interface &intf) final;
};

attachment_port_binding bind_controller_port(void *device, catalog_id port_id);

}
