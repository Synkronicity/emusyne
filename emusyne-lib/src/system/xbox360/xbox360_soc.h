#pragma once
#include <array>
#include <cstddef>

#include "helpers/int.h"

// The Xenon die's own registers, at physical 0x200_0000_0000 and up: configuration blocks the
// boot chain programs. XeLL's init_soc names four of them by number (soc_29 at 0x30000, soc_31 at
// 0x40000, soc_03 at 0x48000, soc_30 at 0x60000); the interrupt controller is at 0x50000. The
// boot ROM's RAM (0x10000) and the fuses (0x20000) sit in the same space and are the machine's.
//
// Nothing documents most of these registers. A register is added here when the boot code is seen
// to use it, with what is known about it; an access to any other stops the machine.
namespace XBOX360::SOC {

static constexpr u64 BASE = 0x20000000000ull;
static constexpr u64 END = 0x20000100000ull;

// Configuration registers known only as written and read back: they hold what is written, and
// writing one has no other effect modelled. No source gives their power-on values: one read
// before anything wrote it reads 0, and says so.
struct latched_register {
    u32 offset; // from 0x200_0000_0000
    const char *what;
    u64 reset;
};
static constexpr latched_register latched_registers[] = {
    // CB 8192 writes 2000000000000000h at its start and reads it back before going on.
    {0x30020, "soc_29 +0x20", 0},
    // CB 8192 writes 1FFh just after.
    {0x611a0, "soc_30 +0x11a0", 0},
    // CB 8192's SoC setup (CB+0x6928): writes only, none read back.
    {0x28028, "0x28000 +0x28", 0},
    {0x28048, "0x28000 +0x48", 0},
    {0x33000, "soc_29 +0x3000", 0},
    {0x33100, "soc_29 +0x3100", 0},
    {0x33200, "soc_29 +0x3200", 0},
    {0x33300, "soc_29 +0x3300", 0},
    // Written only where the PVR is below 0x710700 (an earlier CPU revision).
    {0x43000, "soc_31 +0x3000", 0},
    {0x43100, "soc_31 +0x3100", 0},
    {0x43200, "soc_31 +0x3200", 0},
    {0x43300, "soc_31 +0x3300", 0},
    {0x60430, "soc_30 +0x430", 0},
    {0x60530, "soc_30 +0x530", 0},
    {0x60630, "soc_30 +0x630", 0},
    {0x60808, "soc_30 +0x808", 0},
    {0x60820, "soc_30 +0x820", 0},
    {0x60830, "soc_30 +0x830", 0},
    {0x60b30, "soc_30 +0xb30", 0},
    {0x61060, "soc_30 +0x1060", 0},
    // The 4532 hypervisor's SoC setup (HV+0x3168), the sequence XeLL's init_soc repeats. Two masks
    // written whole, each all ones but one bit (bit 46, bit 41)...
    {0x43110, "soc_31 +0x3110", 0},
    {0x33110, "soc_29 +0x3110", 0},
    // ...and five read, merged into and written back, never written before.
    {0x60700, "soc_30 +0x700", 0},
    {0x60840, "soc_30 +0x840", 0},
    {0x40000, "soc_31 +0x0", 0},
    {0x48000, "soc_03 +0x0", 0},
    {0x30000, "soc_29 +0x0", 0},
    // The 4532 hypervisor's routine that holds every thread while the kernel changes power state
    // (HV+0x5B38, entered after the kernel stops the SMC's clock): thread 0 saves it, writes 0 and
    // reads it back, as it does the interrupt controller's five chip-source routes, and its partner
    // (HV+0x5E18) writes the saved value back.
    {0x611c8, "soc_30 +0x11c8", 0},
    // A clock change's set-up (HV+0x6244, as libxenon's xenon_set_speed): 0x60B58 bit 63 set,
    // soc_30 +0x1050 bit 33 cleared, +0x1060 bit 33 set, each read and merged into first.
    {0x60b58, "0x60000 +0xb58", 0},
    // The 1888 hypervisor's data address range call (HV 0x2710) sets range 0's or 1's SPRs (952-954
    // or 955-957), then writes its fifth argument here whole; it goes on only when that argument's
    // top byte has no bit or one to three set: a replacement way mask, inferred. No cache is modelled.
    {0x60300, "soc_30 +0x300 (an L2 replacement way mask, inferred)", 0},
    {0x61050, "soc_30 +0x1050", 0},
    // After a change to full speed (HV+0x64F4): all ones but bit 61, the bit CB 8192 sets at +0x20;
    // written only.
    {0x30010, "soc_29 +0x10", 0},
};
static constexpr size_t LATCHED_COUNT = sizeof latched_registers / sizeof latched_registers[0];

// The security engine's two key banks, 0x24000 and 0x25000. CB 8192 (CB+0x6f38) fills the first
// 0xA0 bytes of both with key material made from the random number source, at 0x250a8 and 0x250b0
// it writes in its setup, and at 0x250b8 it reads a marker it compares with 0F1E2D3C4B5A6978h
// (zero after power-on). They key the CPU's encryption and hashing of RAM, which this machine
// models as identity, as software cannot see it: the banks hold what is written and do nothing.
static constexpr u64 KEY_BANK_BASE[2] = {0x20000024000ull, 0x20000025000ull};
static constexpr u32 KEY_BANK_BYTES = 0x100;

// soc_30 +0x188, the CPU's power state (libxenon's xenon_power.c, documentation only: its
// xenon_set_speed and xenon_get_speed). Bits 0-2 the clock ratio (1 full, 2 two-thirds, 3 half, 4 a
// third: libxenon's XENON_SPEED_*), bits 8-13 the VID in use (the voltage the CPU asks of its
// regulator), bits 48-53 the chip's own (fused) VID. A write with bit 14 asks for the VID in bits
// 8-13; one with bit 3 asks for the ratio in bits 0-2, which the CPU changes with every thread
// stopped (libxenon puts the other threads to sleep, then sleeps itself; the 4532 hypervisor's
// HV+0x61C8 does the same). Each is signalled through the interrupt controller's chip source 2
// (+0x6020): its bit 0x2000 set when done, and the ratio change raising the vector routed there,
// which wakes the sleeping thread. Bit 15 is set after each (kept).
//
// The power-on value: a third of full speed (ratio 4), as Free60's Reset Glitch Hack page measures
// the CPU's clock at 66.6 MHz while a console boots and 200 MHz under the dashboard; the fused VID
// 0x2C and bits 56-61 0x38 from the one reading libxenon quotes, 382C00000000B001 (a console the
// kernel had already set to full speed, its VID 0x30); the VID in use the fused one (inferred: the
// kernel's delta is applied by software). Every field but the ratio is one console's.
static constexpr u64 CPU_POWER = 0x20000061188ull;
static constexpr u64 CPU_POWER_AT_POWER_ON = (0x38ull << 56) | (0x2cull << 48) | (0x2cull << 8) | 4;
static constexpr u64 CPU_POWER_RATIO = 0x7, CPU_POWER_RATIO_GO = 0x8, CPU_POWER_VID_GO = 0x4000;

struct core {
    u64 cpu_power{};
    // The ratio the CPU runs at, and a ratio asked for and not yet in effect (0: none).
    u32 cpu_ratio{}, cpu_ratio_pending{};
    // Set by a write that asked for a new VID: the machine signals it done (chip source 2).
    bool cpu_vid_changed{};
    std::array<u64, LATCHED_COUNT> latched{};
    std::array<bool, LATCHED_COUNT> written{};
    std::array<std::array<u64, KEY_BANK_BYTES / 8>, 2> key_banks{};
    // The machine's fuse lines, which some status registers report from.
    const std::array<u64, 12> *fuses{};
    // The random number source's state: a fixed seed, so every run sees the same numbers.
    u64 random_state{};

    void reset();
    // A doubleword access to the register at physical `address`; false where there is no register
    // known there.
    bool read(u64 address, u32 size, u64 &value);
    bool write(u64 address, u32 size, u64 value);

private:
    static int latched_index(u64 address);
    u64 *key_bank_slot(u64 address);
};

} // namespace XBOX360::SOC
