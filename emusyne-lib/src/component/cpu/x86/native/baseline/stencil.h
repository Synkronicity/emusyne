#pragma once

#include "mir.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>
#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace X86::native_ci {

struct parameter {
    uint64_t id;
    uint64_t bits;
};

enum class patch_kind : uint8_t {
    constant64,
    terminal,
    edge,
    a64_rd,
    a64_rn,
    a64_rm,
    a64_uimm12,
    cold_link,
    // MOVZ/MOVK's 16-bit immediate (bits 20:5).
    a64_imm16,
    service_link,
    a64_word,
    constant32,
};

struct patch {
    patch_kind kind{};
    size_t offset{};
    uint64_t parameter_id{}, initial_bits{};
    uint8_t reg{};
    uint8_t scale_log2{};
    bool operator==(const patch &) const = default;
};

enum class fault_access : uint8_t { load, store };

// Most x86 instructions are restart-atomic: no guest-visible mutation may
// precede any faultable access in the instruction. REP and similarly
// progressive operations may publish completed units before a later access.
enum class fault_order : uint8_t { atomic_instruction, progressive };

static constexpr uint64_t no_parameter = std::numeric_limits<uint64_t>::max();
static constexpr uint64_t no_register = std::numeric_limits<uint16_t>::max();

struct patchable_value {
    uint64_t bits{};
    uint64_t parameter_id{no_parameter};
    bool operator==(const patchable_value &) const = default;
};

struct memory_access {
    patchable_value displacement{};
    patchable_value base{no_register};
    patchable_value index{no_register};
    patchable_value value_register{no_register};
    patchable_value value_register2{no_register};
    patchable_value constant{};
    uint8_t scale{1};
    bool constant_value{};
    bool operator==(const memory_access &) const = default;
};

struct recovery_site {
    size_t offset{};
    size_t first_visible_mutation{};
    uint8_t access_size{};
    fault_access access{};
    memory_access memory{};
    uint8_t cycle_register{UINT8_MAX};
    bool operator==(const recovery_site &) const = default;
};

inline uint32_t read_word(const uint8_t *p) {
    uint32_t value;
    std::memcpy(&value, p, sizeof value);
    return value;
}

inline void write_word(uint8_t *p, uint32_t value) {
    std::memcpy(p, &value, sizeof value);
}

// B, B.cond, CBZ/CBNZ, TBZ/TBNZ and ADR
inline bool relocatable_branch(uint32_t word) {
    return (word & 0xfc000000u) == 0x14000000u || (word & 0xff000010u) == 0x54000000u ||
           (word & 0x7e000000u) == 0x34000000u || (word & 0x7e000000u) == 0x36000000u ||
           (word & 0x9f000000u) == 0x10000000u;
}

inline bool relocate_branch(uint32_t &word, int64_t displacement) {
    if (displacement % 4) return false;
    const int64_t units = displacement / 4;
    const auto fits = [&](u32 bits) {
        return units >= -(int64_t{1} << (bits - 1)) && units < (int64_t{1} << (bits - 1));
    };
    const auto field = [&](u32 bits) {
        return static_cast<uint32_t>(units) & ((uint32_t{1} << bits) - 1);
    };
    if ((word & 0x9f000000u) == 0x10000000u) {
        // ADR takes a byte displacement: immlo (bits 29-30) and immhi (bits 5-23).
        const int64_t bytes = displacement;
        if (bytes < -(int64_t{1} << 20) || bytes >= (int64_t{1} << 20)) return false;
        const uint32_t imm = static_cast<uint32_t>(bytes) & 0x1fffffu;
        word = (word & 0x9f00001fu) | ((imm & 3u) << 29) | ((imm >> 2) << 5);
    } else if ((word & 0x7c000000u) == 0x14000000u) { // B, BL
        if (!fits(26)) return false;
        word = (word & 0xfc000000u) | field(26);
    } else if ((word & 0x7e000000u) == 0x36000000u) {
        if (!fits(14)) return false;
        word = (word & ~(0x3fffu << 5)) | (field(14) << 5);
    } else if ((word & 0xff000010u) == 0x54000000u || (word & 0x7e000000u) == 0x34000000u) {
        if (!fits(19)) return false;
        word = (word & ~(0x7ffffu << 5)) | (field(19) << 5);
    } else {
        return false;
    }
    return true;
}

// How far a relocatable branch reaches (bytes, either way): TBZ/TBNZ 32 KiB, B.cond, CBZ/CBNZ
// and ADR 1 MiB, B 128 MiB.
inline uint64_t branch_reach(uint32_t word) {
    if ((word & 0x7c000000u) == 0x14000000u) return uint64_t{1} << 27;
    if ((word & 0x7e000000u) == 0x36000000u) return uint64_t{1} << 15;
    return uint64_t{1} << 20;
}

inline uint32_t branch_displacement_mask(uint32_t word) {
    if ((word & 0x9f000000u) == 0x10000000u) return 0x60ffffe0u;
    if ((word & 0x7c000000u) == 0x14000000u) return 0x03ffffffu;
    if ((word & 0x7e000000u) == 0x36000000u) return 0x0007ffe0u;
    return 0x00ffffe0u;
}

inline void write_constant64(uint8_t *at, uint8_t reg, uint64_t value) {
    const auto half = [&](u32 part) { return static_cast<uint32_t>(value >> (part * 16)) & 0xffffu; };
    u32 zero = 0, ones = 0;
    for (u32 part = 0; part < 4; ++part) {
        zero += half(part) == 0;
        ones += half(part) == 0xffffu;
    }
    const bool inverted = ones > zero;
    const uint32_t fill = inverted ? 0xffffu : 0;
    u32 first = 0;
    while (first < 3 && half(first) == fill) ++first;
    u32 words = 0;
    write_word(at, (inverted ? 0x92800000u | ((~half(first) & 0xffffu) << 5) : 0xd2800000u | (half(first) << 5)) |
                   (first << 21) | reg);
    ++words;
    for (u32 part = first + 1; part < 4; ++part)
        if (half(part) != fill) write_word(at + 4 * words++, 0xf2800000u | (part << 21) | (half(part) << 5) | reg);
    for (; words < 4; ++words) write_word(at + 4 * words, 0xd503201fu);
}

inline void write_constant32(uint8_t *at, uint8_t reg, uint32_t value) {
    const uint32_t low = value & 0xffffu, high = value >> 16;
    uint32_t first = 0x52800000u | (low << 5) | reg, second = 0xd503201fu; // movz w,#low; nop
    if (low == 0) first = 0x52a00000u | (high << 5) | reg; // movz w,#high,lsl#16
    else if (high == 0xffffu) first = 0x12800000u | ((~low & 0xffffu) << 5) | reg; // movn w,#~low
    else if (low == 0xffffu) first = 0x12a00000u | ((~high & 0xffffu) << 5) | reg; // movn w,#~high,lsl#16
    else if (high) second = 0x72a00000u | (high << 5) | reg; // movk w,#high,lsl#16
    write_word(at, first);
    write_word(at + 4, second);
}

// displacement is relative to the branch instruction, not its successor.
inline bool encode_branch(int64_t displacement, uint32_t &word) {
    if (displacement % 4 || displacement < -(int64_t{1} << 27) ||
        displacement >= (int64_t{1} << 27)) return false;
    word = 0x14000000u | (static_cast<uint32_t>(displacement / 4) & 0x03ffffffu);
    return true;
}

// The x86 flags in ARM order: N = SF, Z = ZF, C = CF, V = OF, in bits 31:28. A subtract's host
// carry is x86's "no borrow".
struct nzcv_effect {
    enum class kind : uint8_t { clobbers, preserves, mirrors };
    static constexpr uint8_t N = 8, Z = 4, C = 2, V = 1;
    kind what{kind::clobbers};
    uint8_t valid{};
    bool carry_inverted{};
    nzcv_effect after(const nzcv_effect &before) const {
        return what == kind::preserves ? before : *this;
    }
};

inline bool a64_flag_neutral(uint32_t w, bool &writes_x6) {
    const uint32_t rd = w & 31u, rn = (w >> 5) & 31u;
    writes_x6 = false;
    if ((w & 0x1c000000u) == 0x10000000u) { // data processing, immediate
        const uint32_t op = (w >> 23) & 7u;
        if (op == 2) { // ADD/SUB(S) immediate
            if (w & (1u << 29)) return false;
        } else if (op == 4) { // logical immediate
            if (((w >> 29) & 3u) == 3u) return false; // ANDS
        } else if (op == 3) {
            return false; // with tags
        }
        writes_x6 = rd == 6;
        return true;
    }
    if ((w & 0x0a000000u) == 0x08000000u) { // loads and stores
        writes_x6 = rn == 6; // a writeback
        if (w & (1u << 26)) return true; // a SIMD&FP data register
        const uint32_t rt2 = (w >> 10) & 31u, rs = (w >> 16) & 31u;
        if ((w & 0x38000000u) == 0x38000000u) { // register forms, atomics
            const bool atomic = (w & 0x3b200c00u) == 0x38200000u;
            writes_x6 |= rd == 6 && (atomic || ((w >> 22) & 3u) != 0);
        } else if ((w & 0x38000000u) == 0x28000000u) { // pairs
            writes_x6 |= (w & (1u << 22)) && (rd == 6 || rt2 == 6);
        } else if ((w & 0x3b000000u) == 0x18000000u) { // literal loads
            writes_x6 |= rd == 6;
        } else { // exclusives and the rest
            writes_x6 |= rd == 6 || rt2 == 6 || rs == 6;
        }
        return true;
    }
    if ((w & 0x0e000000u) == 0x0a000000u) { // data processing, register
        const uint32_t op28 = (w >> 21) & 0xffu; // bits 28:21
        if ((op28 >> 3) == 0x0a) { // logical, shifted
            if (((w >> 29) & 3u) == 3u) return false; // ANDS/BICS
        } else if ((op28 >> 3) == 0x0b) { // ADD/SUB(S), shifted or extended
            if (w & (1u << 29)) return false;
        } else if (op28 == 0xd0) { // ADC/SBC(S), RMIF, SETF
            if (w & (1u << 29)) return false;
        } else if (op28 == 0xd2) { // CCMP/CCMN
            return false;
        } else if (op28 != 0xd4 && op28 != 0xd6 && (op28 >> 3) != 0x1b) {
            return false; // not CSEL, 1/2-source or 3-source
        }
        writes_x6 = rd == 6;
        return true;
    }
    if ((w & 0x0e000000u) == 0x0e000000u) { // SIMD and floating point
        if ((w & 0xff203c00u) == 0x1e202000u || (w & 0xff200c00u) == 0x1e200400u)
            return false; // FCMP(E), FCCMP(E)
        writes_x6 = rd == 6; // a GPR destination (FMOV, UMOV, FCVT*)
        return true;
    }
    if ((w & 0xfffff01fu) == 0xd503201fu || (w & 0xfffff01fu) == 0xd503301fu)
        return true; // hints, barriers
    if ((w & 0xfff00000u) == 0xd5300000u) { // MRS
        writes_x6 = rd == 6;
        return true;
    }
    if ((w & 0xfff00000u) == 0xd5100000u) // MSR to a register
        return (w & 0xffffffe0u) != 0xd51b4200u; // not NZCV
    return false;
}

inline nzcv_effect analyze_nzcv_effect(std::span<const uint8_t> bytes,
                                       std::span<const patch> patches, size_t tail) {
    const size_t total = bytes.size() / 4, terminal = tail / 4;
    if (terminal >= total) return {};
    enum : uint8_t { unreached, entry, mirrors, clobbered };
    struct state {
        uint8_t tag{unreached}, valid{};
        bool inverted{};
        bool operator==(const state &) const = default;
    };
    std::vector<uint8_t> kind(total);
    std::vector<size_t> link_target(total, SIZE_MAX);
    for (const auto &p : patches) {
        const size_t index = p.offset / 4;
        if (index >= total) continue;
        switch (p.kind) {
            case patch_kind::cold_link: kind[index] = 1; link_target[index] = p.initial_bits / 4; break;
            case patch_kind::edge: kind[index] = 2; break;
            case patch_kind::service_link: kind[index] = 3; break;
            case patch_kind::a64_word: kind[index] = 4; break;
            default: break;
        }
    }
    const auto join = [](state a, const state &b) {
        if (a.tag == unreached) return b;
        if (b.tag == unreached) return a;
        if (a.tag != b.tag || a.tag == clobbered) return state{clobbered};
        if (a.tag == mirrors) {
            if (a.inverted != b.inverted || !(a.valid & b.valid)) return state{clobbered};
            a.valid &= b.valid;
        }
        return a;
    };
    std::vector<state> in(total);
    std::vector<size_t> work;
    const auto flow = [&](size_t to, const state &s) {
        if (to >= total) return;
        const state merged = join(in[to], s);
        if (merged == in[to]) return;
        in[to] = merged;
        work.push_back(to);
    };
    const auto target_of = [&](size_t index, uint32_t word) -> size_t {
        int64_t units;
        if ((word & 0x7c000000u) == 0x14000000u)
            units = static_cast<int32_t>(word << 6) >> 6;
        else if ((word & 0xff000010u) == 0x54000000u || (word & 0x7e000000u) == 0x34000000u)
            units = static_cast<int32_t>(word << 8) >> 13;
        else if ((word & 0x7e000000u) == 0x36000000u)
            units = static_cast<int32_t>(word << 13) >> 18;
        else return SIZE_MAX;
        const int64_t to = static_cast<int64_t>(index) + units;
        return to < 0 || to >= static_cast<int64_t>(total) ? SIZE_MAX : static_cast<size_t>(to);
    };
    flow(0, state{entry});
    state result{};
    while (!work.empty()) {
        const size_t index = work.back();
        work.pop_back();
        state s = in[index];
        if (index == terminal) {
            result = join(result, s);
            continue;
        }
        const uint32_t word = read_word(bytes.data() + index * 4);
        const bool b = (word & 0xfc000000u) == 0x14000000u, bl = (word & 0xfc000000u) == 0x94000000u;
        const bool conditional = (word & 0xff000010u) == 0x54000000u ||
                                 (word & 0x7c000000u) == 0x34000000u; // B.cond, CB(N)Z, TB(N)Z
        if (kind[index] == 1 || kind[index] == 2 || (kind[index] == 3 && !bl)) {
            if (kind[index] == 1) flow(link_target[index], s);
            if (conditional) flow(index + 1, s);
            continue;
        }
        if (kind[index] == 3 || kind[index] == 4 || bl ||
            (word & 0xfffffc1fu) == 0xd63f0000u) { // a call, BLR
            flow(index + 1, state{clobbered});
            continue;
        }
        if (b || conditional) {
            flow(target_of(index, word), s);
            if (conditional) flow(index + 1, s);
            continue;
        }
        if ((word & 0xfffffc1fu) == 0xd61f0000u || (word & 0xfffffc1fu) == 0xd65f0000u)
            continue; // BR, RET
        if (word == 0xd53b4206u || word == 0xd51b4206u) { // MRS X6,NZCV; MSR NZCV,X6
            s = state{mirrors, nzcv_effect::N | nzcv_effect::Z | nzcv_effect::C | nzcv_effect::V};
        } else if (word == 0x520300c6u) { // EOR W6,W6,#C
            if (s.tag == mirrors) s.inverted = !s.inverted;
            else s = state{clobbered};
        } else if ((word & 0xffc0001fu) == 0x33000006u) { // BFM W6 (BFI, BFXIL)
            const uint32_t immr = (word >> 16) & 31u, imms = (word >> 10) & 31u;
            const uint32_t lsb = imms >= immr ? 0 : 32 - immr;
            const uint32_t width = imms >= immr ? imms - immr + 1 : imms + 1;
            const uint64_t bits = ((uint64_t{1} << width) - 1) << lsb;
            const uint8_t touched = static_cast<uint8_t>((bits >> 28) & 15u);
            if (touched) {
                if (s.tag == mirrors && (s.valid & ~touched)) s.valid &= ~touched;
                else s = state{clobbered};
            }
        } else {
            bool writes_x6{};
            if (!a64_flag_neutral(word, writes_x6) || writes_x6) s = state{clobbered};
        }
        flow(index + 1, s);
    }
    switch (result.tag) {
        case entry: return {nzcv_effect::kind::preserves};
        case mirrors: return {nzcv_effect::kind::mirrors, result.valid, result.inverted};
        default: return {};
    }
}

class instruction_template {
public:
    static void capture(void *opaque, size_t code_size, size_t executable_size,
                        const MIR_stencil_patch_t *patches, size_t count) {
        auto &out = *static_cast<instruction_template *>(opaque);
        out.exported_ = true;
        out.ready_ = false;
        out.bytes_.clear();
        out.code_size_ = code_size;
        out.executable_size_ = executable_size;
        out.patches_.clear();
        out.recovery_sites_.clear();
        if (count && !patches) {
            out.exported_ = false;
            return;
        }
        for (size_t n = 0; n < count; ++n) {
            const auto &source = patches[n];
            patch converted{};
            converted.offset = source.offset;
            converted.parameter_id = source.parameter_id;
            converted.initial_bits = source.initial_bits;
            converted.reg = static_cast<uint8_t>(source.reg);
            switch (source.kind) {
                case MIR_STENCIL_PATCH_CONST64:
                    converted.kind = patch_kind::constant64;
                    break;
                case MIR_STENCIL_PATCH_JRET:
                    converted.kind = patch_kind::terminal;
                    break;
                default:
                    out.exported_ = false;
                    out.patches_.clear();
                    return;
            }
            out.patches_.push_back(converted);
        }
    }

    bool finish(const void *machine_code, std::string &error) {
        static_assert(std::endian::native == std::endian::little);
        ready_ = false;
        nzcv_ = {};
        if (!exported_ || !machine_code || executable_size_ < 4 ||
            executable_size_ % 4 || executable_size_ > code_size_)
            return fail(error, "Missing or invalid MIR stencil export");
        const auto *code = static_cast<const uint8_t *>(machine_code);
        cold_offset_ = executable_size_;
        return finish_bytes({code, executable_size_}, error);
    }

    bool define_aarch64(std::span<const uint32_t> words,
                        std::span<const patch> patches,
                        std::span<const recovery_site> recovery_sites,
                        std::string &error,
                        fault_order order = fault_order::atomic_instruction,
                        size_t cold_offset = SIZE_MAX) {
        static_assert(std::endian::native == std::endian::little);
        exported_ = true;
        ready_ = false;
        cold_offset_ = cold_offset == SIZE_MAX ? words.size_bytes() : cold_offset;
        std::vector<uint32_t> code(words.begin(), words.end());
        patches_.assign(patches.begin(), patches.end());
        if (cold_offset_ % 4 || cold_offset_ > code.size() * 4)
            return fail(error, "Invalid AArch64 stencil extent");
        pruned_outlined_words().fetch_add(prune_outlined(code, patches_, cold_offset_),
                                          std::memory_order_relaxed);
        code_size_ = executable_size_ = code.size() * sizeof(uint32_t);
        recovery_sites_.assign(recovery_sites.begin(), recovery_sites.end());
        fault_order_ = order;
        nzcv_ = {};
        if (!finish_bytes({reinterpret_cast<const uint8_t *>(code.data()),
                           code.size() * sizeof(uint32_t)}, error))
            return false;
        nzcv_ = analyze_nzcv_effect(bytes_, patches_, tail_offset_);
        return true;
    }

    static std::atomic<uint64_t> &pruned_outlined_words() {
        static std::atomic<uint64_t> words{};
        return words;
    }

    static size_t prune_outlined(std::vector<uint32_t> &words, std::vector<patch> &patches,
                                 size_t cold_offset) {
        const size_t hot = cold_offset / 4, total = words.size();
        if (hot >= total) return 0;
        std::vector<char> live(total - hot), linked(total);
        for (const auto &p : patches)
            if ((p.kind == patch_kind::cold_link || p.kind == patch_kind::service_link) &&
                p.offset / 4 < total)
                linked[p.offset / 4] = 1;
        const auto target_of = [&](size_t index) -> size_t {
            const uint32_t word = words[index];
            int64_t units;
            if ((word & 0xfc000000u) == 0x14000000u)
                units = static_cast<int32_t>(word << 6) >> 6;
            else if ((word & 0xff000010u) == 0x54000000u || (word & 0x7e000000u) == 0x34000000u)
                units = static_cast<int32_t>(word << 8) >> 13;
            else if ((word & 0x7e000000u) == 0x36000000u)
                units = static_cast<int32_t>(word << 13) >> 18;
            else return SIZE_MAX;
            const int64_t to = static_cast<int64_t>(index) + units;
            return to < 0 || to >= static_cast<int64_t>(total) ? SIZE_MAX
                                                                : static_cast<size_t>(to);
        };
        std::vector<size_t> work;
        const auto enter = [&](size_t index) {
            if (index < hot || index >= total || live[index - hot]) return;
            live[index - hot] = 1;
            work.push_back(index);
        };
        for (const auto &p : patches)
            if (p.kind == patch_kind::cold_link && p.reg && p.offset < cold_offset)
                enter(p.initial_bits / 4);
        while (!work.empty()) {
            const size_t index = work.back();
            work.pop_back();
            const uint32_t word = words[index];
            const bool jump = (word & 0xfc000000u) == 0x14000000u; // B
            const bool leave = (word & 0xfffffc1fu) == 0xd61f0000u || // BR
                               (word & 0xfffffc1fu) == 0xd65f0000u; // RET
            if (!linked[index]) {
                const size_t to = target_of(index);
                if (to != SIZE_MAX) enter(to);
            }
            if (!jump && !leave) enter(index + 1);
        }
        size_t dead = 0;
        std::vector<size_t> moved(total + 1);
        for (size_t index = 0; index <= total; ++index) {
            moved[index] = index - dead;
            if (index < total && index >= hot && !live[index - hot]) ++dead;
        }
        if (!dead) return 0;
        std::vector<uint32_t> kept;
        kept.reserve(total - dead);
        for (size_t index = 0; index < total; ++index) {
            if (index >= hot && !live[index - hot]) continue;
            uint32_t word = words[index];
            if (index >= hot && !linked[index]) {
                const size_t to = target_of(index);
                if (to != SIZE_MAX && to >= hot)
                    relocate_branch(word, (static_cast<int64_t>(moved[to]) -
                                           static_cast<int64_t>(moved[index])) * 4);
            }
            kept.push_back(word);
        }
        std::vector<patch> remapped;
        remapped.reserve(patches.size());
        for (auto p : patches) {
            const size_t index = p.offset / 4;
            if (index >= hot && index < total && !live[index - hot]) continue;
            p.offset = moved[index] * 4 + p.offset % 4;
            if (p.kind == patch_kind::cold_link && p.reg)
                p.initial_bits = moved[p.initial_bits / 4] * 4;
            remapped.push_back(p);
        }
        words = std::move(kept);
        patches = std::move(remapped);
        return dead;
    }

    bool define_wrapped(const instruction_template &inner, const instruction_template &after,
                        std::string &error) {
        if (!inner.ready_ || !after.ready_) return fail(error, "Unfinished wrapped stencil");
        const size_t inner_hot = inner.tail_offset_;
        const size_t after_hot = after.cold_offset_;
        const size_t inner_cold = inner.bytes_.size() - inner.cold_offset_;
        const size_t inner_cold_base = inner_hot + after_hot;
        const size_t after_cold_base = inner_cold_base + inner_cold;
        std::vector<uint8_t> code;
        code.reserve(after_cold_base + after.bytes_.size() - after.cold_offset_);
        code.insert(code.end(), inner.bytes_.begin(), inner.bytes_.begin() + inner_hot);
        code.insert(code.end(), after.bytes_.begin(), after.bytes_.begin() + after_hot);
        code.insert(code.end(), inner.bytes_.begin() + inner.cold_offset_, inner.bytes_.end());
        code.insert(code.end(), after.bytes_.begin() + after.cold_offset_, after.bytes_.end());
        const auto moved = [](size_t offset, size_t hot_base, size_t cold_from,
                              size_t cold_base) {
            return offset >= cold_from ? offset - cold_from + cold_base : offset + hot_base;
        };
        exported_ = true;
        ready_ = false;
        code_size_ = executable_size_ = code.size();
        cold_offset_ = inner_cold_base;
        patches_.clear();
        for (auto patch : inner.patches_) {
            if (patch.kind == patch_kind::terminal) continue;
            patch.offset = moved(patch.offset, 0, inner.cold_offset_, inner_cold_base);
            if (patch.kind == patch_kind::cold_link && patch.reg)
                patch.initial_bits = patch.initial_bits - inner.cold_offset_ + inner_cold_base;
            patches_.push_back(patch);
        }
        for (auto patch : after.patches_) {
            patch.offset = moved(patch.offset, inner_hot, after.cold_offset_, after_cold_base);
            if (patch.kind == patch_kind::cold_link)
                patch.initial_bits = patch.reg
                    ? patch.initial_bits - after.cold_offset_ + after_cold_base
                    : patch.initial_bits + inner_hot;
            patches_.push_back(patch);
        }
        recovery_sites_ = inner.recovery_sites_;
        for (auto site : after.recovery_sites_) {
            site.offset += inner_hot;
            site.first_visible_mutation += inner_hot;
            recovery_sites_.push_back(site);
        }
        fault_order_ = after.recovery_sites_.empty() ? inner.fault_order_ : after.fault_order_;
        nzcv_ = {};
        if (!finish_bytes(code, error)) return false;
        nzcv_ = after.nzcv_.after(inner.nzcv_);
        return true;
    }

    bool ready() const { return ready_; }
    bool has_parameter(uint64_t id) const {
        uint64_t ignored{};
        return parameter_default(id, ignored);
    }

    size_t size() const { return bytes_.size(); }
    fault_order order() const { return fault_order_; }
    size_t cold_offset() const { return cold_offset_; }
    size_t tail_offset() const { return tail_offset_; }
    nzcv_effect nzcv() const { return nzcv_; }
    std::span<const uint8_t> bytes() const { return bytes_; }
    std::span<const patch> patches() const { return patches_; }
    std::span<const recovery_site> recovery_sites() const { return recovery_sites_; }
    std::span<const size_t> helper_returns() const { return helper_returns_; }

private:
    friend class sequence;
    static bool parameter_patch(patch_kind kind) {
        return kind != patch_kind::terminal && kind != patch_kind::edge &&
               kind != patch_kind::cold_link && kind != patch_kind::service_link;
    }

    bool finish_bytes(std::span<const uint8_t> code, std::string &error) {
        ready_ = false;
        if (code.size() < 4 || code.size() % 4 || code.size() != executable_size_ ||
            cold_offset_ < 4 || cold_offset_ % 4 || cold_offset_ > code.size())
            return fail(error, "Invalid AArch64 stencil extent");
        std::vector<uint32_t> occupied(code.size() / 4);
        size_t tails = 0;
        for (const auto &patch : patches_) {
            if (parameter_patch(patch.kind) && patch.parameter_id == no_parameter)
                return fail(error, "Stencil patch uses the reserved parameter ID");
            const size_t width = patch.kind == patch_kind::constant64 ? 16
                               : patch.kind == patch_kind::constant32                ? 8 : 4;
            if (width > code.size() || patch.offset % 4 || patch.offset > code.size() - width)
                return fail(error, "Unsupported or out-of-bounds MIR stencil patch");
            uint32_t field_mask{};
            switch (patch.kind) {
                case patch_kind::constant64: field_mask = 0x001fffe0u; break;
                case patch_kind::terminal: field_mask = UINT32_MAX; break;
                case patch_kind::edge: field_mask = UINT32_MAX; break;
                case patch_kind::a64_rd: field_mask = 0x0000001fu; break;
                case patch_kind::a64_rn: field_mask = 0x000003e0u; break;
                case patch_kind::a64_rm: field_mask = 0x001f0000u; break;
                case patch_kind::a64_uimm12: field_mask = 0x003ffc00u; break;
                case patch_kind::cold_link:
                    field_mask = branch_displacement_mask(read_word(code.data() + patch.offset));
                    break;
                case patch_kind::a64_imm16: field_mask = 0x001fffe0u; break;
                case patch_kind::service_link: field_mask = 0x03ffffffu; break;
                case patch_kind::a64_word: field_mask = UINT32_MAX; break;
                case patch_kind::constant32: field_mask = 0x001fffe0u; break;
            }
            for (size_t offset = patch.offset; offset < patch.offset + width; offset += 4) {
                auto &mask = occupied[offset / 4];
                if (mask & field_mask) return fail(error, "Overlapping stencil patch fields");
                mask |= field_mask;
            }
            if (patch.kind == patch_kind::constant64) {
                if (patch.reg >= 31) return fail(error, "Invalid stencil GPR");
                for (u32 part = 0; part < 4; ++part) {
                    const uint32_t opcode = part ? 0xf2800000u : 0xd2800000u;
                    const uint32_t expected = opcode | (part << 21) | patch.reg;
                    const uint32_t word = read_word(code.data() + patch.offset + part * 4);
                    if ((word & ~0x001fffe0u) != expected ||
                        ((word >> 5) & 0xffffu) != ((patch.initial_bits >> (part * 16)) & 0xffffu))
                        return fail(error, "MIR constant patch encoding disagrees with export");
                }
            } else if (patch.kind == patch_kind::constant32) {
                if (patch.reg >= 31 || patch.initial_bits > UINT32_MAX)
                    return fail(error, "Invalid 32-bit constant patch");
                for (u32 part = 0; part < 2; ++part) {
                    const uint32_t expected = (part ? 0x72a00000u : 0x52800000u) | patch.reg;
                    const uint32_t word = read_word(code.data() + patch.offset + part * 4);
                    if ((word & ~0x001fffe0u) != expected ||
                        ((word >> 5) & 0xffffu) != ((patch.initial_bits >> (part * 16)) & 0xffffu))
                        return fail(error, "32-bit constant patch disagrees with template");
                }
            } else if (patch.kind == patch_kind::terminal) {
                if (patch.reg >= 31 || ++tails != 1 || patch.offset + 4 != cold_offset_ ||
                    read_word(code.data() + patch.offset) != (0xd61f0000u | (patch.reg << 5)))
                    return fail(error, "Stencil must end in its exported JRET");
                tail_offset_ = patch.offset;
            } else if (patch.kind == patch_kind::edge) {
                if (patch.offset + 4 >= cold_offset_ ||
                    read_word(code.data() + patch.offset) != 0x14000000u)
                    return fail(error, "Stencil edge is not an unlinked AArch64 branch");
            } else if (patch.kind == patch_kind::cold_link) {
                if (patch.reg > 1 || patch.initial_bits % 4 ||
                    !relocatable_branch(read_word(code.data() + patch.offset)))
                    return fail(error, "Stencil cold link is not a relocatable branch");
            } else if (patch.kind == patch_kind::service_link) {
                if ((read_word(code.data() + patch.offset) & 0x7c000000u) != 0x14000000u)
                    return fail(error, "Stencil service link is not a B or BL");
            } else if (patch.kind == patch_kind::a64_word) {
                if (read_word(code.data() + patch.offset) != patch.initial_bits)
                    return fail(error, "AArch64 word patch disagrees with its placeholder");
            } else if (patch.kind == patch_kind::a64_imm16) {
                const uint32_t word = read_word(code.data() + patch.offset);
                if ((word & 0x1f800000u) != 0x12800000u || patch.initial_bits > 0xffffu ||
                    ((word >> 5) & 0xffffu) != patch.initial_bits)
                    return fail(error, "AArch64 imm16 patch disagrees with template");
            } else {
                const uint32_t word = read_word(code.data() + patch.offset);
                if (patch.kind == patch_kind::a64_rd || patch.kind == patch_kind::a64_rn ||
                    patch.kind == patch_kind::a64_rm) {
                    const u32 shift = patch.kind == patch_kind::a64_rn ? 5
                                           : patch.kind == patch_kind::a64_rm             ? 16 : 0;
                    if (patch.initial_bits >= 31 ||
                        ((word & field_mask) >> shift) != patch.initial_bits)
                        return fail(error, "AArch64 register patch disagrees with template");
                } else {
                    if (patch.scale_log2 > 4 ||
                        (patch.initial_bits & ((uint64_t{1} << patch.scale_log2) - 1)) ||
                        (patch.initial_bits >> patch.scale_log2) >= 4096 ||
                        ((word & field_mask) >> 10) !=
                            (patch.initial_bits >> patch.scale_log2))
                        return fail(error, "AArch64 unsigned-offset patch disagrees with template");
                }
            }
        }
        if (tails != 1) return fail(error, "Stencil has no terminal JRET");
        for (size_t at = 0; at < code.size(); at += 4) {
            const uint32_t word = read_word(code.data() + at);
            if ((word & 0xff000010u) != 0x54000000u || (word & 0x00ffffe0u)) continue;
            if (std::none_of(patches_.begin(), patches_.end(), [&](const patch &candidate) {
                    return candidate.kind == patch_kind::cold_link && candidate.offset == at;
                }))
                return fail(error, "Stencil has an unlinked conditional branch");
        }
        for (const auto &patch : patches_) {
            if (patch.kind != patch_kind::cold_link) continue;
            const bool from_cold = patch.offset >= cold_offset_;
            const bool to_cold = patch.reg != 0;
            const bool target_ok = to_cold
                ? patch.initial_bits >= cold_offset_ && patch.initial_bits < code.size()
                : patch.initial_bits <= tail_offset_;
            if (from_cold == to_cold || !target_ok)
                return fail(error, "Stencil cold link does not cross its sections");
        }
        std::vector<std::pair<uint64_t, uint64_t>> parameters;
        for_each_parameter([&](uint64_t id, uint64_t bits) {
            parameters.emplace_back(id, bits);
        });
        for (size_t n = 0; n < parameters.size(); ++n)
            for (size_t m = 0; m < n; ++m)
                if (parameters[m].first == parameters[n].first &&
                    parameters[m].second != parameters[n].second)
                    return fail(error, "Conflicting defaults for one stencil parameter");
        for (const auto &recovery : recovery_sites_) {
            bool orphan = false;
            for_each_access_value(recovery.memory, [&](const patchable_value &value) {
                if (value.parameter_id == no_parameter) return;
                const bool patches_code = std::any_of(
                    patches_.begin(), patches_.end(), [&](const patch &candidate) {
                        return parameter_patch(candidate.kind) &&
                               candidate.parameter_id == value.parameter_id;
                    });
                orphan |= !patches_code;
            });
            if (orphan)
                return fail(error, "Recovery operand has no matching code patch");
        }
        for (size_t n = 0; n < recovery_sites_.size(); ++n) {
            const auto &site = recovery_sites_[n];
            if (site.offset % 4 || site.first_visible_mutation % 4 ||
                site.offset >= tail_offset_ || site.first_visible_mutation < site.offset ||
                site.first_visible_mutation > tail_offset_ ||
                (site.access_size != 1 && site.access_size != 2 &&
                 site.access_size != 4 && site.access_size != 8 && site.access_size != 16))
                return fail(error, "Invalid stencil recovery site");
            const auto &access = site.memory;
            const bool index_valid = access.index.bits == no_register || access.index.bits < 31;
            const bool value_valid = access.value_register.bits == no_register ||
                                     access.value_register.bits < 32;
            const bool pair = access.value_register2.bits != no_register;
            if (pair != (site.access == fault_access::store && site.access_size == 16) ||
                (pair && (access.value_register.bits >= 31 ||
                          access.value_register2.bits >= 31)))
                return fail(error, "Invalid stencil 16-byte store pair");
            const bool scale_valid = access.scale == 1 || access.scale == 2 ||
                                     access.scale == 4 || access.scale == 8;
            if (access.base.bits >= 31 || !index_valid || !value_valid || !scale_valid ||
                (site.cycle_register != UINT8_MAX &&
                 (site.cycle_register >= 31 || fault_order_ != fault_order::progressive)))
                return fail(error, "Invalid stencil memory-access operands");
            if (site.access == fault_access::load) {
                if (access.constant_value || access.value_register.bits != no_register ||
                    access.constant.parameter_id != no_parameter)
                    return fail(error, "Load stencil declares a store value");
            } else if (access.constant_value) {
                if (access.value_register.bits != no_register ||
                    access.value_register.parameter_id != no_parameter)
                    return fail(error, "Constant store stencil also declares a value register");
            } else if (access.value_register.bits == no_register) {
                return fail(error, "Store stencil has no value operand");
            } else if (access.constant.parameter_id != no_parameter) {
                return fail(error, "Register store stencil also declares a constant binding");
            }
            if (n && recovery_sites_[n - 1].offset >= site.offset)
                return fail(error, "Stencil recovery sites are not strictly ordered");
        }
        if (fault_order_ == fault_order::atomic_instruction && !recovery_sites_.empty()) {
            const size_t last_fault = recovery_sites_.back().offset;
            for (const auto &site : recovery_sites_)
                if (site.first_visible_mutation < last_fault)
                    return fail(error,
                                "Atomic stencil mutates guest state before its final faultable access");
        }
        bytes_.assign(code.begin(), code.end());
        for (const auto &patch : patches_) {
            if (patch.kind != patch_kind::cold_link) continue;
            uint32_t word = read_word(bytes_.data() + patch.offset);
            if (!relocate_branch(word, static_cast<int64_t>(patch.initial_bits) -
                                       static_cast<int64_t>(patch.offset)))
                return fail(error, "Stencil cold link is out of branch range");
            write_word(bytes_.data() + patch.offset, word);
        }
        helper_returns_.clear();
        for (size_t at = 0; at + 4 < bytes_.size(); at += 4)
            if ((read_word(bytes_.data() + at) & 0xfffffc1fu) == 0xd63f0000u) // BLR Xn
                helper_returns_.push_back(at + 4);
        index_parameters();
        ready_ = true;
        return true;
    }

    static bool fail(std::string &error, const char *message) {
        error = message;
        return false;
    }

    template<typename F>
    static void for_each_access_value(const memory_access &access, F &&fn) {
        fn(access.displacement);
        fn(access.base);
        fn(access.index);
        fn(access.value_register);
        fn(access.value_register2);
        fn(access.constant);
    }

    template<typename F>
    void for_each_parameter(F &&fn) const {
        for (const auto &site : recovery_sites_)
            for_each_access_value(site.memory, [&](const patchable_value &value) {
                if (value.parameter_id != no_parameter)
                    fn(value.parameter_id, value.bits);
            });
        for (const auto &site : patches_)
            if (parameter_patch(site.kind)) fn(site.parameter_id, site.initial_bits);
    }

    bool parameter_default(uint64_t id, uint64_t &bits) const {
        if (ready_) {
            const size_t slot = parameter_slot(id);
            if (slot == no_slot) return false;
            bits = parameter_slots_[slot].initial;
            return true;
        }
        bool found = false;
        for_each_parameter([&](uint64_t candidate, uint64_t initial) {
            if (candidate == id && !found) {
                bits = initial;
                found = true;
            }
        });
        return found;
    }
    struct parameter_slot_entry { uint64_t id, initial; };
    static constexpr size_t no_slot = std::numeric_limits<size_t>::max();
    [[nodiscard]] size_t parameter_slot(uint64_t id) const {
        const auto at = std::lower_bound(
            parameter_slots_.begin(), parameter_slots_.end(), id,
            [](const parameter_slot_entry &slot, uint64_t value) { return slot.id < value; });
        return at != parameter_slots_.end() && at->id == id
            ? static_cast<size_t>(at - parameter_slots_.begin()) : no_slot;
    }

    void index_parameters() {
        parameter_slots_.clear();
        for_each_parameter([&](uint64_t id, uint64_t initial) {
            parameter_slots_.push_back({id, initial});
        });
        std::stable_sort(parameter_slots_.begin(), parameter_slots_.end(),
                         [](const auto &a, const auto &b) { return a.id < b.id; });
        parameter_slots_.erase(
            std::unique(parameter_slots_.begin(), parameter_slots_.end(),
                        [](const auto &a, const auto &b) { return a.id == b.id; }),
            parameter_slots_.end());
        patch_slots_.assign(patches_.size(), no_slot);
        for (size_t n = 0; n < patches_.size(); ++n)
            if (parameter_patch(patches_[n].kind))
                patch_slots_[n] = parameter_slot(patches_[n].parameter_id);
    }
    std::vector<parameter_slot_entry> parameter_slots_;
    std::vector<size_t> patch_slots_;
    bool exported_{}, ready_{};
    size_t code_size_{}, executable_size_{}, tail_offset_{}, cold_offset_{};
    fault_order fault_order_{fault_order::atomic_instruction};
    nzcv_effect nzcv_{};
    std::vector<uint8_t> bytes_;
    std::vector<patch> patches_;
    std::vector<recovery_site> recovery_sites_;
    std::vector<size_t> helper_returns_;
};

class code_arena {
public:
    code_arena() = default;
    code_arena(const code_arena &) = delete;
    code_arena &operator=(const code_arena &) = delete;
    ~code_arena() { release(); }
    void attach(MIR_code_alloc_t alloc) {
        if (alloc_ == alloc) return;
        release();
        alloc_ = alloc;
    }

    [[nodiscard]] bool attached() const { return alloc_ != nullptr; }
    uint8_t *publish(std::span<const uint8_t> prefix, std::span<const uint8_t> code,
                     size_t alignment) {
        if (!alloc_ || code.empty() || !alignment || (alignment & (alignment - 1))) return nullptr;
        const size_t request = prefix.size() + code.size() + alignment - 1;
        if (chunks_.empty() || chunks_.back().size - chunks_.back().used < request) {
            const size_t size = std::max(chunk_bytes, (request + page() - 1) & ~(page() - 1));
            void *memory = MIR_mem_map(alloc_, size);
            if (!memory || memory == reinterpret_cast<void *>(-1)) return nullptr;
            chunks_.push_back({static_cast<uint8_t *>(memory), size, 0});
        }
        auto &chunk = chunks_.back();
        const auto after = reinterpret_cast<uintptr_t>(chunk.start + chunk.used) + prefix.size();
        auto *entry = reinterpret_cast<uint8_t *>(
            (after + alignment - 1) & ~static_cast<uintptr_t>(alignment - 1));
        uint8_t *begin = entry - prefix.size();
        const size_t length = prefix.size() + code.size();
        if (!protect(begin, length, PROT_WRITE_EXEC)) return nullptr;
        if (!prefix.empty()) std::memcpy(begin, prefix.data(), prefix.size());
        std::memcpy(entry, code.data(), code.size());
        chunk.used = static_cast<size_t>(entry + code.size() - chunk.start);
        if (!protect(begin, length, PROT_READ_EXEC)) return nullptr;
        return entry;
    }

    void release() {
        for (const auto &chunk : chunks_) MIR_mem_unmap(alloc_, chunk.start, chunk.size);
        chunks_.clear();
    }

    [[nodiscard]] size_t used_bytes() const {
        size_t total = 0;
        for (const auto &chunk : chunks_) total += chunk.used;
        return total;
    }

private:
    struct chunk {
        uint8_t *start{};
        size_t size{}, used{};
    };
    static constexpr size_t chunk_bytes = size_t{1} << 20;
    static size_t page() {
#if defined(_WIN32)
        return 4096;
#else
        static const size_t size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        return size;
#endif
    }

    bool protect(uint8_t *at, size_t length, MIR_mem_protect_t protection) {
#if defined(__APPLE__) && defined(__aarch64__)
        // MAP_JIT toggles the thread's write window.
        return MIR_mem_protect(alloc_, at, length, protection) == 0;
#else
        const uintptr_t first = reinterpret_cast<uintptr_t>(at) & ~(page() - 1);
        const uintptr_t last = (reinterpret_cast<uintptr_t>(at) + length + page() - 1) &
                               ~(page() - 1);
        return MIR_mem_protect(alloc_, reinterpret_cast<void *>(first), last - first,
                               protection) == 0;
#endif
    }
    MIR_code_alloc_t alloc_{};
    std::vector<chunk> chunks_;
};

class sequence {
public:
    static constexpr size_t no_body = std::numeric_limits<size_t>::max();
    void reset() {
        sequence fresh;
        const auto keep = [](auto &mine, auto &theirs) {
            mine.clear();
            theirs.swap(mine);
        };
        keep(bytes_, fresh.bytes_);
        keep(bodies_, fresh.bodies_);
        keep(recovery_sites_, fresh.recovery_sites_);
        keep(guest_bodies_, fresh.guest_bodies_);
        keep(cold_bytes_, fresh.cold_bytes_);
        keep(pending_links_, fresh.pending_links_);
        keep(helper_returns_, fresh.helper_returns_);
        keep(bind_scratch_, fresh.bind_scratch_);
        keep(relocated_scratch_, fresh.relocated_scratch_);
        for (size_t n = 0; n < merge_scratch_.size(); ++n)
            keep(merge_scratch_[n], fresh.merge_scratch_[n]);
        *this = std::move(fresh);
    }
    struct incoming_patch {
        size_t predecessor;
        size_t offset;
        size_t edge{};
        bool operator==(const incoming_patch &) const = default;
    };
    struct outgoing_patch {
        size_t offset{};
        size_t successor{no_body};
        size_t incoming_slot{no_body};
        bool allow_fallthrough{};
        bool exits_to_suffix{};
        bool operator==(const outgoing_patch &) const = default;
    };
    struct bound_recovery_site {
        size_t offset;
        size_t first_visible_mutation;
        size_t cell;
        uint8_t access_size;
        fault_access access;
        uint8_t cycle_register{UINT8_MAX};
        struct bound_memory_access {
            int64_t displacement{};
            uint64_t constant{};
            uint16_t base{UINT16_MAX}, index{UINT16_MAX};
            uint8_t scale{1}, value_register{UINT8_MAX}, value_register2{UINT8_MAX};
            bool constant_value{};
            bool operator==(const bound_memory_access &) const = default;
        } memory;
        bool operator==(const bound_recovery_site &) const = default;
    };
    struct body {
        size_t offset;
        size_t end;
        size_t tail;
        size_t recovery_begin{};
        size_t recovery_count{};
        size_t successor{no_body};
        size_t incoming_slot{no_body};
        bool allow_fallthrough{};
        bool exits_to_suffix{};
        bool guest{true};
        bool elided{};
        std::vector<outgoing_patch> edges;
        std::vector<incoming_patch> incoming;
        bool operator==(const body &) const = default;
    };

    struct bound_helper_return {
        size_t offset;
        size_t cell;
        bool operator==(const bound_helper_return &) const = default;
    };
    class publication {
    public:
        uint8_t *block_entry() const { return base_; }
        uint8_t *entry(size_t cell) const {
            return cell < guest_bodies_.size()
                ? base_ + inventory_[guest_bodies_[cell]].offset : nullptr;
        }

        uint8_t *exit_site(size_t cell) const {
            return cell < guest_bodies_.size()
                ? base_ + inventory_[guest_bodies_[cell]].tail : nullptr;
        }

        std::span<const body> inventory() const { return inventory_; }
        std::span<const bound_recovery_site> recovery_sites() const { return recovery_sites_; }
        std::span<const bound_helper_return> helper_returns() const { return helper_returns_; }
        const bound_recovery_site *find_recovery(const void *host_pc) const {
            if (!host_pc || !base_) return nullptr;
            const auto pc = reinterpret_cast<uintptr_t>(host_pc);
            const auto base = reinterpret_cast<uintptr_t>(base_);
            if (pc < base || pc >= base + size_) return nullptr;
            const size_t offset = pc - base;
            const auto it = std::lower_bound(recovery_sites_.begin(), recovery_sites_.end(), offset,
                [](const bound_recovery_site &site, size_t value) {
                    return site.offset < value;
                });
            return it != recovery_sites_.end() && it->offset == offset ? &*it : nullptr;
        }

        size_t size() const { return size_; }
    private:
        friend class sequence;
        uint8_t *base_{};
        size_t size_{};
        std::vector<body> inventory_;
        std::vector<size_t> guest_bodies_;
        std::vector<bound_recovery_site> recovery_sites_;
        std::vector<bound_helper_return> helper_returns_;
    };

    void wrap_next(const instruction_template &after, std::vector<parameter> bindings) {
        wrap_template_ = &after;
        wrap_bindings_ = std::move(bindings);
        wrap_pending_ = true;
    }

    void fall_through_next(bool value = true) { fall_through_next_ = value; }
    void bind_next(std::span<const parameter> bindings) {
        next_bindings_.insert(next_bindings_.end(), bindings.begin(), bindings.end());
    }

    void offer_next(std::vector<parameter> bindings) { next_offers_ = std::move(bindings); }
    using template_transform =
        std::function<const instruction_template *(const instruction_template &, std::string &)>;
    void check_next(template_transform transform, std::vector<parameter> bindings) {
        check_transform_ = std::move(transform);
        check_offers_ = std::move(bindings);
    }

    bool append(const instruction_template &source, std::span<const parameter> operands,
                std::string &error) {
        if (check_transform_ && !appending_control_) {
            const auto transform = std::move(check_transform_);
            const auto offers = std::move(check_offers_);
            check_transform_ = nullptr;
            check_offers_.clear();
            const instruction_template *variant = transform(source, error);
            if (!variant) return false;
            std::vector<parameter> local;
            auto &merged = merge_depth_ < merge_scratch_.size() ? merge_scratch_[merge_depth_]
                                                                : local;
            merged.assign(operands.begin(), operands.end());
            for (const auto &offer : offers) {
                uint64_t ignored{};
                if (variant->parameter_default(offer.id, ignored) &&
                    std::none_of(merged.begin(), merged.end(),
                                 [&](const parameter &p) { return p.id == offer.id; }) &&
                    std::none_of(next_bindings_.begin(), next_bindings_.end(),
                                 [&](const parameter &p) { return p.id == offer.id; }))
                    merged.push_back(offer);
            }
            return append_merged(*variant, merged, error);
        }
        if (!next_offers_.empty() && !appending_control_) {
            const auto offers = std::move(next_offers_);
            next_offers_.clear();
            std::vector<parameter> local;
            auto &merged = merge_depth_ < merge_scratch_.size() ? merge_scratch_[merge_depth_]
                                                                : local;
            merged.assign(operands.begin(), operands.end());
            for (const auto &offer : offers) {
                uint64_t ignored{};
                if (source.parameter_default(offer.id, ignored) &&
                    std::none_of(merged.begin(), merged.end(),
                                 [&](const parameter &p) { return p.id == offer.id; }) &&
                    std::none_of(next_bindings_.begin(), next_bindings_.end(),
                                 [&](const parameter &p) { return p.id == offer.id; }))
                    merged.push_back(offer);
            }
            return append_merged(source, merged, error);
        }
        if (!next_bindings_.empty() && !appending_control_) {
            const auto extra = std::move(next_bindings_);
            next_bindings_.clear();
            std::vector<parameter> local;
            auto &merged = merge_depth_ < merge_scratch_.size() ? merge_scratch_[merge_depth_]
                                                                : local;
            merged.assign(operands.begin(), operands.end());
            for (const auto &binding : extra) {
                const auto same = std::find_if(merged.begin(), merged.end(),
                    [&](const parameter &p) { return p.id == binding.id; });
                if (same == merged.end()) merged.push_back(binding);
                else if (same->bits != binding.bits)
                    return fail(error, "Operand binding disagrees with its cell");
            }
            return append_merged(source, merged, error);
        }
        if (wrap_pending_ && !appending_control_) {
            wrap_pending_ = false;
            instruction_template wrapped;
            if (!wrapped.define_wrapped(source, *wrap_template_, error)) return false;
            std::vector<parameter> local;
            auto &merged = merge_depth_ < merge_scratch_.size() ? merge_scratch_[merge_depth_]
                                                                : local;
            merged.assign(operands.begin(), operands.end());
            for (const auto &binding : wrap_bindings_) {
                const auto same = std::find_if(merged.begin(), merged.end(),
                    [&](const parameter &p) { return p.id == binding.id; });
                if (same == merged.end()) merged.push_back(binding);
                else if (same->bits != binding.bits)
                    return fail(error, "Wrapped stencil binding disagrees with its cell");
            }
            return append_merged(wrapped, merged, error);
        }
        const bool fall_through = fall_through_next_;
        fall_through_next_ = false;
        if (has_suffix_) return fail(error, "Cannot append a cell after the block suffix");
        if (!source.ready_) return fail(error, "Unfinished stencil");
        if (source.bytes_.size() > bytes_.max_size() - bytes_.size() - cold_bytes_.size())
            return fail(error, "Stencil sequence size overflow");
        auto &code = bind_scratch_;
        if (!bind_code(source, operands, code, error)) return false;
        if (service_thunk_ == no_thunk &&
            std::any_of(source.patches_.begin(), source.patches_.end(), [](const patch &p) {
                return p.kind == patch_kind::service_link;
            }))
            return fail(error, "Stencil service link without a service thunk");
        const auto value_of = [&](uint64_t id) {
            return std::find_if(operands.begin(), operands.end(), [&](const parameter &p) {
                return p.id == id;
            })->bits;
        };
        const auto bind = [&](const patchable_value &value) {
            if (value.parameter_id == no_parameter) return value.bits;
            return value_of(value.parameter_id);
        };
        for (const auto &site : source.recovery_sites_) {
            const uint64_t index = bind(site.memory.index);
            const uint64_t value = bind(site.memory.value_register);
            if (bind(site.memory.base) >= 31 || (index != no_register && index >= 31) ||
                (value != no_register && value >= 32))
                return fail(error, "Patched recovery register is invalid");
        }

        size_t elided_from = no_body;
        const bool first_cell = has_prefix_ && bodies_.empty();
        if (fall_through && !bodies_.empty()) {
            const auto &previous = bodies_.back();
            if (previous.successor != no_body || previous.exits_to_suffix || previous.elided ||
                previous.end != previous.tail + 4 || previous.end != bytes_.size())
                return fail(error, "Stencil fall-through predecessor is not open");
            elided_from = bodies_.size() - 1;
        } else if (fall_through && (!first_cell || prefix_tail_ + 4 != bytes_.size())) {
            return fail(error, "Stencil fall-through has no open predecessor");
        }
        const bool elide_prefix = fall_through && first_cell;
        size_t start = elided_from != no_body ? bodies_.back().tail
                     : elide_prefix                    ? prefix_tail_ : bytes_.size();
        const size_t hot = source.cold_offset_;
        bytes_.resize(start);
        if (cold_island_due(source, code, start)) {
            if (!place_cold_island())
                return fail(error, "Outlined stencil code is out of branch range");
            start = bytes_.size();
        }
        uint32_t prefix_branch{};
        if (first_cell && !elide_prefix &&
            !successor_word(prefix_tail_, start, true, prefix_branch))
            return fail(error, "Stencil prefix cannot reach its first cell");
        const size_t cold_start = cold_bytes_.size();
        bytes_.insert(bytes_.end(), code.begin(), code.begin() + hot);
        cold_bytes_.insert(cold_bytes_.end(), code.begin() + hot, code.end());
        const auto place = [&](size_t offset, bool cold) {
            return cold ? cold_start + offset - hot : start + offset;
        };
        for (const auto &patch : source.patches_) {
            if (patch.kind == patch_kind::cold_link)
                add_pending_link({patch.offset >= hot, place(patch.offset, patch.offset >= hot),
                                  patch.reg != 0, place(patch.initial_bits, patch.reg != 0),
                                  branch_reach(read_word(code.data() + patch.offset))});
            else if (patch.kind == patch_kind::service_link)
                add_pending_link({patch.offset >= hot, place(patch.offset, patch.offset >= hot),
                                  service_thunk_ == thunk_outlined, service_offset_,
                                  branch_reach(read_word(code.data() + patch.offset))});
        }
        const size_t index = bodies_.size();
        const size_t recovery_begin = recovery_sites_.size();
        for (const auto &site : source.recovery_sites_) {
            const auto &memory = site.memory;
            recovery_sites_.push_back({
                start + site.offset,
                start + site.first_visible_mutation,
                guest_count_,
                site.access_size,
                site.access,
                site.cycle_register,
                {.displacement = static_cast<int64_t>(bind(memory.displacement)),
                 .constant = bind(memory.constant),
                 .base = static_cast<uint16_t>(bind(memory.base)),
                 .index = static_cast<uint16_t>(bind(memory.index)),
                 .scale = memory.scale,
                 .value_register = static_cast<uint8_t>(bind(memory.value_register)),
                 .value_register2 = static_cast<uint8_t>(bind(memory.value_register2)),
                 .constant_value = memory.constant_value}});
        }
        for (const size_t at : source.helper_returns_) {
            const bool outlined = at >= hot;
            helper_returns_.push_back({outlined, place(at, outlined), guest_count_});
        }
        body instance{start, start + hot, start + source.tail_offset_,
                      recovery_begin, source.recovery_sites_.size()};
        instance.guest = !appending_control_;
        for (const auto &site : source.patches_)
            if (site.kind == patch_kind::edge)
                instance.edges.push_back({start + site.offset});
        bodies_.push_back(std::move(instance));
        if (!appending_control_) {
            guest_bodies_.push_back(index);
            ++guest_count_;
        }
        if (elided_from != no_body) {
            auto &previous = bodies_[elided_from];
            previous.end = previous.tail;
            previous.successor = index;
            previous.allow_fallthrough = true;
            previous.elided = true;
        }
        last_elided_from_ = elided_from;
        if (first_cell) {
            if (elide_prefix) prefix_elided_ = true;
            else write_word(bytes_.data() + prefix_tail_, prefix_branch);
            prefix_successor_ = 0;
        }
        host_nzcv_ = source.nzcv_.after(host_nzcv_);
        if (source.nzcv_.what != nzcv_effect::kind::preserves) ++host_nzcv_writes_;
        return true;
    }

    nzcv_effect host_nzcv() const { return host_nzcv_; }
    void forget_host_nzcv() { host_nzcv_ = {}; }
    uint64_t host_nzcv_writes() const { return host_nzcv_writes_; }

    bool append_control(const instruction_template &source,
                        std::span<const parameter> operands, std::string &error) {
        if (bodies_.empty() || !source.recovery_sites_.empty())
            return fail(error, "Invalid stencil control fragment");
        appending_control_ = true;
        const bool result = append(source, operands, error);
        appending_control_ = false;
        return result;
    }

    bool set_prefix(const instruction_template &source,
                    std::span<const parameter> operands, std::string &error) {
        if (has_prefix_ || has_suffix_ || !bytes_.empty() || !bodies_.empty() ||
            wrap_pending_ || fall_through_next_ || !source.recovery_sites_.empty() ||
            source.cold_offset_ != source.size())
            return fail(error, "Invalid stencil block prefix");
        if (has_edges(source)) return fail(error, "Stencil block prefix has interior exits");
        appending_control_ = true;
        const bool appended = append(source, operands, error);
        appending_control_ = false;
        if (!appended) return false;
        prefix_tail_ = bodies_.back().tail;
        bodies_.pop_back();
        has_prefix_ = true;
        return true;
    }

    bool append_suffix(const instruction_template &source,
                       std::span<const parameter> operands, std::string &error) {
        next_offers_.clear();
        if (has_suffix_ || bodies_.empty() || !source.recovery_sites_.empty() ||
            !next_bindings_.empty() || check_transform_)
            return fail(error, "Invalid stencil block suffix");
        if (has_edges(source)) return fail(error, "Stencil block suffix has interior exits");
        appending_control_ = true;
        const bool appended = append(source, operands, error);
        appending_control_ = false;
        if (!appended) return false;
        const size_t suffix_offset = bodies_.back().offset;
        bodies_.pop_back();
        if (last_elided_from_ != no_body) {
            auto &last = bodies_[last_elided_from_];
            last.successor = no_body;
            last.exits_to_suffix = true;
        }
        suffix_offset_ = suffix_offset;
        has_suffix_ = true;
        return merge_cold(error);
    }

    bool link_suffix_to_entry(size_t offset, std::string &error) {
        if (!has_suffix_ || offset % 4 || suffix_offset_ + offset > bytes_.size() - 4 ||
            read_word(bytes_.data() + suffix_offset_ + offset) != 0x14000000u)
            return fail(error, "Invalid stencil suffix loop edge");
        uint32_t branch;
        if (!encode_branch(-static_cast<int64_t>(suffix_offset_ + offset), branch))
            return fail(error, "Stencil suffix loop exceeds AArch64 branch range");
        write_word(bytes_.data() + suffix_offset_ + offset, branch);
        return true;
    }

    bool link_to_suffix(size_t from, bool allow_fallthrough, std::string &error) {
        return link_edge_to_suffix(from, 0, allow_fallthrough, error);
    }

    bool link_edge_to_suffix(size_t from, size_t edge, bool allow_fallthrough,
                             std::string &error) {
        if (!has_suffix_ || from >= bodies_.size())
            return fail(error, "Invalid stencil suffix edge");
        auto &cell = bodies_[from];
        if (edge == 0 && cell.elided)
            return cell.exits_to_suffix || fail(error, "Stencil exit was elided elsewhere");
        if (!valid_edge(cell, edge)) return fail(error, "Invalid stencil outgoing edge");
        if (edge_successor(cell, edge) != no_body || edge_exits(cell, edge) ||
            edge_offset(cell, edge) > bytes_.size() - 4)
            return fail(error, "Stencil cell already has an exit");
        uint32_t branch;
        if (!successor_word(edge_offset(cell, edge), suffix_offset_,
                            allow_fallthrough, branch))
            return fail(error, "Stencil suffix exceeds AArch64 branch range");
        write_word(bytes_.data() + edge_offset(cell, edge), branch);
        edge_fallthrough(cell, edge) = allow_fallthrough;
        edge_exits(cell, edge) = true;
        return true;
    }

    bool link(size_t from, size_t to, bool allow_fallthrough, std::string &error) {
        return link_edge(from, 0, to, allow_fallthrough, error);
    }

    bool link_edge(size_t from, size_t edge, size_t to, bool allow_fallthrough,
                   std::string &error) {
        if (from >= bodies_.size() || to >= bodies_.size())
            return fail(error, "Invalid stencil successor");
        if (!valid_edge(bodies_[from], edge))
            return fail(error, "Invalid stencil outgoing edge");
        const auto &cell = bodies_[from];
        if (edge == 0 && cell.elided)
            return (cell.successor == to && !cell.exits_to_suffix) ||
                   fail(error, "Stencil exit was elided into another body");
        if (edge_exits(cell, edge))
            return fail(error, "Stencil suffix edge cannot be redirected as a cell edge");
        const auto source = edge_offset(cell, edge);
        const auto target = bodies_[to].offset;
        if (bytes_.size() < 4 || source > bytes_.size() - 4 ||
            (edge == 0 && cell.end != source + 4))
            return fail(error, "Invalid stencil exit slot");
        uint32_t branch;
        if (!successor_word(source, target, allow_fallthrough, branch))
            return fail(error, "Stencil successor exceeds AArch64 branch range");
        const size_t old_successor = edge_successor(cell, edge);
        const size_t old_slot = edge_incoming_slot(cell, edge);
        if (old_successor != no_body) {
            if (old_successor >= bodies_.size())
                return fail(error, "Inconsistent stencil outgoing inventory");
            const auto &previous = bodies_[old_successor].incoming;
            if (old_slot >= previous.size() ||
                previous[old_slot] != incoming_patch{from, source, edge})
                return fail(error, "Inconsistent stencil incoming inventory");
            uint32_t current;
            if (!successor_word(source, bodies_[old_successor].offset,
                                edge_fallthrough(cell, edge), current) ||
                read_word(bytes_.data() + source) != current)
                return fail(error, "Stencil exit bytes disagree with inventory");
            if (old_successor == to) {
                edge_fallthrough(bodies_[from], edge) = allow_fallthrough;
                write_word(bytes_.data() + source, branch);
                return true;
            }
            const auto &moved = previous.back();
            if (moved.predecessor >= bodies_.size())
                return fail(error, "Inconsistent stencil moved incoming site");
            const auto &moved_cell = bodies_[moved.predecessor];
            if (!valid_edge(moved_cell, moved.edge) ||
                edge_successor(moved_cell, moved.edge) != old_successor ||
                edge_incoming_slot(moved_cell, moved.edge) != previous.size() - 1 ||
                edge_offset(moved_cell, moved.edge) != moved.offset)
                return fail(error, "Inconsistent stencil moved incoming site");
        } else if (old_slot != no_body) {
            return fail(error, "Inconsistent unlinked stencil cell");
        }
        auto &destination = bodies_[to].incoming;
        if (!reserve_incoming(destination, 1, error)) return false;
        if (old_successor != no_body) {
            auto &previous = bodies_[old_successor].incoming;
            const size_t slot = old_slot;
            const auto moved = previous.back();
            previous[slot] = moved;
            edge_incoming_slot(bodies_[moved.predecessor], moved.edge) = slot;
            previous.pop_back();
        }
        const size_t new_slot = destination.size();
        destination.push_back({from, source, edge});
        edge_successor(bodies_[from], edge) = to;
        edge_incoming_slot(bodies_[from], edge) = new_slot;
        edge_fallthrough(bodies_[from], edge) = allow_fallthrough;
        write_word(bytes_.data() + source, branch);
        return true;
    }

    bool redirect_incoming(size_t old_cell, size_t replacement, std::string &error) {
        if (old_cell >= bodies_.size() || replacement >= bodies_.size())
            return fail(error, "Invalid stencil replacement");
        if (old_cell == replacement) return true;
        if ((prefix_elided_ && prefix_successor_ == old_cell) ||
            std::any_of(bodies_.begin(), bodies_.end(), [&](const body &cell) {
                return cell.elided && cell.successor == old_cell;
            }))
            return fail(error, "Stencil replacement has a fall-through predecessor");
        struct change { size_t offset; uint32_t word; };
        std::vector<change> changes;
        const auto &old_incoming = bodies_[old_cell].incoming;
        auto &new_incoming = bodies_[replacement].incoming;
        if (bytes_.size() < 4 || old_incoming.size() > changes.max_size() ||
            old_incoming.size() > new_incoming.max_size() - new_incoming.size())
            return fail(error, "Stencil incoming inventory overflow");
        try { changes.reserve(old_incoming.size()); }
        catch (const std::bad_alloc &) { return fail(error, "Cannot reserve stencil redirect plan"); }
        uint32_t prefix_change{};
        const bool redirect_prefix = has_prefix_ && prefix_successor_ == old_cell;
        if (redirect_prefix &&
            !successor_word(prefix_tail_, bodies_[replacement].offset, true, prefix_change))
            return fail(error, "Stencil replacement exceeds prefix branch range");
        for (size_t n = 0; n < old_incoming.size(); ++n) {
            const auto &site = old_incoming[n];
            if (site.predecessor >= bodies_.size() ||
                !valid_edge(bodies_[site.predecessor], site.edge) ||
                edge_successor(bodies_[site.predecessor], site.edge) != old_cell ||
                edge_incoming_slot(bodies_[site.predecessor], site.edge) != n ||
                edge_offset(bodies_[site.predecessor], site.edge) != site.offset ||
                site.offset > bytes_.size() - 4)
                return fail(error, "Inconsistent stencil incoming inventory");
            uint32_t current;
            if (!successor_word(site.offset, bodies_[old_cell].offset,
                                edge_fallthrough(bodies_[site.predecessor], site.edge), current) ||
                read_word(bytes_.data() + site.offset) != current)
                return fail(error, "Stencil predecessor bytes disagree with inventory");
            uint32_t word;
            if (!successor_word(site.offset, bodies_[replacement].offset,
                                edge_fallthrough(bodies_[site.predecessor], site.edge), word))
                return fail(error, "Stencil replacement exceeds AArch64 branch range");
            changes.push_back({site.offset, word});
        }
        if (!reserve_incoming(new_incoming, old_incoming.size(), error)) return false;
        for (const auto &site : old_incoming) {
            edge_successor(bodies_[site.predecessor], site.edge) = replacement;
            edge_incoming_slot(bodies_[site.predecessor], site.edge) = new_incoming.size();
            new_incoming.push_back(site);
        }
        bodies_[old_cell].incoming.clear();
        for (const auto &change : changes)
            write_word(bytes_.data() + change.offset, change.word);
        if (redirect_prefix) {
            write_word(bytes_.data() + prefix_tail_, prefix_change);
            prefix_successor_ = replacement;
        }
        return true;
    }

    std::optional<publication> bind_published(uint8_t *code, size_t length,
                                               std::string &error) const {
        if (!interior_edges_linked() || !cold_bytes_.empty()) {
            fail(error, !cold_bytes_.empty()
                ? "Published stencil has unplaced outlined code"
                : "Published stencil has an unlinked interior edge");
            return std::nullopt;
        }
        if (!code || length != bytes_.size() || !length ||
            (reinterpret_cast<uintptr_t>(code) & 3u) ||
            std::memcmp(code, bytes_.data(), length) != 0) {
            fail(error, "Invalid published stencil image");
            return std::nullopt;
        }
        publication result;
        result.base_ = code;
        result.size_ = length;
        result.inventory_ = bodies_;
        result.guest_bodies_ = guest_bodies_;
        result.recovery_sites_ = recovery_sites_;
        for (const auto &mark : helper_returns_) {
            if (mark.outlined) {
                fail(error, "Published stencil has an unplaced helper return");
                return std::nullopt;
            }
            result.helper_returns_.push_back({mark.offset, mark.cell});
        }
        std::sort(result.helper_returns_.begin(), result.helper_returns_.end(),
                  [](const bound_helper_return &a, const bound_helper_return &b) {
                      return a.offset < b.offset;
                  });
        return result;
    }

    std::optional<publication> publish_thunk(MIR_context_t context,
                                              std::span<const uint8_t> prefix,
                                              std::string &error) const {
        if (!context || bytes_.empty() || !interior_edges_linked() || !cold_bytes_.empty() ||
            MIR_get_thunk_prefix_size(context) != prefix.size()) {
            fail(error, !interior_edges_linked()
                ? "Published stencil has an unlinked interior edge"
                : "Stencil publication prefix disagrees with MIR context");
            return std::nullopt;
        }
        uint8_t *entry = _MIR_publish_thunk(context, bytes_.data(), bytes_.size());
        if (!entry) {
            fail(error, "Cannot allocate executable stencil sequence");
            return std::nullopt;
        }
        if (!prefix.empty())
            MIR_update_thunk_prefix(context, entry, 0, prefix.data(), prefix.size());
        return bind_published(entry, bytes_.size(), error);
    }

    std::optional<publication> publish(code_arena &arena, std::span<const uint8_t> prefix,
                                       size_t alignment, std::string &error) const {
        if (bytes_.empty() || !interior_edges_linked() || !cold_bytes_.empty()) {
            fail(error, !interior_edges_linked()
                ? "Published stencil has an unlinked interior edge"
                : "Stencil sequence is not publishable");
            return std::nullopt;
        }
        uint8_t *entry = arena.publish(prefix, bytes_, alignment);
        if (!entry) {
            fail(error, "Cannot allocate executable stencil sequence");
            return std::nullopt;
        }
        return bind_published(entry, bytes_.size(), error);
    }

    std::span<const uint8_t> bytes() const { return bytes_; }
    std::span<const body> bodies() const { return bodies_; }
    size_t cold_islands() const { return cold_islands_; }
    size_t guest_count() const { return guest_count_; }
    size_t guest_body(size_t cell) const {
        return cell < guest_bodies_.size() ? guest_bodies_[cell] : no_body;
    }

    std::span<const bound_recovery_site> recovery_sites() const { return recovery_sites_; }

    bool merge_cold(std::string &error) {
        if (cold_bytes_.empty() && pending_links_.empty()) return true;
        if (cold_bytes_.size() > bytes_.max_size() - bytes_.size())
            return fail(error, "Stencil sequence size overflow");
        const size_t base = bytes_.size();
        auto &words = relocated_scratch_;
        words.clear();
        for (const auto &link : pending_links_) {
            const size_t source = link.source_cold ? base + link.source : link.source;
            const size_t target = link.target_cold ? base + link.target : link.target;
            uint32_t word = read_word(link.source_cold ? cold_bytes_.data() + link.source
                                                       : bytes_.data() + link.source);
            if (!relocate_branch(word, static_cast<int64_t>(target) -
                                       static_cast<int64_t>(source)))
                return fail(error, "Outlined stencil code is out of branch range");
            words.push_back(word);
        }
        bytes_.insert(bytes_.end(), cold_bytes_.begin(), cold_bytes_.end());
        for (size_t n = 0; n < pending_links_.size(); ++n) {
            const auto &link = pending_links_[n];
            write_word(bytes_.data() + (link.source_cold ? base + link.source : link.source),
                       words[n]);
        }
        for (auto &mark : helper_returns_)
            if (mark.outlined) {
                mark.offset += base;
                mark.outlined = false;
            }
        if (service_thunk_ == thunk_outlined) {
            service_offset_ += base;
            service_thunk_ = thunk_placed;
        }
        cold_bytes_.clear();
        pending_links_.clear();
        island_limit_ = no_island_limit;
        return true;
    }

    static constexpr size_t service_thunk_cell = SIZE_MAX;
    bool has_service_thunk() const { return service_thunk_ != no_thunk; }
    bool set_service_thunk(const instruction_template &source,
                           std::span<const parameter> operands, std::string &error) {
        if (service_thunk_ != no_thunk) return true;
        if (!source.ready_ || !source.recovery_sites_.empty() ||
            std::any_of(source.patches_.begin(), source.patches_.end(), [](const patch &p) {
                return p.kind == patch_kind::edge || p.kind == patch_kind::service_link;
            }))
            return fail(error, "Invalid stencil service thunk");
        std::vector<uint8_t> code;
        if (!bind_code(source, operands, code, error)) return false;
        service_offset_ = cold_bytes_.size();
        cold_bytes_.insert(cold_bytes_.end(), code.begin(), code.end());
        for (const size_t at : source.helper_returns_)
            helper_returns_.push_back({true, service_offset_ + at, service_thunk_cell});
        service_thunk_ = thunk_outlined;
        return true;
    }

private:
    static bool bind_code(const instruction_template &source, std::span<const parameter> operands,
                          std::vector<uint8_t> &code, std::string &error) {
        const size_t count = source.parameter_slots_.size();
        uint64_t local_values[64];
        bool local_bound[64];
        std::unique_ptr<uint64_t[]> heap_values;
        std::unique_ptr<bool[]> heap_bound;
        uint64_t *values = local_values;
        bool *bound = local_bound;
        if (count > 64) {
            heap_values = std::make_unique<uint64_t[]>(count);
            heap_bound = std::make_unique<bool[]>(count);
            values = heap_values.get();
            bound = heap_bound.get();
        }
        std::fill(bound, bound + count, false);
        size_t filled = 0;
        for (const auto &operand : operands) {
            const size_t slot = source.parameter_slot(operand.id);
            if (slot == instruction_template::no_slot)
                return fail(error, "Unknown stencil operand binding");
            if (bound[slot]) return fail(error, "Duplicate stencil operand binding");
            bound[slot] = true;
            values[slot] = operand.bits;
            ++filled;
        }
        if (filled != count) return fail(error, "Missing stencil operand binding");
        code.assign(source.bytes_.begin(), source.bytes_.end());
        for (size_t p = 0; p < source.patches_.size(); ++p) {
            const auto &patch = source.patches_[p];
            if (!instruction_template::parameter_patch(patch.kind)) continue;
            if (patch.kind == patch_kind::constant64 || patch.kind == patch_kind::constant32)
                continue;
            const auto value = values[source.patch_slots_[p]];
            auto *location = code.data() + patch.offset;
            const uint32_t word = read_word(location);
            uint32_t mask{}, encoded{};
            if (patch.kind == patch_kind::a64_rd) {
                if (value >= 31) return fail(error, "AArch64 Rd binding is not a GPR");
                mask = 0x1fu;
                encoded = static_cast<uint32_t>(value);
            } else if (patch.kind == patch_kind::a64_rn) {
                if (value >= 31) return fail(error, "AArch64 Rn binding is not a GPR");
                mask = 0x3e0u;
                encoded = static_cast<uint32_t>(value) << 5;
            } else if (patch.kind == patch_kind::a64_rm) {
                if (value >= 31) return fail(error, "AArch64 Rm binding is not a GPR");
                mask = 0x001f0000u;
                encoded = static_cast<uint32_t>(value) << 16;
            } else if (patch.kind == patch_kind::a64_word) {
                if (value > UINT32_MAX) return fail(error, "AArch64 word binding is out of range");
                mask = UINT32_MAX;
                encoded = static_cast<uint32_t>(value);
            } else if (patch.kind == patch_kind::a64_imm16) {
                if (value > 0xffffu) return fail(error, "AArch64 imm16 binding is out of range");
                mask = 0x001fffe0u;
                encoded = static_cast<uint32_t>(value) << 5;
            } else {
                const uint64_t scale_mask = (uint64_t{1} << patch.scale_log2) - 1;
                if ((value & scale_mask) || (value >> patch.scale_log2) >= 4096) {
                    error = "AArch64 unsigned-offset binding is out of range (parameter " +
                            std::to_string(patch.parameter_id) + ", scale " +
                            std::to_string(patch.scale_log2) + ")";
                    return false;
                }
                mask = 0x003ffc00u;
                encoded = static_cast<uint32_t>(value >> patch.scale_log2) << 10;
            }
            write_word(location, (word & ~mask) | encoded);
        }
        for (size_t p = 0; p < source.patches_.size(); ++p) {
            const auto &patch = source.patches_[p];
            if (patch.kind != patch_kind::constant64 && patch.kind != patch_kind::constant32) continue;
            auto *location = code.data() + patch.offset;
            const auto value = values[source.patch_slots_[p]];
            const auto reg = static_cast<uint8_t>(read_word(location) & 0x1fu);
            if (patch.kind == patch_kind::constant64) {
                write_constant64(location, reg, value);
            } else {
                if (value > UINT32_MAX) return fail(error, "32-bit constant binding is out of range");
                write_constant32(location, reg, static_cast<uint32_t>(value));
            }
        }
        return true;
    }

    std::vector<uint8_t> bind_scratch_;
    std::array<std::vector<parameter>, 6> merge_scratch_;
    size_t merge_depth_{};
    std::vector<uint32_t> relocated_scratch_;
    bool append_merged(const instruction_template &source, std::vector<parameter> &merged,
                       std::string &error) {
        ++merge_depth_;
        const bool ok = append(source, merged, error);
        --merge_depth_;
        return ok;
    }
    struct pending_link {
        bool source_cold{};
        size_t source{};
        bool target_cold{};
        size_t target{};
        uint64_t reach{uint64_t{1} << 15};
    };
    static constexpr int64_t no_island_limit = INT64_MAX;
    static uint64_t island_reach(uint64_t reach) { return reach - reach / 4; }
    void add_pending_link(const pending_link &link) {
        pending_links_.push_back(link);
        if (link.source_cold == link.target_cold) return;
        const size_t inline_end = link.source_cold ? link.target : link.source;
        const size_t outlined_end = link.source_cold ? link.source : link.target;
        island_limit_ = std::min(island_limit_,
            static_cast<int64_t>(inline_end + island_reach(link.reach)) -
                static_cast<int64_t>(outlined_end));
    }

    bool cold_island_due(const instruction_template &source, std::span<const uint8_t> code,
                         size_t start) const {
        if (cold_bytes_.empty()) return false;
        const size_t hot = source.cold_offset_;
        const size_t base = start + hot + 4;
        if (static_cast<int64_t>(base) > island_limit_) return true;
        const auto beyond = [](size_t from, size_t to, uint64_t reach) {
            const uint64_t distance = from > to ? from - to : to - from;
            return distance > island_reach(reach);
        };
        for (const auto &patch : source.patches_) {
            if (patch.kind != patch_kind::cold_link) continue;
            const bool from_cold = patch.offset >= hot, to_cold = patch.reg != 0;
            const auto at = [&](size_t offset, bool cold) {
                return cold ? base + cold_bytes_.size() + offset - hot : start + offset;
            };
            if (beyond(at(patch.offset, from_cold), at(patch.initial_bits, to_cold),
                       branch_reach(read_word(code.data() + patch.offset))))
                return true;
        }
        return false;
    }

    bool place_cold_island() {
        const size_t at = bytes_.size(), base = at + 4;
        uint32_t over{};
        encode_branch(static_cast<int64_t>(4 + cold_bytes_.size()), over);
        bytes_.resize(base);
        write_word(bytes_.data() + at, over);
        bytes_.insert(bytes_.end(), cold_bytes_.begin(), cold_bytes_.end());
        for (const auto &link : pending_links_) {
            const size_t source = link.source_cold ? base + link.source : link.source;
            const size_t target = link.target_cold ? base + link.target : link.target;
            uint32_t word = read_word(bytes_.data() + source);
            if (!relocate_branch(word, static_cast<int64_t>(target) -
                                       static_cast<int64_t>(source)))
                return false;
            write_word(bytes_.data() + source, word);
        }
        for (auto &mark : helper_returns_)
            if (mark.outlined) {
                mark.offset += base;
                mark.outlined = false;
            }
        if (service_thunk_ == thunk_outlined) {
            service_offset_ += base;
            service_thunk_ = thunk_placed;
        }
        ++cold_islands_;
        cold_bytes_.clear();
        pending_links_.clear();
        island_limit_ = no_island_limit;
        return true;
    }

    bool interior_edges_linked() const {
        for (const auto &cell : bodies_)
            for (const auto &edge : cell.edges)
                if (edge.successor == no_body && !edge.exits_to_suffix) return false;
        return true;
    }

    static bool valid_edge(const body &cell, size_t edge) {
        return edge == 0 || edge - 1 < cell.edges.size();
    }

    static size_t edge_offset(const body &cell, size_t edge) {
        return edge ? cell.edges[edge - 1].offset : cell.tail;
    }

    static size_t edge_successor(const body &cell, size_t edge) {
        return edge ? cell.edges[edge - 1].successor : cell.successor;
    }

    static size_t &edge_successor(body &cell, size_t edge) {
        return edge ? cell.edges[edge - 1].successor : cell.successor;
    }

    static size_t edge_incoming_slot(const body &cell, size_t edge) {
        return edge ? cell.edges[edge - 1].incoming_slot : cell.incoming_slot;
    }

    static size_t &edge_incoming_slot(body &cell, size_t edge) {
        return edge ? cell.edges[edge - 1].incoming_slot : cell.incoming_slot;
    }

    static bool edge_fallthrough(const body &cell, size_t edge) {
        return edge ? cell.edges[edge - 1].allow_fallthrough : cell.allow_fallthrough;
    }

    static bool &edge_fallthrough(body &cell, size_t edge) {
        return edge ? cell.edges[edge - 1].allow_fallthrough : cell.allow_fallthrough;
    }

    static bool edge_exits(const body &cell, size_t edge) {
        return edge ? cell.edges[edge - 1].exits_to_suffix : cell.exits_to_suffix;
    }

    static bool &edge_exits(body &cell, size_t edge) {
        return edge ? cell.edges[edge - 1].exits_to_suffix : cell.exits_to_suffix;
    }

    static bool has_edges(const instruction_template &source) {
        return std::any_of(source.patches_.begin(), source.patches_.end(),
                           [](const patch &site) { return site.kind == patch_kind::edge; });
    }

    static bool reserve_incoming(std::vector<incoming_patch> &sites, size_t extra,
                                 std::string &error) {
        const size_t maximum = sites.max_size();
        if (extra > maximum - sites.size())
            return fail(error, "Stencil incoming inventory overflow");
        const size_t required = sites.size() + extra;
        if (required <= sites.capacity()) return true;
        const size_t doubled = sites.capacity() > maximum / 2
            ? maximum : std::max<size_t>(1, sites.capacity() * 2);
        try { sites.reserve(std::max(required, doubled)); }
        catch (const std::bad_alloc &) { return fail(error, "Cannot reserve stencil incoming sites"); }
        return true;
    }

    static bool successor_word(size_t source, size_t target, bool allow_fallthrough,
                               uint32_t &word) {
        if (allow_fallthrough && target == source + 4) {
            word = 0xd503201fu;
            return true;
        }
        const uint64_t distance = source > target ? source - target : target - source;
        return distance <= (uint64_t{1} << 27) &&
            encode_branch(source > target ? -static_cast<int64_t>(distance)
                                          : static_cast<int64_t>(distance), word);
    }

    static bool fail(std::string &error, const char *message) {
        error = message;
        return false;
    }
    std::vector<uint8_t> bytes_;
    std::vector<body> bodies_;
    std::vector<bound_recovery_site> recovery_sites_;
    size_t prefix_tail_{no_body}, prefix_successor_{no_body}, suffix_offset_{no_body};
    size_t guest_count_{};
    std::vector<size_t> guest_bodies_;
    std::vector<uint8_t> cold_bytes_;
    std::vector<pending_link> pending_links_;
    int64_t island_limit_{no_island_limit};
    size_t cold_islands_{};
    enum thunk_state : uint8_t { no_thunk, thunk_outlined, thunk_placed };
    thunk_state service_thunk_{no_thunk};
    size_t service_offset_{};
    struct helper_mark {
        bool outlined{};
        size_t offset{};
        size_t cell{};
    };
    std::vector<helper_mark> helper_returns_;
    size_t last_elided_from_{no_body};
    const instruction_template *wrap_template_{};
    std::vector<parameter> wrap_bindings_;
    std::vector<parameter> next_bindings_, next_offers_, check_offers_;
    template_transform check_transform_;
    bool wrap_pending_{}, fall_through_next_{}, prefix_elided_{};
    bool has_prefix_{}, has_suffix_{}, appending_control_{};
    nzcv_effect host_nzcv_{};
    uint64_t host_nzcv_writes_{};
};

} // namespace X86::native_ci
