#include <cstring>
#include "ps1_sio.h"
#include "ps1_digital_pad.h"
#include "ps1_memcard.h"
#include "../ps1_bus.h"
#include <cassert>

#include "system/ps1/ps1_debugger.h"

namespace PS1 {

}

namespace PS1::SIO {

namespace
{

bool attach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<PS1::core::controller_port_state *>(port_object);
    auto *controller = static_cast<digital_gamepad *>(endpoint.object);
    if (!port || !controller || (port->attached && port->attached != controller)) return false;

    if (!controller->attach(port->owner)) return false;
    port->attached = controller;
    controller->sio_port = port->index + 1;
    controller->pio->id = port->index + 1;
    controller->pio->connected = true;
    controller->pio->enabled = true;
    if (port->index == 0) port->owner->sio0.io.controller1 = &controller->interface;
    else
        port->owner->sio0.io.controller2 = &controller->interface;
    return true;
}

void detach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<PS1::core::controller_port_state *>(port_object);
    auto *controller = static_cast<digital_gamepad *>(endpoint.object);
    if (!port || !controller || port->attached != controller) return;

    const bool ack_asserted = controller->interface.ACK != 0;
    const SIO0_device sio_device = port->index == 0 ? SIO0_controller1 : SIO0_controller2;
    if (ack_asserted) port->owner->sio0.release_ACK(sio_device);
    if (port->index == 0) port->owner->sio0.io.controller1 = nullptr;
    else
        port->owner->sio0.io.controller2 = nullptr;
    port->attached = nullptr;
    controller->pio->connected = false;
    controller->pio->enabled = false;
    controller->detach();
}

bool attach_memory_card(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<PS1::core::memory_card_port_state *>(port_object);
    auto *memory_card = static_cast<memcard *>(endpoint.object);
    if (!port || !memory_card || (port->attached && port->attached != memory_card)) return false;

    memory_card->attach(port->owner);
    port->attached = memory_card;
    memory_card->pio->id = port->index + 1;
    snprintf(memory_card->pio->removable_storage.slot_id,
        sizeof(memory_card->pio->removable_storage.slot_id), "%u", port->index + 1);
    memory_card->pio->connected = true;
    memory_card->pio->enabled = true;
    if (port->index == 0) port->owner->sio0.io.mem1 = &memory_card->interface;
    else
        port->owner->sio0.io.mem2 = &memory_card->interface;
    return true;
}

void detach_memory_card(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<PS1::core::memory_card_port_state *>(port_object);
    auto *memory_card = static_cast<memcard *>(endpoint.object);
    if (!port || !memory_card || port->attached != memory_card) return;

    const bool ack_asserted = memory_card->interface.ACK != 0;
    const SIO0_device sio_device = port->index == 0 ? SIO0_mem1 : SIO0_mem2;
    if (ack_asserted) port->owner->sio0.release_ACK(sio_device);
    if (port->index == 0) port->owner->sio0.io.mem1 = nullptr;
    else
        port->owner->sio0.io.mem2 = nullptr;
    port->attached = nullptr;
    memory_card->pio->connected = false;
    memory_card->pio->enabled = false;
    memory_card->detach();
}

}

SIO0::SIO0(PS1::core *parent) : bus(parent)

{
    io.SIO_STAT.tx_fifo_not_full = 1;
    io.SIO_STAT.tx_idle = 1;
}

void SIO0::update_rx_signal()
{
    static constexpr u8 num[4] = { 1, 2, 4, 8};
    irq.rx_signal = io.RX_FIFO.num >= num[io.SIO_CTRL.rx_irq_mode];
    io.SIO_STAT.rx_fifo_not_empty = io.RX_FIFO.num > 0;
}

template<bool do_debug>
void SIO0::update_IRQs()
{
    if constexpr (do_debug) dbgloglog_bus(PS1D_SIO0_IRQ, DBGLS_TRACE, "port: update IRQs. RX.e:%d RX.s:%d DSR.e:%d DSR.s:%d", io.SIO_CTRL.rx_irq_enable, irq.rx_signal, io.SIO_CTRL.dsr_irq_enable, io.SIO_STAT.dsr_input);
    u32 old_signal = io.SIO_STAT.irq_request;
    u32 signal = io.SIO_CTRL.rx_irq_enable && irq.rx_signal;
    signal |= io.SIO_CTRL.tx_irq_enable && irq.tx_signal;
    signal |= io.SIO_CTRL.dsr_irq_enable && io.SIO_STAT.dsr_input;

    io.SIO_STAT.irq_request |= signal; // It is only SET by these, not un-set
    //dbgloglog_bus(PS1D_SIO0_IRQ, DBGLS_TRACE, "port: old IRQ signal:%d new signal:%d . CPU IMASK %08x", old_signal, io.SIO_STAT.irq_request, bus->cpu.io.I_MASK);
    if (!old_signal && io.SIO_STAT.irq_request) {
        if constexpr (do_debug) dbgloglog_busn(PS1D_SIO0_IRQ, DBGLS_TRACE, "SIO0 IRQ 0->1");
    }
    bus->set_irq(IRQ_SIO0, signal);
}


template<bool do_debug>
void SIO0::update_ACKs(SIO0_device port, u32 level)
{
    u32 cont1_ack =0, cont2_ack = 0, mem1_ack = 0, mem2_ack = 0;
    if (io.controller1) cont1_ack = io.controller1->ACK;
    if (io.controller2) cont2_ack = io.controller2->ACK;
    if (io.mem1) mem1_ack = io.mem1->ACK;
    if (io.mem2) mem2_ack = io.mem2->ACK;

    switch(port) {
        case SIO0_controller1:
            if (io.controller1) {
                io.controller1->ACK = level;
                cont1_ack = level;
            }
            break;
        case SIO0_controller2:
            if (io.controller2) {
                io.controller2->ACK = level;
                cont2_ack = level;
            }
            break;
        case SIO0_mem1:
            if (io.mem1) {
                io.mem1->ACK = level;
                mem1_ack = level;
            }
            break;
        case SIO0_mem2:
            if (io.mem2) {
                io.mem2->ACK = level;
                mem2_ack = level;
            }
            break;
    }
    u32 new_ack = cont1_ack | cont2_ack | mem1_ack | mem2_ack;
    if constexpr (do_debug) dbgloglog_bus(PS1D_SIO0_ACK, DBGLS_TRACE, "ACK %d", new_ack);

    io.SIO_STAT.dsr_input = new_ack;
    //printf("\nC:%lld DSR_INPUT:%d", bus->clock.master_cycle_count, new_ack);
    update_IRQs<do_debug>();
}

template void SIO0::update_ACKs<false>(SIO0_device port, u32 level);
template void SIO0::update_ACKs<true>(SIO0_device port, u32 level);

void SIO0::release_ACK(SIO0_device port)
{
    if (::dbg.do_debug) update_ACKs<true>(port, 0);
    else update_ACKs<false>(port, 0);
}


void SIO0::get_select_port(u32 num, memport *port) const
{
    port->controller = nullptr;
    port->memcard = nullptr;
    switch(num) {
        case 0: // controller1, mem1
            port->controller = io.controller1;
            port->memcard = io.mem1;
            break;
        case 1:
            port->controller = io.controller2;
            port->memcard = io.mem2;
            break;
        default:
            NOGOHERE;
    }
}

void SIO0::send_DTR(u32 port, u32 level)
{
    memport p{};
    get_select_port(port, &p);
    //printf("\nSend DTR port:%d level:%d", port, level);
    if (p.memcard) p.memcard->set_CS(p.memcard->device_ptr, level, bus->clock_current());
    if (p.controller) p.controller->set_CS(p.controller->device_ptr, level, bus->clock_current());
}

template<bool do_debug>
void SIO0::write_ctrl(u8 sz, u32 val)
{
    //printf("\nTHING:%d  TRACES:%d", ::dbg.traces.ps1.sio0.rw, ::dbg.do_debug);
    if constexpr (do_debug) dbgloglog_bus(PS1D_SIO0_RW, DBGLS_TRACE, "port: SIO0 WRITE CTRL %04x", val);
    //bus->dbg.dvptr->add_printf(PS1D_R3000_, bus->clock.master_cycle_count, DBGLS_TRACE, "SIO0 WRITE CTRL %04x", val);
    u32 old_rx_enable = io.SIO_CTRL.rx_enable;
    u32 old_dtr = io.SIO_CTRL.dtr_output;
    u32 old_select = io.SIO_CTRL.sio0_port_sel;

    io.SIO_CTRL.u = val & 0xFFFF;

    //if (io.SIO_CTRL.reset) {
    if (false) {
        io.SIO_CTRL.u = 0;
        io.SIO_STAT.u = 0;
        io.SIO_MODE.u = 0;
        io.RX_FIFO.num = 0;
        io.RX_FIFO.head = io.RX_FIFO.tail = 0;
        update_rx_signal();
    }

    u32 new_dtr = io.SIO_CTRL.dtr_output;
    u32 new_select = io.SIO_CTRL.sio0_port_sel;
    //printf("\nWRITTEN DTR:%d  CS:%d .   old_DTR:%d  old_CS:%d", new_dtr, new_select, old_dtr, old_select);

    if ((new_dtr != old_dtr) || (new_select != old_select)) {
        // If select changed, send DTR=0
        if (new_select != old_select) {
            //printf("\nNEW!=OLD so sending DTR:%d CS:0", old_select);
            send_DTR(old_select, 0);
        }
        //printf("\nsending DTR:%d CS:%d", new_dtr, new_select);
        send_DTR(new_select, new_dtr);
    }

    if (old_rx_enable && (!io.SIO_CTRL.rx_enable)) {
        // Clear FIFO
        io.RX_FIFO.head = io.RX_FIFO.tail = io.RX_FIFO.num = 0;
        memset(io.RX_FIFO.buf, 0, 8);
        if constexpr (do_debug) dbgloglog_busn(PS1D_SIO0_RW, DBGLS_TRACE, "CLEAR FIFO!");
    }

    if (io.SIO_CTRL.ack) {
        io.SIO_CTRL.ack = 0;
        if constexpr (do_debug) dbgloglog_busn(PS1D_SIO0_ACK, DBGLS_TRACE, "program: SIO0 ACK!");
        // 3, 4, 5, 9
        io.SIO_STAT.rx_parity_error = 0;
        io.SIO_STAT._unused1 &= 0b100;
        io.SIO_STAT.irq_request = 0; // This may be set back to 1 in update_IRQs() if the IRQs are not disabled!
        bus->set_irq(IRQ_SIO0, 0); // so that it can flip back to 1 and trigger again in update_IRQs() if necessary
    }

    update_rx_signal();
    update_IRQs<do_debug>();
}

template<bool do_debug>
void SIO0::write_mode(u8 sz, u32 val)
{
    io.SIO_MODE.u = val & 0x13F;
    if constexpr (do_debug) dbgloglog_bus(PS1D_SIO0_RW, DBGLS_TRACE, "MODE: %02x", io.SIO_MODE.u);
}

void SIO0::write_stat(u8 sz, u32 val)
{
    // read-only! :-D
}

template<bool do_debug>
u8 SIO0::do_exchange_byte(u8 tx_byte)
{
    memport port{};
    get_select_port(io.SIO_CTRL.sio0_port_sel, &port);

    // Determine which port...
    u8 rx_byte = 0xFF;
    if (port.controller) {
        rx_byte &= port.controller->exchange_byte(port.controller->device_ptr, tx_byte, bus->clock_current());
        if constexpr (do_debug) dbgloglog_bus(PS1D_SIO0_XCHG, DBGLS_TRACE, "EXCH BYTE (pad). TX:%02x, RX:%02x", tx_byte, rx_byte);
    }
    if (port.memcard) {
        rx_byte &= port.memcard->exchange_byte(port.memcard->device_ptr, tx_byte, bus->clock_current());
        if constexpr (do_debug) dbgloglog_bus(PS1D_SIO0_XCHG, DBGLS_TRACE, "EXCH BYTE (memcard). TX:%02x, RX:%02x", tx_byte, rx_byte);
    }
    //printf("\nc:%lld XCH BYTE", bus->clock.master_cycle_count);
    return rx_byte;
}

void SIO0_RX_FIFO::pprint()
{
    dbg_printf("\n\nFIFO! %d", num);
    for (u32 i = 0; i < 7; i++) {
        u32 mnum = i;
        dbg_printf("\n");
        if (mnum == head) dbg_printf("(head) ");
        else if (mnum == tail) dbg_printf("(tail) ");
        else dbg_printf("       ");
        dbg_printf("%02x", buf[mnum]);
    }
}


void SIO0_RX_FIFO::push(u8 byte)
{
   if (num == 8) {
        tail = (tail - 1) & 7;
        num--;
    }

    //u32 num = tail;
    buf[tail] = byte;
    //num++;
    //while((num & 7) != head) {
    //    buf[(num++) & 7] = byte;
    //}

    num++;
    tail = (tail + 1) & 7;
    //pprint_fifo();
}

template<bool do_debug>
void scheduled_exchange_byte(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<SIO0 *>(ptr);

    // Check which port
    //printf("\ncyc:%lld do byte exchange. RX ENABLE: %d", clock, io.SIO_CTRL.rx_enable);
    u8 inbyte = th->do_exchange_byte<do_debug>(key);

    if (th->io.SIO_CTRL.rx_enable || th->io.SIO_CTRL.dtr_output) {

        // Push to FIFO
        //printf("\nc:%lld PUSH TO FIFO!", th->bus->clock.master_cycle_count);
        if constexpr (do_debug) dbgloglog_thbus(PS1D_SIO0_RW, DBGLS_TRACE, "Push %02x to FIFO!", inbyte);
         th->io.RX_FIFO.push(inbyte);

        // Trigger IRQ if necessary
        th->update_rx_signal();
        th->update_IRQs<do_debug>();
    }

    // Set SIO_STAT bit
    th->io.SIO_STAT.tx_idle = 1;
    th->io.SIO_STAT.rx_fifo_not_empty = th->io.RX_FIFO.num != 0;
    //printf("\nRX FIFO NOT EMPTY:%d", th->io.SIO_STAT.rx_fifo_not_empty);;
}

template<bool do_debug>
void SIO0::write_tx_data(u8 sz, u32 val)
{
    if (!io.SIO_CTRL.tx_enable) return;
    //printf("\nWRITE TX SZ:%d VAL:%02x", sz, val);
    // schedule exchange_byte() for 1023 cycles out!
    io.SIO_STAT.tx_fifo_not_full = 1;
    io.SIO_STAT.tx_idle = 0;
    io.SIO_CTRL.rx_enable = 1;
    if constexpr (do_debug) dbgloglog_bus(PS1D_SIO0_RW, DBGLS_TRACE, "program: write tx %02x. Schedule exch. byte @ %lld", val & 0xFF, bus->clock_current() + 1023);

    if (still_sched) {
        printf("\nWARNING MULTIPLE EXCH BYTE SCHEDULED!?");
    }
    //printf("\nc:%lld TX write! Schedule byte exchange for C: %lld", bus->clock_current(), bus->clock_current()+(io.baud * 8));
    sch_id = bus->scheduler.add_or_run_abs<do_debug>(bus->clock_current() + (io.baud * 8), val & 0xFF, this,
        &scheduled_exchange_byte<false>, &scheduled_exchange_byte<true>, &still_sched,
        scheduler_identity(*bus, PSCB_sio_exchange_byte));
}

static constexpr u32 masksz[5] = {0, 0xFF, 0xFFFF, 0, 0xFFFFFFFF};

template<bool do_debug>
void SIO0::write(void *ptr, u32 addr, u8 sz, u32 val)
{
    auto *th = static_cast<SIO0 *>(ptr);
#define R_RX_DATA 0x1F801040
#define R_TX_DATA R_RX_DATA
#define R_SIO_STAT 0x1F801044
#define R_SIO_MODE 0x1F801048
#define R_SIO_CTRL 0x1F80104A
#define R_SIO_MISC 0x1F80104C
#define R_SIO_BAUD 0x1F80104E
    //printf("\nWR SIO0 ADDR:%04x SZ:%d VAL:%02x", addr, sz, val);
    //val &= masksz[sz];
    switch(addr) {
        case R_SIO_CTRL: th->write_ctrl<do_debug>(sz, val); return;
        case R_SIO_MODE: th->write_mode<do_debug>(sz, val); return;
        case R_SIO_STAT: th->write_stat(sz, val); return;
        case R_TX_DATA: th->write_tx_data<do_debug>(sz, val); return;
        case R_SIO_MISC: th->io.misc = val; return;
        case R_SIO_BAUD:
            th->io.baud = val & 0xFFFF;
            //dbgloglog_bus(PS1D_SIO0_RW, DBGLS_TRACE, "(SIO0) BAUD:%d", io.baud);
            return;
    }
    printf("\nUnhandled SIO write to %08x (%d): %08x", addr, sz, val);
}

template void SIO0::write<false>(void *ptr, u32 addr, u8 sz, u32 val);
template void SIO0::write<true>(void *ptr, u32 addr, u8 sz, u32 val);

template<bool do_debug>
u32 SIO0::read_ctrl(u8 sz) const
{
    if constexpr (do_debug) dbgloglog_bus(PS1D_SIO0_RW, DBGLS_TRACE, "port: read SIO_CTRL %04x", io.SIO_CTRL.u);
    return io.SIO_CTRL.u;
}

u32 SIO0::read_mode(u8 sz) const
{
    return io.SIO_MODE.u;
}

template<bool do_debug>
u32 SIO0::read_stat(u8 sz) const
{
    u32 b7 = ((io.SIO_STAT.u >> 7) & 1);
    //if (b7)
        //printf("\nc:%lld READ JOY_STAT bit7:%d val:%04x", bus->clock.master_cycle_count, b7, io.SIO_STAT.u);
    if constexpr (do_debug) dbgloglog_bus(PS1D_SIO0_RW, DBGLS_TRACE, "port: read SIO_STAT %04x", io.SIO_STAT.u);

    return io.SIO_STAT.u;
}


template<bool do_debug>
u32 SIO0::read_rx_data(u8 sz)
{
    // POP a value from FIFO
    u32 out_val = io.RX_FIFO.buf[io.RX_FIFO.head];
    u32 num = (io.RX_FIFO.head + 1) & 7;

    if (io.RX_FIFO.num > 0) {
        io.RX_FIFO.head = num;

        io.RX_FIFO.num--;
    }
    if constexpr (do_debug) dbgloglog_bus(PS1D_SIO0_RW, DBGLS_TRACE, "port: read RX. pop %02x from FIFO now at len:%d!", out_val, io.RX_FIFO.num);

    // Now preview the next 3...
    for (u32 i = 1; i < sz; i++) {
        out_val |= io.RX_FIFO.buf[num] << (8 * i);
        num = (num + 1) & 7;
    }

    // Now set the bit...
    io.SIO_STAT.rx_fifo_not_empty = io.RX_FIFO.num != 0;

    update_rx_signal();
    update_IRQs<do_debug>();
    if constexpr (do_debug) dbgloglog_bus(PS1D_SIO0_RW, DBGLS_TRACE, "program: read RX data %02x", out_val);
    //pprint_fifo(&io.RX_FIFO);
    return out_val;
}

template<bool do_debug>
u32 SIO0::read(void *ptr, u32 addr, u8 sz)
{
    auto *th = static_cast<SIO0 *>(ptr);
    //printf("\nRD SIO0 ADDR:%04x SZ:%d", addr, sz);
    switch(addr) {
        case R_SIO_CTRL:
            return th->read_ctrl<do_debug>(sz) & masksz[sz];
        case R_SIO_MODE:
            return th->read_mode(sz) & masksz[sz];
        case R_SIO_STAT:
            return th->read_stat<do_debug>(sz) & masksz[sz];
        case R_RX_DATA:
            return th->read_rx_data<do_debug>(sz) & masksz[sz];
        case R_SIO_MISC:
            return th->io.misc;
        case R_SIO_BAUD:
            return th->io.baud;
    }
    printf("\nUnhandled SIO0 read from %08x (%d)", addr, sz);
    return 0;
}

template u32 SIO0::read<false>(void *ptr, u32 addr, u8 sz);
template u32 SIO0::read<true>(void *ptr, u32 addr, u8 sz);

#undef R_RX_DATA
#undef R_TX_DATA
#undef R_SIO_STAT
#undef R_SIO_MODE
#undef R_SIO_CTRL
#undef R_SIO_MISC
#undef R_SIO_BAUD

#define R_RX_DATA 0x1F801050
#define R_TX_DATA R_RX_DATA
#define R_SIO_STAT 0x1F801054
#define R_SIO_MODE 0x1F801058
#define R_SIO_CTRL 0x1F80105A
#define R_SIO_MISC 0x1F80105C
#define R_SIO_BAUD 0x1F80105E

void SIO1::write(u32 addr, u8 sz, u32 val) {
    //printf("\nSIO1 WR ADDR:%04x SZ:%d VAL:%02x", addr, sz, val);
    val &= 0xFF;
    switch (addr) {
        case R_SIO_MODE:
            io.MODE.u = val & 0xFFFF;
            return;
    }
    printf("\nUnhandled SIO1 write to %08x (%d): %08x", addr, sz, val);
}

u32 SIO1::read(u32 addr, u8 sz) {
    printf("\nSIO1 RD %08x", addr);
    switch (addr) {
        case R_SIO_MODE:
            return io.MODE.u;
    }
    printf("\nUnhandled SIO1 read from %08x (%d)", addr, sz);
    return masksz[sz];
}

attachment_port_binding bind_controller_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{
        .attach = attach_controller,
        .detach = detach_controller,
    };
    auto *console = static_cast<PS1::core *>(device);
    PS1::core::controller_port_state *port = nullptr;
    if (port_id == catalog_id{"controller.1"}) port = &console->controller_ports[0];
    else if (port_id == catalog_id{"controller.2"}) port = &console->controller_ports[1];
    return {
        .object = port,
        .operations = port ? &operations : nullptr,
    };
}

attachment_port_binding bind_memory_card_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{
        .attach = attach_memory_card,
        .detach = detach_memory_card,
    };
    auto *console = static_cast<PS1::core *>(device);
    PS1::core::memory_card_port_state *port = nullptr;
    if (port_id == catalog_id{"memory_card.1"}) port = &console->memory_card_ports[0];
    else if (port_id == catalog_id{"memory_card.2"}) port = &console->memory_card_ports[1];
    return {
        .object = port,
        .operations = port ? &operations : nullptr,
    };
}

}
void ps1_reg_sio(PS1::core *bus, scheduler_t &s) {
    s.register_callback(scheduler_identity(*bus, PS1::PSCB_sio_exchange_byte), &bus->sio0,
        &PS1::SIO::scheduled_exchange_byte<false>, &PS1::SIO::scheduled_exchange_byte<true>, &bus->sio0.still_sched);
    s.register_cancellation_pointer(&bus->sio0.sch_id, &bus->scheduler_device_id, PS1::PSCP_sio);
}
