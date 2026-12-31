#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xbox360_sata.h"
#include <cstdlib>

namespace XBOX360::SATA {

port::port(const char *port_name, bool optical_drive) : name(port_name) {
    if (optical_drive) {
        // The console's DVD drive is always there; a disc goes in through xbox360_dvd.cpp.
        drive.endpoint = ATA::core::endpoint_kind::packet;
        drive.cd = &optical;
        optical.is_cdrom = optical.read_only = true;
        optical.block_size = 2048;
        optical.ident = SCSI::personality::xbox360;
        link.device_attached = true;
        drive.trace_packets = test_env("XBOX360_DVD_TRACE") != nullptr;
    } else {
        // No hard disk image is attached yet: the port shows no device.
        drive.endpoint = ATA::core::endpoint_kind::disk;
        link.device_attached = false;
    }
    drive.dma_supported = true;
}

void port::reset() {
    drive.reset();
    link.reset();
    dma.reset();
    irq_seen = false;
}

bool port::irq_rose() {
    // Device control's nIEN (bit 1) holds the drive's INTRQ off the line (ATA).
    const bool level = drive.irq && !(drive.devctl & 0x02);
    dma.note_irq(level);
    const bool rose = level && !irq_seen;
    irq_seen = level;
    return rose;
}

bool port::read(u32 bar, u32 offset, u32 size, u64 &value, const char *&why) {
    value = 0;
    if (bar == 1) {
        if (offset >= 8) {
            why = "the bus master's registers end at 8";
            return false;
        }
        for (u32 i = 0; i < size && offset + i < 8; ++i) value |= static_cast<u64>(dma.read8(offset + i)) << (8 * i);
        return true;
    }
    if (offset == 0 && (size == 2 || size == 4)) {
        if (!link.device_attached) {
            why = "the data register of a port with no device";
            return false;
        }
        for (u32 i = 0; i < size / 2; ++i) value |= static_cast<u64>(drive.read_data16()) << (16 * i);
        if (drive.pending_next) drive.next_sector_ready(); // no timing: the next sector is there at once
        return true;
    }
    if (offset >= 1 && offset <= 7 && size == 1) {
        // What an empty port's task file reads has no source (SStatus says there is no device).
        if (!link.device_attached) {
            why = "a task-file read on a port with no device, which no source describes";
            return false;
        }
        value = drive.read_reg(static_cast<u8>(offset));
        return true;
    }
    if (offset == 0xa && size == 1) {
        // The alternate status: the status without the read's side effect (the interrupt stays).
        if (!link.device_attached) {
            why = "the alternate status of a port with no device, which no source describes";
            return false;
        }
        value = drive.status;
        return true;
    }
    if (offset >= 0x10 && offset < 0x20 && size == 4 && !(offset & 3)) {
        value = link.read((offset - 0x10) / 4);
        return true;
    }
    why = "a SATA register not modelled";
    return false;
}

bool port::write(u32 bar, u32 offset, u32 size, u64 value, const char *&why) {
    if (bar == 1) {
        if (offset >= 8) {
            why = "the bus master's registers end at 8";
            return false;
        }
        for (u32 i = 0; i < size && offset + i < 8; ++i) dma.write8(offset + i, static_cast<u8>(value >> (8 * i)));
        return true;
    }
    if (offset == 0 && (size == 2 || size == 4)) {
        if (!link.device_attached) {
            why = "the data register of a port with no device";
            return false;
        }
        for (u32 i = 0; i < size / 2; ++i) drive.write_data16(static_cast<u16>(value >> (16 * i)));
        if (drive.pending_next) drive.next_sector_ready();
        return true;
    }
    if (offset >= 1 && offset <= 7 && size == 1) {
        if (!link.device_attached) {
            why = "a task-file write on a port with no device, which no source describes";
            return false;
        }
        drive.write_reg(static_cast<u8>(offset), static_cast<u8>(value));
        return true;
    }
    if (offset == 0xa && size == 1) {
        // Device control: SRST (bit 2) and nIEN (bit 1). On a port with no device it is kept in the
        // shadow register (an empty port's drive shows no signature after the reset).
        if (!link.device_attached)
            report_unmodelled("xbox360 SATA", "device control written on a port with no device: kept", static_cast<u32>(value));
        drive.write_devctl(static_cast<u8>(value));
        return true;
    }
    if (offset >= 0x10 && offset < 0x20 && size == 4 && !(offset & 3)) {
        link.write((offset - 0x10) / 4, static_cast<u32>(value));
        return true;
    }
    why = "a SATA register not modelled";
    return false;
}

void port::run_dma(const ATA::bus_master::memory &mem) {
    if (dma.transfer(drive, mem) == ATA::bus_master::outcome::error)
        report_unmodelled("xbox360 SATA", "a DMA transfer refused (a bad PRD table, direction or address)");
}

} // namespace XBOX360::SATA
