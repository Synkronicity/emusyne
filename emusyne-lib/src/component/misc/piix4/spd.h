#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace PIIX4 {

// 168-pin, 64-bit non-ECC PC100 SDR SDRAM DIMM. The 8/16/32-MiB geometries are Intel's
// unbuffered DIMM configurations 1/3/4; 64/128 MiB use 64-MiB ranks as configurations 9/10.
// Timing values follow Intel's PC SDRAM SPD rev. 1.2B example.
// https://cdn.hackaday.io/files/10119432931296/Spdsd12b.pdf
// https://www.ele.uva.es/~jesman/BigSeti/ftp/Perifericos/Memoria/SDRAM/unb_001.pdf
[[nodiscard]] inline std::array<std::uint8_t, 256> make_sdr_spd(
    std::uint32_t module_mebibytes) noexcept {
    std::array<std::uint8_t, 256> b{};
    if (module_mebibytes != 8 && module_mebibytes != 16 &&
        module_mebibytes != 32 && module_mebibytes != 64 &&
        module_mebibytes != 128) return b;
    const bool small = module_mebibytes <= 32;
    const bool two_ranks = module_mebibytes == 32 || module_mebibytes == 128;
    b[0] = 0x80; // bytes used by module manufacturer
    b[1] = 0x08; // 256-byte SPD EEPROM
    b[2] = 0x04; // SDR SDRAM
    b[3] = small ? 0x0b : 0x0c; // 11 or 12 row address bits
    b[4] = module_mebibytes == 8 ? 0x08 : 0x09; // 8 or 9 column bits
    b[5] = two_ranks ? 2 : 1; // physical module ranks
    b[6] = 0x40; // 64-bit data width
    b[8] = 0x01; // LVTTL
    b[9] = 0xa0; // 10.0 ns tCK at CL3: PC100
    b[10] = 0x60; // 6.0 ns clock-to-data
    b[12] = 0x80; // self-refresh, normal 15.625 us period
    b[13] = module_mebibytes == 8 ? 0x10 : 0x08; // x16 or x8 SDRAMs
    b[15] = 0x01; // one-clock back-to-back columns
    b[16] = 0x8f; // burst lengths 1/2/4/8 and full page
    b[17] = small ? 0x02 : 0x04; // two or four internal banks
    b[18] = 0x06; // CL2 and CL3
    b[19] = 0x01; // CS latency 0
    b[20] = 0x01; // write latency 0
    b[22] = 0x0e; // auto-precharge, precharge-all, write1/read bursts
    b[23] = 0xa0; // 10 ns tCK at CL2
    b[24] = 0x60; // 6 ns clock-to-data at CL2
    b[27] = 0x14; // tRP 20 ns
    b[28] = 0x0f; // tRRD 15 ns
    b[29] = 0x14; // tRCD 20 ns
    b[30] = 0x32; // tRAS 50 ns
    b[31] = module_mebibytes == 8 ? 0x02 :
            small ? 0x04 : 0x10; // 8/16/64 MiB per rank
    b[32] = 0x20; // address/command setup 2 ns
    b[33] = 0x10; // address/command hold 1 ns
    b[34] = 0x20; // data setup 2 ns
    b[35] = 0x10; // data hold 1 ns
    b[62] = 0x12; // SPD rev 1.2
    std::uint32_t checksum = 0;
    for (std::size_t i = 0; i != 63; ++i) checksum += b[i];
    b[63] = static_cast<std::uint8_t>(checksum);
    b[126] = 0x64; // Intel PC100 compatible
    b[127] = static_cast<std::uint8_t>(
        (two_ranks ? 0xf0 : 0xa0) | 0x06); // CLK wires, CL2/3
    return b;
}

} // namespace PIIX4
