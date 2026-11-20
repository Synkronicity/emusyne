#include "atari2600_bus.h"
#include "atari2600_debugger.h"

namespace atari2600 {

namespace
{

bool attach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<core::controller_port_state *>(port_object);
    auto *controller = static_cast<CONTROLLER *>(endpoint.object);
    if (!port || !controller || (port->attached && port->attached != controller)) return false;
    if (!controller->attach()) return false;

    port->attached = controller;
    controller->connected = true;
    controller->pio.connected = true;
    controller->pio.enabled = true;
    controller->pio.id = port->index;
    return true;
}

void detach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<core::controller_port_state *>(port_object);
    auto *controller = static_cast<CONTROLLER *>(endpoint.object);
    if (!port || port->attached != controller) return;

    port->attached = nullptr;
    controller->detach();
    controller->connected = false;
    controller->pio.connected = false;
    controller->pio.enabled = false;
}

}

static u32 read_trace(void *ptr, u32 addr)
{
    auto *th = static_cast<core *>(ptr);
    u8 v = 0;
    CPU_bus e;
    e.Addr.u = addr;
    if ((e.Addr.a9 && e.Addr.a7) || e.Addr.a7) // RIOT, RIOT RAM
        th->riot.bus_cycle<true>(e.Addr.u, &v, false);
    else if (e.Addr.a12) // cart. a12=1
        th->cart.bus_cycle<true>(e.Addr.u, &v, false);
    return v;
}


core::core() {
    controller_ports[0] = {this, 0, nullptr};
    controller_ports[1] = {this, 1, nullptr};
    //struct atari2600* this = (atari2600*)malloc(sizeof(atari2600));
    has.load_BIOS = false;
    has.max_loaded_files = 0;
    has.max_loaded_folders = 0;
    has.save_state = true;

    snprintf(label, sizeof(label), "Atari 2600");

    case_switches.reset = false;
    case_switches.select = false;
    case_switches.p0_difficulty = 0;
    case_switches.p1_difficulty = 0;
    case_switches.color = true;

    tia.frames_since_restart = 0;
    tia.timing.vblank_in_lines = 40; // 40 NTSC, 48 PAL
    tia.timing.display_line_start = 40;
    tia.timing.vblank_out_start = 192 + 40; // // 192 NTSC, 22? PAL
    tia.timing.vblank_out_lines = 30; // 30 NTSC, 36 PAL

    described_inputs = 0;

    cycles_left = 0;
    display_enabled = 1;

    jsm_debug_read_trace dt;
    dt.read_trace = &read_trace;
    dt.ptr = static_cast<void *>(this);

    cpu.setup_tracing(&dt, &master_clock);

    reset();

}

void core::reset() {
    cart.reset();
    cpu.reset();
    tia.reset();
    riot.reset();

    this->tia.master_frame = 0;
    this->master_clock = 0;
}

template<bool do_debug>
void core::CPU_run_cycle()
{
    if (tia.cpu_RDY) return; // CPU is halted until next scanline

    cpu.cycle<do_debug>();

    cpu_bus.Addr.u = cpu.pins.Addr & 0x1FFF;
    cpu_bus.RW = cpu.pins.RW;
    cpu_bus.D = cpu.pins.D;

    if constexpr (do_debug) {
        if (cpu_bus.RW) dbgloglog(A26_CAT_CPU_WRITE, DBGLS_TRACE, "%04x   (write) %02x", cpu_bus.Addr.u, cpu_bus.D);
    }
    if (cpu_bus.Addr.a12) // cart. a12=1
        cart.bus_cycle<false>(cpu_bus.Addr.u, &cpu_bus.D, cpu_bus.RW);
    else if ((cpu_bus.Addr.a9 && cpu_bus.Addr.a7) || cpu_bus.Addr.a7) // RIOT, RIOT RAM
        riot.bus_cycle<false>(cpu_bus.Addr.u, &cpu_bus.D, cpu_bus.RW);
    else if (cpu_bus.Addr.a9 == 0) { // TIA
        tia.bus_cycle(cpu_bus.Addr.u, &cpu_bus.D, cpu_bus.RW);
    }
    else {
        printf("\nMISSED ADDR2 %04x %d %d", cpu_bus.Addr.u, cpu_bus.Addr.a7, cpu_bus.Addr.a9);
    }
    cpu.pins.D = cpu_bus.D;
    if constexpr (do_debug) {
        if (!cpu_bus.RW) dbgloglog(A26_CAT_CPU_WRITE, DBGLS_TRACE, "%04x   (read)  %02x", cpu_bus.Addr.u, cpu_bus.D);
    }
}

template void core::CPU_run_cycle<false>();
template void core::CPU_run_cycle<true>();

attachment_port_binding bind_controller_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{
        .attach = attach_controller,
        .detach = detach_controller,
    };
    auto *console = static_cast<core *>(device);
    core::controller_port_state *port = nullptr;
    if (port_id == catalog_id{"controller.1"}) port = &console->controller_ports[0];
    if (port_id == catalog_id{"controller.2"}) port = &console->controller_ports[1];
    return {
        .object = port,
        .operations = port ? &operations : nullptr,
    };
}

}
