#include "helpers/report_unmodelled.h"
#include "xbox360_soc.h"

namespace XBOX360::SOC {

static constexpr u64 RANDOM_SEED = 0x5853a3c0de0360ull;

void core::reset() {
    for (size_t i = 0; i < LATCHED_COUNT; ++i) latched[i] = latched_registers[i].reset;
    written.fill(false);
    for (auto &bank : key_banks) bank.fill(0);
    random_state = RANDOM_SEED;
    cpu_power = CPU_POWER_AT_POWER_ON;
    cpu_ratio = static_cast<u32>(CPU_POWER_AT_POWER_ON & CPU_POWER_RATIO);
    cpu_ratio_pending = 0;
    cpu_vid_changed = false;
}

u64 *core::key_bank_slot(u64 address) {
    for (u32 b = 0; b < 2; ++b)
        if (address >= KEY_BANK_BASE[b] && address < KEY_BANK_BASE[b] + KEY_BANK_BYTES && !(address & 7))
            return &key_banks[b][(address - KEY_BANK_BASE[b]) / 8];
    return nullptr;
}

// 0x26000: a random number source, as CB 8192 uses it (CB+0x6e88): it reads +0 until the top bit is
// clear, then a 64-bit sample at +8, discards three, keeps samples with 26 to 38 bits set, and
// mixes in the time base. What it is is inferred from that use. The console's numbers are random;
// these come from splitmix64, so runs repeat.
static constexpr u64 RANDOM_STATUS = 0x20000026000ull;
static constexpr u64 RANDOM_DATA = 0x20000026008ull;

static u64 splitmix64(u64 &state) {
    u64 z = (state += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

int core::latched_index(u64 address) {
    const u64 offset = address - 0x20000000000ull;
    for (size_t i = 0; i < LATCHED_COUNT; ++i)
        if (latched_registers[i].offset == offset) return static_cast<int>(i);
    return -1;
}

// soc_30 +0x1000, read-only status. Bit 61 reports whether any of fuse line 0's low 56 bits are
// burned: CB 8192 (CB+0x6b18) compares it with that and panics (9Ch) where they disagree. Inferred
// from that check alone; the register's other bits read as zero until something needs them.
static constexpr u64 FUSE_STATUS = 0x20000061000ull;

// The boot code reaches these registers with doubleword accesses only; any other width is
// unexplained and stops the machine.
bool core::read(u64 address, u32 size, u64 &value) {
    if (address == CPU_POWER && size == 8) {
        value = cpu_power;
        return true;
    }
    if (address == FUSE_STATUS && size == 8 && fuses) {
        value = ((*fuses)[0] & 0x00ffffffffffffffull) ? (1ull << 61) : 0;
        return true;
    }
    if (address == RANDOM_STATUS && size == 8) {
        value = 0; // always a sample ready
        return true;
    }
    if (address == RANDOM_DATA && size == 8) {
        report_unmodelled("xbox360 SoC", "the random number source: fixed-seed splitmix64 in its place");
        value = splitmix64(random_state);
        return true;
    }
    if (u64 *slot = key_bank_slot(address); slot && size == 8) {
        value = *slot;
        return true;
    }
    const int i = latched_index(address);
    if (i < 0 || size != 8) return false;
    if (!written[i])
        report_unmodelled("xbox360 SoC register read before written: its power-on value has no source, reads 0",
                          latched_registers[i].what);
    value = latched[i];
    return true;
}

bool core::write(u64 address, u32 size, u64 value) {
    if (address == CPU_POWER && size == 8) {
        const u64 before = cpu_power;
        cpu_power = value;
        if (value & CPU_POWER_VID_GO) {
            report_unmodelled("xbox360 SoC", "CPU power: a VID asked for, settled at once (no regulator modelled)", (value >> 8) & 0x3f);
            cpu_vid_changed = true;
        }
        if ((value & CPU_POWER_RATIO_GO) && (value & CPU_POWER_RATIO) != cpu_ratio) {
            if (!(value & CPU_POWER_RATIO)) return false;
            report_unmodelled("xbox360 SoC", "CPU power: a clock ratio asked for, in effect once every thread has stopped; "
                                             "instruction timing is not scaled by it", value & CPU_POWER_RATIO);
            cpu_ratio_pending = static_cast<u32>(value & CPU_POWER_RATIO);
        } else if ((value & ~before) & 0x8000) {
            report_unmodelled("xbox360 SoC", "CPU power: bit 15 set after a change: kept");
        }
        return true;
    }
    if (u64 *slot = key_bank_slot(address); slot && size == 8) {
        report_unmodelled("xbox360 SoC", "a key bank written (by its offset): kept, RAM encryption and hashing are identity",
                          address < KEY_BANK_BASE[1] ? KEY_BANK_BASE[0] - BASE : KEY_BANK_BASE[1] - BASE);
        *slot = value;
        return true;
    }
    const int i = latched_index(address);
    if (i < 0 || size != 8) return false;
    report_unmodelled("xbox360 SoC register written: kept, no effect modelled", latched_registers[i].what, value);
    latched[i] = value;
    written[i] = true;
    return true;
}

} // namespace XBOX360::SOC
