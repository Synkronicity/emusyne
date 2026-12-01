#include <cstdio>

#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xbox360_gpu.h"

namespace XBOX360::GPU {
namespace {

// A channel's control register and its readback register.
constexpr u32 CONTROL[2] = {0x2028, 0x2128};
constexpr u32 READBACK[2] = {0x20a8, 0x21a8};
constexpr u32 COMMAND[2] = {0x202c, 0x212c};
constexpr u32 WRITE_DATA[2] = {0x2030, 0x2130};
// The second rank's addresses (inferred; see core::command).
constexpr u64 RANK_BIT = 1ull << 28;

int channel_of(const u32 (&offsets)[2], u32 offset) {
    return offset == offsets[0] ? 0 : offset == offsets[1] ? 1 : -1;
}

} // namespace

void core::reset() {
    regs.reset();
    loaded = {};
    has_loaded = {};
    channels = {};
    trace = test_env("XBOX360_MC_TRACE") != nullptr;
}

// The raw command path. CB 8192's RAM test (script routine 4218, eight bursts a call) writes nine
// words per channel to +0x2030 and then commands to +0x202C, both channels alike; routine 5126 then
// reads the patterns from RAM with the CPU.
//
// A command's bits 18-20 are WE#, CAS# and RAS#, active low, as DRAM's command table has them: CB's
// commands decode to activate (110), write (001), precharge (010, with bit 8 for all banks, as
// GDDR3 uses A8), refresh (100), mode register set (000) and no-op (111). Bits 0-12 are the row or
// column, bits 15-17 the bank. What bits 21-31 do is not known; nothing here uses them.
//
// A write takes nine queued words: the first is -1 on the channel to be written and 0 on the
// other (CB chooses by bit 7 of the address it is testing), then eight data words, a 32-byte burst.
// Where the burst lands is CB's own address encoding inverted (routine 4218): row = address bits
// 16-28; bank bits 0-2 = address bits 14, 11, 15; column bits 0-3 = address bits 3-6, 4-6 = 8-10,
// 7 = 12, 9 = 13; and address bit 7 the channel. CB reads the data back little-endian.
//
// The commands name no rank, and CB checks each pattern a second time at the same address plus
// half of RAM, the size it keeps in 0xE1040000 (routine 5175, steps 5213-5250: it adds the half
// and takes back the 0x800 its first pass advanced; on a Xenon always, as the flag that would skip
// it, SCRATCH_REG2 bit 1, is only ever cleared). So a raw write reaches both ranks, the rank is
// address bit 28 (256 MB each), and rows have 12 bits. All of this is inferred from that test; no
// document gives the controller's address mapping.
bool core::command(int ch, u32 value, char *why, size_t why_size) {
    const u32 kind = (value >> 18) & 7, address = value & 0x1fff, bank = (value >> 15) & 7;
    channel &c = channels[ch];
    if (trace) std::fprintf(stderr, "[xbox360 mc] channel %d command %08x\n", ch, value);
    switch (kind) {
        case 0b011: // activate: WE# and CAS# high, RAS# low
            c.open_row[bank] = address;
            c.row_open[bank] = true;
            return true;
        case 0b100: { // write: RAS# high
            if (c.queued.size() < 9) {
                std::snprintf(why, why_size, "memory channel %d: a raw write with %zu words queued, not 9", ch,
                              c.queued.size());
                return false;
            }
            if (!c.row_open[bank]) {
                std::snprintf(why, why_size, "memory channel %d: a raw write to bank %u with no row open", ch, bank);
                return false;
            }
            if (address & 0x1d00) {
                std::snprintf(why, why_size, "memory channel %d: a raw write to column %03x, whose bits 8, 10-12 "
                              "have no known place", ch, address);
                return false;
            }
            const u32 enable = c.queued.front();
            c.queued.pop_front();
            std::array<u32, 8> data{};
            for (auto &d : data) {
                d = c.queued.front();
                c.queued.pop_front();
            }
            if (enable == 0) return true;
            if (enable != 0xffffffffu) {
                std::snprintf(why, why_size, "memory channel %d: a raw write whose first word is %08x, not 0 or -1", ch,
                              enable);
                return false;
            }
            report_unmodelled("xbox360 Xenos GPU", "a raw memory write (address mapping inferred from CB's RAM test)");
            const u32 row = c.open_row[bank];
            if (row >= 0x1000) {
                std::snprintf(why, why_size, "memory channel %d: a raw write to row %x, past the 12 bits a rank's "
                              "rows are inferred to have", ch, row);
                return false;
            }
            const u64 physical = (static_cast<u64>(row) << 16) | ((bank & 1) << 14) | ((bank >> 1 & 1) << 11) |
                                 ((bank >> 2 & 1) << 15) | ((address & 0xf) << 3) | ((address >> 4 & 7) << 8) |
                                 ((address >> 7 & 1) << 12) | ((address >> 9 & 1) << 13) | (static_cast<u64>(ch) << 7);
            const u64 other_rank = physical | RANK_BIT;
            if (!ram || other_rank + 32 > ram_size) {
                std::snprintf(why, why_size, "memory channel %d: a raw write to %llx, outside RAM", ch,
                              static_cast<unsigned long long>(physical));
                return false;
            }
            if (trace) {
                std::fprintf(stderr, "[xbox360 mc]   writes 32 bytes at %llx and %llx:", static_cast<unsigned long long>(physical),
                             static_cast<unsigned long long>(other_rank));
                for (u32 d : data) std::fprintf(stderr, " %08x", d);
                std::fprintf(stderr, "\n");
            }
            for (const u64 at : {physical, other_rank})
                for (u32 i = 0; i < 8; ++i)
                    for (u32 b = 0; b < 4; ++b) ram[at + 4 * i + b] = static_cast<u8>(data[i] >> (8 * b));
            return true;
        }
        case 0b010: // precharge: WE# and RAS# low
            if (address & 0x100) c.row_open = {};
            else c.row_open[bank] = false;
            return true;
        case 0b001: report_unmodelled("xbox360 Xenos GPU", "raw memory command: refresh (no effect modelled)"); return true;
        case 0b000:
            report_unmodelled("xbox360 Xenos GPU", "raw memory command: mode register set (no effect modelled)", value);
            return true;
        case 0b111: return true; // no operation
        default:
            std::snprintf(why, why_size, "memory channel %d: raw command %08x (WE#/CAS#/RAS# %u%u%u) is not known", ch,
                          value, kind & 1, kind >> 1 & 1, kind >> 2 & 1);
            return false;
    }
}

// What CB 8192's script does (steps 744-817, called four times): it writes a setting such as
// FAF306h to both channels' control registers, then the same with its low three bits clear. For
// each channel it then writes 200h, 0 and 100h to the control register, reading the readback
// register after each, and rebuilds bits 8-9 and 12-23 of the setting from what it reads:
//   select 200h: readback bits 0-3 are the setting's bits 20-23;
//   select 0:    bits 0-3 are bits 16-19 inverted, bit 4 is bit 9;
//   select 100h: bits 0-3 are bits 12-15, bit 4 is bit 8.
// A mismatch retries, five times, then reports error 15159Ah. The register's behaviour is inferred
// from that check alone: the setting is loaded by a write whose low three bits are 6 (every
// setting CB writes ends 306h), and bits 8-9 of the control register choose what the readback
// shows. No document gives either.
bool core::read(u32 offset, u32 &value, char *why, size_t why_size) {
    const int ch = channel_of(READBACK, offset);
    if (ch < 0) return regs.read(offset, value, why, why_size);
    if (!has_loaded[ch]) {
        std::snprintf(why, why_size, "Xenos GPU +0x%x: memory channel %d read back before any setting is loaded",
                      offset, ch);
        return false;
    }
    u32 control{};
    if (!regs.peek(CONTROL[ch], control)) {
        std::snprintf(why, why_size, "Xenos GPU +0x%x: memory channel %d read back with no selection written", offset,
                      ch);
        return false;
    }
    const u32 setting = loaded[ch], select = (control >> 8) & 3;
    report_unmodelled("xbox360 Xenos GPU memory channel readback (inferred from CB's verify loop), by selection",
                      "+0x20A8/+0x21A8", select);
    switch (select) {
        case 2: value = (setting >> 20) & 0xf; break;
        case 0: value = (~setting >> 16 & 0xf) | ((setting >> 9 & 1) << 4); break;
        case 1: value = (setting >> 12 & 0xf) | ((setting >> 8 & 1) << 4); break;
        // CB reads it with selection 3 only to flush its writes (steps 751 and 756).
        default: value = 0; break;
    }
    if (trace)
        std::fprintf(stderr, "[xbox360 mc] channel %d readback, setting %08x selection %u: %02x\n", ch, setting, select,
                     value);
    return true;
}

bool core::write(u32 offset, u32 value, char *why, size_t why_size) {
    if (const int ch = channel_of(CONTROL, offset); ch >= 0 && trace)
        std::fprintf(stderr, "[xbox360 mc] channel %d control %08x\n", ch, value);
    if (const int ch = channel_of(CONTROL, offset); ch >= 0 && (value & 7) == 6) {
        loaded[ch] = value;
        has_loaded[ch] = true;
    }
    if (const int ch = channel_of(WRITE_DATA, offset); ch >= 0) {
        if (channels[ch].queued.size() >= 64) {
            std::snprintf(why, why_size, "memory channel %d: more than 64 words queued at +0x%x", ch, offset);
            return false;
        }
        channels[ch].queued.push_back(value);
    }
    if (const int ch = channel_of(COMMAND, offset); ch >= 0 && !command(ch, value, why, why_size)) return false;
    return regs.write(offset, value, why, why_size);
}

} // namespace XBOX360::GPU
