#pragma once

#include "helpers/int.h"
#include "component/floppy/pc_floppy.h"

namespace FDC82077 {

// AT floppy controller, ports 3F0-3F7. Sector data moves by DMA channel 2; IRQ6.
struct core {
    floppy::pc::DISC *media{};
    u8 dor{}; // digital output: bit2 !reset, bit3 dma/irq enable, bits4+ motors
    u8 fifo_in[16]{};
    u32 fifo_in_n{}, fifo_in_need{};
    u8 fifo_out[16]{};
    u32 fifo_out_n{}, fifo_out_pos{};
    u8 st0{}, cyl{};
    bool exec_pending{};
    u8 seek_busy{}; // MSR drive-busy bits while a RECAL/SEEK is in flight
    u8 srt{0x0D}; // SPECIFY step rate: 16 - SRT ms per step at 500 kbit/s
    bool irq_pending{};
    u8 sense_resets{}; // reset edge queues 4 SENSE-INT polls (one per drive)
    // geometry: 1.44M = 80 cyl, 2 heads, 18 sectors of 512
    static constexpr u32 SPT = 18, HEADS = 2, SECSZ = 512;

    void reset() {
        dor = 0;
        fifo_in_n = fifo_in_need = fifo_out_n = fifo_out_pos = 0;
        st0 = cyl = 0;
        seek_busy = 0;
        exec_pending = irq_pending = false;
        sense_resets = 0;
    }

    // Main status register: RQM (7). DIO (6) points the transfer at the host while result bytes
    // remain. BUSY (4) must span the whole command, from the first command byte through the last
    // result byte read: the BIOS polls it to decide the controller is idle before starting anything.
    [[nodiscard]] bool result_ready() const { return fifo_out_pos < fifo_out_n; }
    [[nodiscard]] u8 msr() const {
        const bool busy = result_ready() || exec_pending || fifo_in_n != 0;
        return static_cast<u8>(0x80 | (result_ready() ? 0x40 : 0) | (busy ? 0x10 : 0) | seek_busy);
    }

    [[nodiscard]] bool media_present() const { return media && media->present; }

    static u32 param_len(u8 cmd) { // parameter bytes after the opcode
        switch (cmd & 0x1F) {
            case 0x03: return 2; // SPECIFY
            case 0x04: return 1; // SENSE DRIVE STATUS
            case 0x07: return 1; // RECALIBRATE
            case 0x0F: return 2; // SEEK
            case 0x06: case 0x05: return 8; // READ/WRITE DATA
            case 0x0A: return 1; // READ ID
            case 0x0D: return 5; // FORMAT TRACK
            default: return 0; // SENSE INTERRUPT, VERSION, ...
        }
    }
};

} // namespace FDC82077
