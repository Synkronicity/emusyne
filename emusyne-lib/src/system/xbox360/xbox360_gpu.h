#pragma once
#include <array>
#include <vector>
#include <cstddef>
#include <deque>

#include "helpers/int.h"
#include "xbox360_bar_registers.h"
#include "xenos_cp.h"
#include "xenos_edram.h"

// Xenos's registers behind PCI 0:2.0's BAR0 (CB: 0xE4000000). Most are kept as written (see
// xbox360_bar_registers.h). The memory controller's readback is modelled: CB 8192's board-init script
// trains the two memory channels, whose registers sit at +0x2000 and +0x2100, checks each setting
// it loads by reading it back, and tests RAM by writing patterns through the channels' raw command
// path and reading them with the CPU. Both are modelled as that use shows them.
namespace XBOX360::GPU {

struct core {
    BAR::block regs{BAR::xenos_gpu()};
    // Per channel, the setting last loaded through its control register (+0x2028 / +0x2128).
    std::array<u32, 2> loaded{};
    std::array<bool, 2> has_loaded{};

    // The raw command path, per channel: words queued at +0x2030 for the next writes, and each
    // bank's open row.
    struct channel {
        std::deque<u32> queued{};
        std::array<u32, 8> open_row{};
        std::array<bool, 8> row_open{};
        // Per chip group (command bits 13 and 14, active-low selects): driving its ID on DQ.
        std::array<bool, 2> id_out{};
    };
    std::array<channel, 2> channels{};
    // RAM, which the channels' writes reach.
    u8 *ram{};
    u64 ram_size{};
    // XBOX360_MC_TRACE set: every raw command printed.
    bool trace{};
    // +0xE0, whose role has no source. Register values, little-endian (the CPU sees them swapped):
    // libxenon's xenos_init_phase0 and the 4532 kernel (0x80109610) write 0x00000010 (0x10000000
    // as the CPU stores it); libxenon's Xe_pReset then requires it to read 0x10000000 (0x10 to the
    // CPU, "value after reset not ok" otherwise), and the kernel (0x80109604) skips that write
    // where it reads so already, a warm start. Modelled as that use shows: reads 0 at power-on (a
    // cold start: inferred), and the write makes it read 0x10000000. Any other write stops.
    static constexpr u32 E0_WRITE = 0x00000010, E0_AFTER = 0x10000000;
    u32 e0{};
    // XDVO_REGISTER_INDEX (+0x7950) and _DATA (+0x7954), the Xenon emulator's names: the GPU's
    // own path to the ANA's registers. libxenon's xenos_ana_write and the 1888 kernel (0x8009D0C4)
    // write the index, then the data, and wait while the index still reads the address. Each
    // transfer is done at once; what the index then reads has no source (the owner's decision,
    // pending): 0xFF, an address neither the kernel's tables nor libxenon's use (both write ANA
    // register 0 this way too, so 0 would never read done). The register reaches the ANA the SMC's
    // I2C reaches too (ana_write, the board's).
    static constexpr u32 XDVO_INDEX = 0x7950, XDVO_DATA = 0x7954, XDVO_DONE = 0xff;
    bool xdvo_done{};
    u32 xdvo_index{};
    void (*ana_write)(void *machine, u32 reg, u32 value){};
    // The command processor's microcode RAMs (the Xenon emulator's register names, documentation
    // only): the PFP's at +0x117C (address) and +0x1180 (data), 288 words; the ME's at +0x7E0
    // (write address), +0x7E4 (read address) and +0x7E8 (data), 2304 words. Each data access moves
    // its address on by one. The 4532 kernel (0x800AB9F8) loads both, a word at a time, and reads
    // each back whole, discarding what it reads. Nothing runs the microcode.
    static constexpr u32 PFP_WORDS = 288, ME_WORDS = 2304;
    std::vector<u32> pfp_ucode = std::vector<u32>(PFP_WORDS), me_ucode = std::vector<u32>(ME_WORDS);
    u32 pfp_addr{}, me_waddr{}, me_raddr{};

    // The display controller (D1, AMD's AVIVO layout as the 1888 kernel uses it, 0x80093F28 and
    // 0x80094068): no scan-out is modelled. Its line counter (+0x6530, read as the kernel's vertical
    // blank wait, 0x80093F00, reads it) is derived from where the machine's time falls in its frame:
    // frame_cycles long, lines from the programmed vertical total (+0x6010, the line count less one;
    // NTSC's 525 in the kernel's boot mode 0).
    u64 frame_cycles{};
    // The display controller's block, +0x6000-0x65FF: kept as written, and every register reads 0
    // until written (the owner's decision, 2026-12-02: no source gives their power-on values; where
    // the code wants another, adjust that register). Each first such read is reported.
    static constexpr u32 DISPLAY_BASE = 0x6000, DISPLAY_END = 0x6600;
    std::array<u32, (DISPLAY_END - DISPLAY_BASE) / 4> display{};
    std::array<bool, (DISPLAY_END - DISPLAY_BASE) / 4> display_written{};

    // The command processor (xenos_cp.h): its registers in BAR0 go to it, and its writes to the
    // display block come back here (board_register).
    XENOS::core cp;
    // The EDRAM link (xenos_edram.h): BAR0 +0x3C00 and +0x3C40-0x3CB4.
    XENOS::edram link;
    // RAM for the command processor, once the board has it.
    void connect(u8 *memory, u64 bytes);
    // The board's graphics interrupt (the Xenos bridge's routing and the interrupt controller), for
    // the CP's INTERRUPT packets: kept across resets.
    void *machine{};
    bool (*interrupt)(void *machine, u32 cpu_mask, char *why, size_t why_size){};
    // A held ring tried again, and the display's vertical blank: each millisecond.
    bool tick(u64 now, char *why, size_t why_size);
    // The display's vertical blank interrupt (AVIVO's names, AMD's register documentation):
    // D1MODE_VBLANK_STATUS (+0x6534) bit 0 set at each frame's start, acknowledged by writing its
    // bit 4; the summary at +0x6544 bit 0; D1MODE_INT_MASK (+0x6540) bit 0 raises the graphics
    // interrupt (the board's, `graphics_interrupt`).
    static constexpr u32 VBLANK_STATUS = 0x6534, VLINE_STATUS = 0x653c, INT_MASK = 0x6540, INT_STATUS = 0x6544;
    bool vblank_occurred{};
    u64 vblank_frame{};
    bool (*graphics_interrupt)(void *machine, char *why, size_t why_size){};
    // The machine's time at the latest access or tick: for the command processor's reads of the
    // display's line counter.
    u64 clock{};

    void reset();
    // now: the machine's cycle count, for the display's line counter.
    bool read(u32 offset, u32 &value, u64 now, char *why, size_t why_size);
    bool write(u32 offset, u32 value, char *why, size_t why_size);

private:
    bool command(int ch, u32 value, char *why, size_t why_size);
    // A display register by the command processor (its value the CPU's number): `handled` false
    // where the index is not the display block's.
    bool display_access(u32 index, bool writing, u32 &value, bool &handled, char *why, size_t why_size);
};

} // namespace XBOX360::GPU
