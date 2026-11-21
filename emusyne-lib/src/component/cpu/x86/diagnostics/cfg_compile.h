#pragma once

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <utility>
#include <vector>

#include "helpers/int.h"

namespace X86::cfg_diagnostic {

inline void hex_bytes(FILE *stream, const uint8_t *bytes, size_t size) {
    constexpr char hex[] = "0123456789abcdef";
    std::array<char, 4096> buffer;
    while (size) {
        const size_t count = std::min(size, buffer.size() / 2);
        for (size_t n = 0; n < count; ++n) {
            buffer[2 * n] = hex[bytes[n] >> 4];
            buffer[2 * n + 1] = hex[bytes[n] & 15];
        }
        std::fwrite(buffer.data(), 1, count * 2, stream);
        bytes += count;
        size -= count;
    }
}

template<class PcAt>
bool contains(const std::vector<uint32_t> &targets, uint32_t entry, size_t count, PcAt pc_at) {
    if (targets.empty()) return false;
    if (std::find(targets.begin(), targets.end(), entry) != targets.end()) return true;
    for (size_t n = 0; n < count; ++n)
        if (std::find(targets.begin(), targets.end(), pc_at(n)) != targets.end()) return true;
    return false;
}

enum class detail { cells, mir, machine, compiler_passes };
struct config {
    std::vector<uint32_t> pcs;
    std::optional<std::pair<uint32_t, uint32_t>> entry_range;
    bool all_blocks{};
    u32 limit{24};
    detail output{detail::cells};

    [[nodiscard]] bool enabled() const {
        return limit && (all_blocks || !pcs.empty() ||
            (entry_range && entry_range->first < entry_range->second));
    }
};
enum class stage : u32 { construction, compiled, installed };
class session {
public:
    explicit session(config settings) : options(std::move(settings)) {}
    const config options;

    template<class PcAt>
    bool matches(uint32_t entry, size_t count, PcAt pc_at) const {
        return options.all_blocks ||
            (options.entry_range && entry >= options.entry_range->first &&
             entry < options.entry_range->second) ||
            contains(options.pcs, entry, count, pc_at);
    }

    bool take(stage phase) {
        auto &used = counts[static_cast<u32>(phase)];
        u32 n = used.load(std::memory_order_relaxed);
        while (n < options.limit) {
            if (used.compare_exchange_weak(n, n + 1, std::memory_order_relaxed)) return true;
        }
        return false;
    }
private:
    std::array<std::atomic<u32>, 3> counts{};
};

template<class Cell>
void cell(uint32_t index, uint32_t pc, uint32_t block, const Cell &c) {
    std::fprintf(stderr,
        "[x86-cfg-cell] n=%u pc=%08x bb=%u op=%02x/%02x modrm=%02x len=%u "
        "imm=%08x cyc=%u osz=%u asz=%u rep=%02x lock=%u\n",
        index, pc, block, c.opcode, c.opcode2, c.modrm, c.length, c.immediate0,
        c.modeled_cycles, c.osize32, c.asize32, c.rep, c.has_lock);
}

template<class Instruction>
void source(uint32_t index, uint32_t pc, const Instruction &insn) {
    constexpr char hex[] = "0123456789abcdef";
    // instructions are 1..15 bytes.
    std::array<char, 31> bytes{};
    std::array<char, 135> physical{};
    for (uint32_t b = 0; b < insn.cell.length; ++b) {
        bytes[b * 2] = hex[insn.code_bytes[b] >> 4];
        bytes[b * 2 + 1] = hex[insn.code_bytes[b] & 15];
        for (uint32_t digit = 0; digit < 8; ++digit)
            physical[b * 9 + digit] = hex[(insn.physical_bytes[b] >> (28 - digit * 4)) & 15];
        physical[b * 9 + 8] = b + 1 == insn.cell.length ? '\0' : ',';
    }
    std::fprintf(stderr, "[x86-cfg-source] n=%u pc=%08x bytes=%s physical=%s\n",
                 index, pc, bytes.data(), physical.data());
}

} // namespace X86::cfg_diagnostic

#endif
