#include "xenos_shader_scan.h"

#include <algorithm>
#include <cstring>

#include "xenos_draw.h"
#include "xenos_ucode.h"

namespace XBOX360::XENOS {
namespace {
// The magics as a host reads them (little-endian), the stage's bit (the last byte's) aside.
constexpr u32 MAGIC = 0x00112a10, MAGIC_STAGE = 0x01000000;
constexpr u32 HEADER_BYTES = 0x24, MOST_VIRTUAL = 0x10000, MOST_PHYSICAL = 0x20000;

u32 word(const u8 *at) { return u32(at[0]) << 24 | u32(at[1]) << 16 | u32(at[2]) << 8 | at[3]; }
} // namespace

void shader_scan::look(const u8 *ram, u64 ram_bytes, u64 magic_at, std::vector<found_program> &out) {
    if (magic_at + HEADER_BYTES > ram_bytes) return;
    u8 header[HEADER_BYTES];
    std::memcpy(header, ram + magic_at, sizeof header);
    const bool pixel = !(header[3] & 1);
    const u32 virtual_bytes = word(header + 4), physical_bytes = word(header + 8), description = word(header + 0x18);
    if (virtual_bytes < HEADER_BYTES || virtual_bytes > MOST_VIRTUAL || physical_bytes < 12 || physical_bytes > MOST_PHYSICAL) return;
    if (description < HEADER_BYTES || description % 4 || description + 8 > virtual_bytes || magic_at + virtual_bytes > ram_bytes) return;
    const u32 offset = word(ram + magic_at + description), bytes = word(ram + magic_at + description + 4);
    if (!bytes || bytes % 12 || offset % 4 || offset > physical_bytes || bytes > physical_bytes - offset) return;
    ++containers;
    // Its physical part: where the object points, else right behind.
    const u32 pointer = magic_at >= 16 ? word(ram + magic_at - 16) : 0;
    // (The view at E0000000, that of 4 KB pages, begins at RAM's second page.)
    const u64 view = pointer >= 0xe0000000u ? 0x1000 : 0;
    const u64 places[2] = {pointer >= 0xa0000000u ? (pointer & 0x1fffffffu) + view : ~0ull, magic_at + virtual_bytes};
    for (const u64 place : places) {
        if (place > ram_bytes || physical_bytes > ram_bytes - place) continue;
        const u8 *code = ram + place + offset;
        found_program p{pixel, std::vector<u32>(bytes / 4)};
        if (description + 0x20 <= virtual_bytes) {
            const u8 *const says = ram + magic_at + description;
            p.program_control = word(says + 8), p.context_misc = word(says + 12), p.outputs = word(says + 0x1c) & 15;
        }
        for (size_t i = 0; i < p.words.size(); ++i) p.words[i] = word(code + 4 * i);
        const u64 hash = shader_hash(pixel, p.words);
        if (seen.contains(hash)) return;
        // Read again: a game still writing it leaves one that is neither the old nor the new.
        bool whole = !std::memcmp(header, ram + magic_at, sizeof header);
        for (size_t i = 0; whole && i < p.words.size(); ++i) whole = p.words[i] == word(code + 4 * i);
        UCODE::program parsed;
        char why[160];
        if (!whole || !UCODE::parse(p.words, pixel, parsed, why, sizeof why)) continue;
        seen.insert(hash);
        ++programs;
        out.push_back(std::move(p));
        return;
    }
}

bool shader_scan::step(const u8 *ram, u64 ram_bytes, u64 bytes, std::vector<found_program> &out) {
    if (!at) containers = programs = 0;
    const u64 end = std::min(ram_bytes & ~3ull, at + (bytes & ~3ull));
    constexpr u32 RUN = 256; // words looked at together: nearly every run has none
    while (at < end) {
        const u32 n = static_cast<u32>(std::min<u64>(RUN, (end - at) / 4));
        u32 words[RUN];
        std::memcpy(words, ram + at, size_t{n} * 4);
        u32 any = 0;
        for (u32 i = 0; i < n; ++i) any |= (words[i] & ~MAGIC_STAGE) == MAGIC;
        if (any)
            for (u32 i = 0; i < n; ++i)
                if ((words[i] & ~MAGIC_STAGE) == MAGIC) look(ram, ram_bytes, at + 4ull * i, out);
        at += 4ull * n;
    }
    if (at < (ram_bytes & ~3ull)) return false;
    at = 0;
    return true;
}

} // namespace XBOX360::XENOS
