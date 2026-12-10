#pragma once
#include "helpers/int.h"
#include <array>

namespace USB { struct device; }
namespace USB::OHCI {
struct memory {
    void *context{};
    bool (*read)(void *context, u32 address, void *data, u32 size){};
    bool (*write)(void *context, u32 address, const void *data, u32 size){};
};
// An OHCI 1.0 host controller: its register file, the root hub's ports
// and the devices plugged into them, and the frame the board runs every millisecond while the
// controller is operational: the frame's interrupt (periodic) list, then the control and bulk
// lists, retiring general TDs to the done queue that goes to the HCCA at frame boundaries. The
// control and bulk lists also run when software rings their doorbells mid-frame, as hardware
// takes them up within the frame. Isochronous EDs, after the interrupt EDs in the periodic list, move one
// packet a frame while HcControl's IE is set.
struct core {
    static constexpr u32 scheduling_overrun = 1, writeback_done_head = 2, start_of_frame = 4,
        unrecoverable_error = 0x10, frame_number_overflow = 0x20, root_hub_status_change = 0x40,
        master_interrupt_enable = 0x80000000u;
    u32 control{}, command{}, interrupt_status{}, interrupt_enable{};
    u32 hcca{}, control_head{}, control_current{};
    u32 bulk_head{}, bulk_current{}, done_head{};
    u32 frame_interval{}, frame_number{};
    u32 periodic_start{}, low_speed_threshold{};
    u32 root_descriptor_a{}, root_descriptor_b{}, root_status{};
    struct port {
        u32 status{}; // HcRhPortStatus: current state and change bits
        device *device{};
        u8 reset_frames{};
    };
    // HcRhDescriptorA's NDP allows up to 15 root ports; a board sets port_count.
    std::array<port, 15> ports{};
    u8 port_count{4};
    // Where a board's root hub descriptors have no source: said when software reads them (their
    // values are the launch Xbox's: no power switching).
    const char *unsourced_descriptors{};
    // Frames before the done queue's interrupt; 7 when no retired TD asks for one.
    u8 done_delay{7};
    // Failed data transfers said in the log since the reset (a few: drivers retry, then take the device for removed).
    u8 failures_said{};
    u32 frame_left{};
    u64 next_frame{}, frame_ticks{};

    void reset();
    bool read(u32 offset, u8 width, u32 &value, u64 now) const;
    bool write(u32 offset, u8 width, u32 value);
    bool operational() const { return ((control >> 6) & 3) == 2; }
    void attach(u8 index, device *device);
    void run_frame(const memory &m);
    // A driver rings a doorbell, HcCommandStatus CLF, BLF, once it has queued a transfer: hardware
    // takes the list up then, so the transfer retires in that frame and reaches the done queue at
    // its end.
    void service_lists(const memory &m);
    bool irq() const {
        return (interrupt_enable & master_interrupt_enable) &&
               (interrupt_status & interrupt_enable & 0x7fffffffu);
    }
private:
    enum class outcome : u8 { retired, nak, halted, fault };
    enum class list : u8 { periodic, control, bulk };
    bool process_list(const memory &m, u32 ed, list kind, u32 &budget);
    outcome service_td(const memory &m, u32 ed_address, u32 (&ed)[4]);
    bool service_isochronous_td(const memory &m, u32 ed_address, u32 (&ed)[4]);
    device *find(u8 address) const;
    void write_done_queue(const memory &m);
    void port_write(port &p, u32 value);
    void fault();
    void say_failure(u8 function, u8 endpoint, u32 code, bool isochronous);
};
}
