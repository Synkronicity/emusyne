#pragma once
#include <array>

#include "helpers/int.h"

// An EHCI 1.0 host controller (Intel's Enhanced Host Controller Interface specification, rev 1.0):
// its capability and operational registers and its root hub's ports. Registers are little-endian
// values; the machine swaps lanes.
//
// Modelled: the capability registers a board gives it (CAPLENGTH, HCIVERSION, the port count);
// USBCMD's run/stop and reset, USBSTS's halted and schedule-status bits following them; FRINDEX
// counting microframes while running (the machine's clock, `now`); the interrupt status bits,
// write-one-to-clear, against USBINTR; the async advance doorbell (answered at once: nothing
// caches the async schedule); the frame list rollover; CONFIGFLAG handing the ports to this
// controller; PORTSC with no device attached (reset, enable, power, owner and the change bits).
//
// Not modelled, and said when it matters: the schedules are not walked (no device is attached for
// them to reach), HCSPARAMS' other fields and HCCPARAMS (no source gives a board's), the debug port
// and the companion controllers' hand-over of a full- or low-speed device.
namespace USB::EHCI {

struct core {
    // A board's controller: CAPLENGTH (the operational registers' offset), the number of root
    // ports, and machine cycles per 125 us microframe.
    core(u8 cap_length, u8 ports, u64 cycles_per_microframe)
        : cap_length(cap_length), port_count(ports), microframe(cycles_per_microframe) {}

    static constexpr u32 USBINT = 1, USBERRINT = 2, PORT_CHANGE = 4, FRAME_ROLLOVER = 8, HOST_ERROR = 0x10,
                         ASYNC_ADVANCE = 0x20, HALTED = 0x1000, RECLAMATION = 0x2000, PERIODIC_STATUS = 0x4000,
                         ASYNC_STATUS = 0x8000;
    static constexpr u32 RUN = 1, HCRESET = 2, PERIODIC_ENABLE = 0x10, ASYNC_ENABLE = 0x20, ASYNC_DOORBELL = 0x40;

    const u8 cap_length;
    const u8 port_count;
    const u64 microframe;

    u32 command{}, status{}, interrupt_enable{}, frame_index{};
    u32 segment{}, periodic_base{}, async_address{}, config_flag{};
    std::array<u32, 15> ports{};
    // FRINDEX as of `started`, while running.
    u64 started{};
    u32 index_at_start{};
    bool schedules_reported{};

    void reset();
    // A read or write of `width` bytes (1, 2 or 4) at `offset`; false with `why` set where it is not
    // modelled. `now` is the machine's cycle count.
    bool read(u32 offset, u32 width, u32 &value, u64 now, const char *&why);
    bool write(u32 offset, u32 width, u32 value, u64 now, const char *&why);
    // Brings time-driven state (FRINDEX, the frame list rollover) up to `now`.
    void advance(u64 now);
    bool irq() const { return (status & interrupt_enable & 0x3f) != 0; }

private:
    bool running() const { return (command & RUN) != 0; }
    u32 index_now(u64 now) const;
    void port_write(u32 &port, u32 value);
};

} // namespace USB::EHCI
