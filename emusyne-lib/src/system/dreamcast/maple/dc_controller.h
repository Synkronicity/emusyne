#pragma once

#include "helpers/physical_io.h"
#include "helpers/int.h"
#include "dc_maple.h"
#include "dc_vmu.h"
#include "dc_purupuru.h"

namespace DREAMCAST::PERIPHERAL {

struct CONTROLLER {
    physical_io_device *pio{};
    std::vector<HID_digital_button *> buttons{};
    enum slot_dev_t : u8 { SLOT_EMPTY, SLOT_VMU, SLOT_PURU };
    slot_dev_t slot_dev[2]{};
    void *slot_object[2]{};
    struct expansion_port_state {
        CONTROLLER *owner{};
        u32 index{};
    } expansion_ports[2]{};
    i32 relay_slot{-1};
    DREAMCAST::core *bus{};

    void setup_pio(physical_io_device *device, u32 num, const char *name, u32 connected);
    bool connect_to_port(MAPLE::PORT *p);
    void disconnect();
    void setup_slots();

    u8 port_base{0}; // maple port bits [7:6]: A=0x00 B=0x40 C=0x80 D=0xC0.
    u8 slot_addr(i32 slot) const { return static_cast<u8>(port_base | (1u << slot)); }
    VMU *slot_vmu(i32 slot) {
        if (slot_dev[slot] != SLOT_VMU || !slot_object[slot]) return nullptr;
        return static_cast<VMU *>(slot_object[slot]);
    }

    PURUPURU *slot_puru(i32 slot) {
        if (slot_dev[slot] != SLOT_PURU || !slot_object[slot]) return nullptr;
        return static_cast<PURUPURU *>(slot_object[slot]);
    }

    bool slot_mounted(i32 slot) const {
        auto *self = const_cast<CONTROLLER *>(this);
        VMU *active_vmu = self->slot_vmu(slot);
        PURUPURU *active_puru = self->slot_puru(slot);
        return active_vmu ? active_vmu->mounted() : active_puru && active_puru->mounted();
    }

    void slot_write(i32 slot, u32 word) {
        if (PURUPURU *active = slot_puru(slot)) active->write(word);
        else if (VMU *active = slot_vmu(slot)) active->write(word);
    }

    u32 slot_read(i32 slot, bool &more) {
        if (PURUPURU *active = slot_puru(slot)) return active->read(more);
        if (VMU *active = slot_vmu(slot)) return active->read(more);
        more = false;
        return 0xFFFFFFFF;
    }

    bool has_vmu() const {
        auto *self = const_cast<CONTROLLER *>(this);
        for (i32 i = 0; i < 2; i++)
            if (VMU *active = self->slot_vmu(i); active && active->mounted()) return true;
        return false;
    }

    u8 expansion_bits() const {
        u8 mask = 0;
        for (i32 i = 0; i < 2; i++)
            if (slot_mounted(i)) mask |= slot_addr(i);
        return mask;
    }

    void write(u32 val);
    u32 read(bool &more);
    void per_frame() {
        if (relay_slot >= 0 && !slot_mounted(relay_slot)) relay_slot = -1;
        for (i32 i = 0; i < 2; i++)
            if (VMU *active = slot_vmu(i)) active->reconcile();
    }

    void reset() { waiting_for_device_info = true; }
    void cmd_device_info();
    void cmd_get_condition();
    void cmd_reset();
    void send_buffer(MAPLE::COMMANDS cmd, void *ptr, u32 num_words);

    bool waiting_for_device_info{true};
    MAPLE::FRAME_WORD frame_word{};
    u32 tx_len{};
    MAPLE::CSTATE state{};
    char buf[2048];
    u8 buf_index{};
    void cmd();

    u8 my_address{0x20};
    u8 recv_addr = 0x00;

    u8 cur_CMD{};
    u8 CRC{};
};

}
