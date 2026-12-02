#pragma once
#include <array>
#include <cstddef>

#include "helpers/int.h"

// The link between Xenos and its EDRAM daughter die, as the kernel trains it at boot
// (XENOS_GPU_PLAN.md, "The EDRAM link's training"; 1888: 0x80098670 and 0x80096500, libxenon's
// edram_init_state1 and edram_p2). Modelled as a healthy console answers: the daughter die's
// registers over their bus, and the GPU's side of the link, each chip and lane sampling with the
// pattern libxenon records from a console. No EDRAM storage is modelled here (the renderer's).
// Values are the CPU's numbers; the board converts its BAR's byte-swapped registers.
namespace XBOX360::XENOS {

struct edram {
    // The training's eye, one bit per phase: what each EDRAM chip (9) and GPU lane (6) samples at
    // each of its four phases. libxenon's edram_p2 debug blocks (edram.c), from a console: the chips'
// give the setting libxenon notes beside them (0x2FCB, with its older table).
    static constexpr std::array<u8, 9> CHIP_PATTERN{0x3, 0xd, 0x6, 0x1, 0x3, 0x1, 0xd, 0x2, 0x2};
    static constexpr std::array<u8, 6> LANE_PATTERN{0x3, 0x3, 0x6, 0x3, 0xc, 0x6};

    // The link's CRCs, as a healthy console computes them over the kernel's own test patterns (the
    // owner's decision, 2026-12-02: answered from the kernel's tables, as the CRC itself, its
    // polynomial and the drawn traffic have no source). 1888's kernel runs two tests, each checking
    // four CRCs from each EDRAM bank (registers 0x41, 0x1041) and each of the GPU's two (+0x3CA4,
    // +0x3CA8), against its tables "qualification" (0x80042820) and "validation" (0x80042890).
    struct crc_test {
        std::array<u32, 4> a, b; // bank 0 and the GPU's +0x3CA4; bank 1 and +0x3CA8
    };
    static constexpr crc_test QUALIFICATION{{0xebbcb7d0, 0xb7599e02, 0x0aea2a7a, 0x2cabd6b8},
                                            {0xe57c27be, 0x43fa90aa, 0x9d065f66, 0x360a6ad8}};
    static constexpr crc_test VALIDATION{{0xe401b0d5, 0x2c081b28, 0x586bd0a8, 0x95c9d7be},
                                         {0x3dce3042, 0x8ea433fc, 0x1a607013, 0x995102f9}};
    // The table's filler, in the slots the kernel does not compare.
    static constexpr u32 CRC_FILL = 0xa5a5a5a5;

    void reset();
    // BAR0 +0x3C00 and +0x3C40-0x3CB4 (index = offset / 4): `handled` false where the offset is not
    // the link's; false with `why` where the machine stops.
    bool mmio(u32 offset, bool writing, u32 &value, bool &handled, char *why, size_t why_size);

    // The daughter die's registers by their bus index.
    bool read_register(u32 index, u32 &value, char *why, size_t why_size);
    bool write_register(u32 index, u32 value, char *why, size_t why_size);

private:
    // The bus: the address last written to +0x3C40 (a write) or +0x3C44 (a read), and the data latch.
    u32 address{}, data{};
    bool writing{};
    // The daughter die: 0x4000, 0x4001, 0x000F, 0x100F, then 0x5000-0x500C.
    std::array<u32, 4> control{};
    std::array<bool, 4> control_written{};
    std::array<u32, 13> link{};
    std::array<bool, 13> link_written{};
    // Each CRC port reads as six slots in turn (bank 0, bank 1, +0x3CA4, +0x3CA8); the test whose
    // CRCs they hold.
    std::array<u32, 4> crc_slot{};
    const crc_test *test{&QUALIFICATION};
    u32 crc_read(u32 port);
    // The GPU's side: +0x3C00, then +0x3C54-0x3CB4 by dword.
    u32 timing{};
    std::array<u32, 25> gpu{};
    std::array<bool, 25> gpu_written{};
};

} // namespace XBOX360::XENOS
