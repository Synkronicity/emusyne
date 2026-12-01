#pragma once
#include "helpers/int.h"

// A Serial ATA port's status and control registers (the SCRs), as a SATA controller shows them to its
// host: SStatus, SError, SControl and SActive, in that order, a dword each. Serial ATA 1.0a defines
// them; AHCI 1.3 (3.3.10-3.3.13) carries the same fields per port as PxSSTS, PxSERR, PxSCTL, PxSACT.
//
// SStatus: DET (bits 0-3) 0 no device, 1 device seen but no communication, 3 device present and
// communication established, 4 the interface offline; SPD (4-7) the negotiated speed, 1 for Gen1
// (1.5 Gb/s); IPM (8-11) the power state, 1 active. SControl: DET 0 no action, 1 hold the interface in
// reset (COMRESET), 4 take it offline; SPD and IPM limits. SError: each bit cleared by writing 1.
//
// The link here comes up at once: with SControl's DET 0 and a device attached, SStatus reads 0x113.
// Speed negotiation and power states are not modelled.
namespace ATA {

struct sata_link {
    u32 serror{}, scontrol{}, sactive{};
    bool device_attached{};

    void reset() { serror = scontrol = sactive = 0; }

    u32 sstatus() const {
        switch (scontrol & 0xf) {
            case 0: return device_attached ? 0x113u : 0u;
            case 1: return device_attached ? 1u : 0u;
            case 4: return 4u;
            default: return 0u;
        }
    }

    // index 0-3: SStatus, SError, SControl, SActive.
    u32 read(u32 index) const {
        switch (index) {
            case 0: return sstatus();
            case 1: return serror;
            case 2: return scontrol;
            default: return sactive;
        }
    }

    void write(u32 index, u32 value) {
        switch (index) {
            case 0: return; // read-only
            case 1: serror &= ~value; return;
            case 2: scontrol = value; return;
            default: sactive = value; return;
        }
    }
};

} // namespace ATA
