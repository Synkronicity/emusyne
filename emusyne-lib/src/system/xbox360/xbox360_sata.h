#pragma once
#include "component/misc/ata/ata.h"
#include "component/misc/ata/bus_master.h"
#include "component/misc/ata/sata_link.h"
#include "component/scsi/scsi_device.h"
#include "helpers/int.h"

// The southbridge's two SATA controllers, one device each: the DVD drive (PCI 1:1.0, BAR0 0xEA001200)
// and the hard disk (1:2.0, BAR0 0xEA001300). Each is a legacy-mode SATA port built from the shared
// ATA parts: an ATA::core for the device's task file (the DVD drive a packet device over a
// SCSI::device), an ATA::sata_link for the SATA status and control registers, an ATA::bus_master for
// DMA.
//
// BAR0: the task file at 0x00-0x07 (libxenon's diskio/ata.c: data at 0, read a dword at a time,
// error/features 1, sector count 2, LBA 3-5, device 6, status/command 7), the control block's one
// register at 0x0A (alternate status read, device control written: the Xenon emulator's
// Core/PCI/SATA.h, "In the Xenon ATA Controller ALTStatus/DevControl is at 0xA"; the 4532 kernel
// writes it, 0x80108D1C), the SCRs at 0x10-0x1F
// (SStatus, SError, SControl, SActive: the Xenon emulator's names, the Serial ATA layout). BAR1: the
// bus master (libxenon: command 0, status 2, PRD table 4). Registers are little-endian. Anything else
// stops the machine.
namespace XBOX360::SATA {

struct port {
    explicit port(const char *port_name, bool optical_drive);
    port(const port &) = delete;
    port &operator=(const port &) = delete;

    const char *name;
    ATA::core drive{};
    SCSI::device optical{};
    ATA::sata_link link{};
    ATA::bus_master dma{};
    // The drive's interrupt line as last seen, for its edges.
    bool irq_seen{};

    void reset();
    // An access at `offset` in BAR `bar` (0 or 1). False with `why` set where it is not modelled.
    bool read(u32 bar, u32 offset, u32 size, u64 &value, const char *&why);
    bool write(u32 bar, u32 offset, u32 size, u64 value, const char *&why);
    // Runs a DMA transfer the drive and the engine are both ready for.
    void run_dma(const ATA::bus_master::memory &mem);
    // True once when the drive's interrupt line rises.
    bool irq_rose();
};

} // namespace XBOX360::SATA
