#pragma once

#include "helpers/int.h"

namespace PC {

// Decoded PIT, port61h, RTC, and PS/2 KBC read accesses take eight clocks of
// the 8 1/3 MHz ISA domain. Port61h includes the BIOS refresh-bit delay loop.
// KBC writes have no extra wait; RTC upper ports exist only when decoded.
// Delay ports use a 1/3 us transaction.
//
// A word/dword to the byte-wide PIT decomposes into byte accesses. EBh/EDh
// are unclaimed delay transactions, and OUT 84h is the AT delay-port alias.
// cmos_decode bit0: 70/71 lower bank; bit1: 72/73 upper bank or lower alias.
//
// The IDE channel's programmed PIO cycle, PIIX IDETIM: a data-port access, read or write,
// takes one cycle per 16-bit transfer, two for a dword.
[[nodiscard]] inline u64 port_wait_cpu_cycles(u16 port, u8 width, bool write,
                                             u64 cpu_hz, u8 cmos_decode,
                                             bool controller_read_waits = true,
                                             u32 ide_data_cycle_ns = 0) {
    if (port == 0xeb || port == 0xed || (write && port == 0x84))
        return (cpu_hz + 2'999'999) / 3'000'000;
    if (ide_data_cycle_ns && (port == 0x1f0 || port == 0x170)) {
        const u64 ns = u64{ide_data_cycle_ns} * (width == 4 ? 2 : 1);
        return (cpu_hz * ns + 999'999'999) / 1'000'000'000;
    }
    // IDE taskfile/status/alternate-status reads take one programmed register cycle plus PCI
    // overhead (~250 ns); 16-bit data reads use the faster PIO data timing (~150 ns); VGA I/O
    // reads are one PCI I/O read (~300 ns).
    if (!write && controller_read_waits) {
        const auto ns = [cpu_hz](u64 nanoseconds) {
            return (cpu_hz * nanoseconds + 999'999'999) / 1'000'000'000;
        };
        if (port == 0x1f0 || port == 0x170) return ns(150);
        if ((port > 0x1f0 && port <= 0x1f7) || (port > 0x170 && port <= 0x177) ||
            port == 0x3f6 || port == 0x376)
            return ns(250);
        if (port >= 0x3b0 && port <= 0x3df) return ns(300);
    }
    const u32 end = static_cast<u32>(port) + width;
    u32 legacy_bytes = port <= 0x61 && end > 0x61;
    if (!write) {
        legacy_bytes += port <= 0x60 && end > 0x60;
        legacy_bytes += port <= 0x64 && end > 0x64;
    }
    if ((cmos_decode & 1) && port < 0x72 && end > 0x70) {
        const u32 first = port < 0x70 ? 0x70 : port;
        const u32 last = end > 0x72 ? 0x72 : end;
        legacy_bytes += last - first;
    }
    if ((cmos_decode & 2) && port < 0x74 && end > 0x72) {
        const u32 first = port < 0x72 ? 0x72 : port;
        const u32 last = end > 0x74 ? 0x74 : end;
        legacy_bytes += last - first;
    }
    if (port <= 0x43 && end > 0x40) {
        const u32 first = port < 0x40 ? 0x40 : port;
        const u32 last = end > 0x44 ? 0x44 : end;
        legacy_bytes += last - first;
    }
    if (!legacy_bytes) return 0;
    // Eight ISA clocks = 24 clocks at 25 MHz.
    return (cpu_hz * (24u * legacy_bytes) + 24'999'999) / 25'000'000;
}

} // namespace PC
