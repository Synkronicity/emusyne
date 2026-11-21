#include "xbox_bus.h"
#include <cstdio>

namespace XBOX {
bool core::smbus_irq_pending() const {
    // Host completion and every terminal error share HCYC_EN. Busy is not
    // an interrupt source. The MCPX routes this level separately from SCI.
    return (smbus.control & 0x10) && (smbus.status & 0x37);
}

void core::update_smbus_interrupt() {
    set_device_irq(irq_source::smbus, smbus_irq_pending());
}

i32 core::smbus_region(u16 port, u8 width) const {
    if (!(smbus_pci.command & 1) || !width) return -1;
    for (u32 n = 0; n < 3; ++n) {
        const u32 base = smbus_pci.bars[n] & ~1u, size = n == 2 ? 32 : 16;
        if (port >= base && static_cast<u64>(port) + width <= static_cast<u64>(base) + size) return n;
    }
    return -1;
}

bool core::smbus_read(u16 port, u8 width, u32 &value) const {
    const i32 region = smbus_region(port, width);
    if (region < 1) return false;
    const u32 offset = port - (smbus_pci.bars[region] & ~1u);
    if (region == 2) {
        if (offset || width != 1 || !smbus.bar2_written) return false;
        value = smbus.bar2_control; return true;
    }
    if (width != 1 && width != 2) return false;
    switch (offset) {
        case 0: value = smbus.status; return true;
        case 1: if (width != 1) return false; value = 0; return true;
        case 2: value = smbus.control; return true;
        case 3: if (width != 1) return false; value = 0; return true;
        case 4: value = smbus.address; return true;
        case 5: if (width != 1) return false; value = 0; return true;
        case 6: value = width == 1 ? smbus.data & 255 : smbus.data; return true;
        case 7: if (width != 1) return false; value = smbus.data >> 8; return true;
        case 8: if (width != 1) return false; value = smbus.command; return true;
        default: return false;
    }
}

bool core::smbus_write(u16 port, u8 width, u32 value) {
    const i32 region = smbus_region(port, width);
    if (region < 1) return false;
    const u32 offset = port - (smbus_pci.bars[region] & ~1u);
    if (region == 2) {
        // Observed firmware write and real 1.3 readback; clock meaning unknown.
        if (offset || width != 1 || value != 0x70) return false;
        smbus.bar2_control = value; smbus.bar2_written = true; return true;
    }
    if (width != 1 && width != 2) return false;
    switch (offset) {
        case 0: smbus.status &= ~(value & 0x37); update_smbus_interrupt(); return true;
        case 1: return width == 1 && value == 0;
        case 2: {
            // START and ABORT are commands; cycle type and interrupt enable retain their value.
            if (value & ~0x3fu || (value & 7) > 3) return false;
            if (value & 0x20) {
                if (smbus.pending) { smbus.pending = false; smbus.status = (smbus.status & ~8u) | 1; }
                smbus.control = value & 0x17; update_smbus_interrupt(); return true;
            }
            if ((value & 8) && !smbus.pending && (smbus.address >> 1) >= 0x78) return false;
            smbus.control = value & 0x17; update_smbus_interrupt();
            if (!(value & 8) || smbus.pending) return true;
            smbus.request = {smbus.address, smbus.command, static_cast<u8>(value & 7), smbus.data, port};
            smbus.pending = true; smbus.status |= 8;
            // Address/command/data bytes plus ACK bits; START/STOP allowance.
            const u32 type = value & 7;
            const u32 bytes = type == 0 ? 1 : type == 1 ? 2 : (smbus.address & 1)                   ? type + 2 : type + 1;
            const u64 start = now();
            smbus.address_at = start + 10 * smbus_bit_ticks; // START + address/ACK
            smbus.due = start + (bytes * 9 + 2) * smbus_bit_ticks;
            schedule_deadline(smbus.due);
            cpu.refresh_scheduler_deadline(); return true;
        }
        case 3: return width == 1 && value == 0;
        case 4: if (value > 255) return false; smbus.address = value; return true;
        case 5: return width == 1 && value == 0;
        case 6: smbus.data = width == 1 ? (smbus.data & 0xff00) | (value & 255) : value; return true;
        case 7: if (width != 1) return false; smbus.data = (smbus.data & 255) | ((value & 255) << 8); return true;
        case 8: if (width != 1) return false; smbus.command = value; return true;
        default: return false;
    }
}

void core::complete_smbus(u64 now) {
    if (!smbus.pending || now < smbus.due) return;
    const auto &r = smbus.request;
    const u8 slave = r.address >> 1;
    if (slave == 0x10 && r.type == 2) {
        u8 data = r.data;
        smc.tray_state = smc.tray_open ? SMC::core::tray_opened :
            ata.optical.present() ? SMC::core::tray_loaded : SMC::core::tray_empty;
        if (smc.transfer(r.address & 1, r.command, data)) {
            if (r.address & 1) smbus.data = (smbus.data & 0xff00) | data;
            smbus.pending = false; smbus.status = (smbus.status & ~8u) | 0x10;
            smbus.completed_at = now; ++smbus.transactions; update_smbus_interrupt();
            if (smc.tray_request != SMC::core::tray_operation::none) {
                move_tray(smc.tray_request == SMC::core::tray_operation::open);
                smc.tray_request = SMC::core::tray_operation::none;
            }
            return;
        }
    }
    if (slave == 0x45 && r.type == 2) {
        if (r.address & 1) smbus.data = (smbus.data & 0xff00) | encoder.registers[r.command];
        else encoder.registers[r.command] = r.data;
        smbus.pending = false; smbus.status = (smbus.status & ~8u) | 0x10;
        smbus.completed_at = now; ++smbus.transactions; update_smbus_interrupt(); return;
    }
    if (slave == 0x54) {
        u16 data = r.data;
        const auto result = eeprom.transfer(r.address & 1, r.type, r.command, data, smbus.address_at, smbus.due);
        publish_eeprom();
        if (result != eeprom_device::result::unavailable) {
            if ((r.address & 1) && result == eeprom_device::result::ack) smbus.data = data;
            smbus.pending = false;
            smbus.status = (smbus.status & ~8u) | (result == eeprom_device::result::ack ? 0x10 : 4);
            smbus.completed_at = now; ++smbus.transactions; update_smbus_interrupt(); return;
        }
    }
    // These components exist on this board.
    if (slave == 0x10 || slave == 0x4c || slave == 0x54) {
        std::printf("SMC-DIAG slave=%02x type=%u rw=%u cmd=%02x data=%02x port=%04x\n", slave, r.type, r.address & 1, r.command, r.data, r.port);
        fail(access_kind::device_transfer, r.port, 8 | r.type, 1); return;
    }
    smbus.pending = false; smbus.status = (smbus.status & ~8u) | 4; // absent slave: no ACK
    smbus.completed_at = now; ++smbus.transactions; update_smbus_interrupt();
}
}
