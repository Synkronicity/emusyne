#pragma once

#include <array>
#include <cstdint>
#include <cstring>

namespace X86::host_fault {

struct access {
    enum class form : std::uint8_t { store, rmw, load, string };
    form kind{form::store};
    std::uint64_t address{};
    std::uint8_t size{};
    bool store{};
    std::array<std::uint8_t, 16> bytes{};
    // MASKMOVQ/MASKMOVDQU store a subset.
    std::uint16_t mask{0xffffu};
    std::uint8_t length{};
    std::uint8_t opcode{}, sub{}, reg{};
    bool two_byte{}, rex{}, op16{}, rex_w{}, repeat_prefix{};
    std::uint64_t source{};
    bool fpu_image{};
    bool flags_written{};
    std::uint64_t flags{};
    std::uint8_t reg_write{0xffu}, reg_write_size{};
    std::uint64_t reg_value{};
    bool string_step{}, repeat{};
    std::uint64_t rsi{}, rdi{}, rcx{};
    alignas(16) std::array<std::uint8_t, 512> fpu_after{};
};


[[nodiscard]] inline bool decode_ci_scalar(std::uint32_t instruction,
                                            const std::uint64_t *gprs,
                                            access &out) {
    out = {};
    if (!gprs) return false;

    std::uint8_t size{};
    bool store{};
    // Bits 21:10 are the unsigned byte offset. Including them in the mask
    // rejects every nonzero offset as well as other addressing/writeback forms.
    switch (instruction & 0xfffffc00u) {
        case 0x39400000u: size = 1; break; // LDRB Wt,[Xn|SP]
        case 0x79400000u: size = 2; break; // LDRH Wt,[Xn|SP]
        case 0xb9400000u: size = 4; break; // LDR Wt,[Xn|SP]
        case 0xf9400000u: size = 8; break; // LDR Xt,[Xn|SP]
        case 0x39000000u: size = 1; store = true; break; // STRB
        case 0x79000000u: size = 2; store = true; break; // STRH
        case 0xb9000000u: size = 4; store = true; break; // STR Wt
        case 0xf9000000u: size = 8; store = true; break; // STR Xt
        default: return false;
    }
    const std::uint32_t rt = instruction & 31u;
    const std::uint32_t rn = (instruction >> 5) & 31u;
    out.address = gprs[rn]; // register 31 is SP for the base operand
    out.size = size;
    out.store = store;
    if (store) {
        // Register 31 is ZR for the data operand. The guest RAM bytes are little-endian.
        const std::uint64_t value = rt == 31u ? 0 : gprs[rt];
        for (std::uint8_t n = 0; n < size; ++n)
            out.bytes[n] = static_cast<std::uint8_t>(value >> (n * 8));
    }
    return true;
}

struct span {
    std::uint32_t linear{};
    std::uint8_t offset{}, size{};
};

[[nodiscard]] inline bool split_linear(std::uint32_t linear, std::uint8_t size,
                                       std::array<span, 2> &parts,
                                       std::uint8_t &count) {
    parts = {};
    count = 0;
    if (!size || size > 16) return false;
    if (static_cast<std::uint64_t>(linear) + size - 1 > 0xffffffffull)
        return false;
    const std::uint32_t first = 0x1000u - (linear & 0xfffu);
    if (size <= first) {
        parts[0] = {linear, 0, size};
        count = 1;
    } else {
        parts[0] = {linear, 0, static_cast<std::uint8_t>(first)};
        parts[1] = {linear + first, static_cast<std::uint8_t>(first),
                    static_cast<std::uint8_t>(size - first)};
        count = 2;
    }
    return true;
}

struct backing_span {
    const std::uint8_t *bytes{};
    std::uint32_t available{};
};

struct rep_batch_snapshot {
    std::uint32_t ecx{}, esi{}, edi{};
    bool pending{};

    [[nodiscard]] bool publish(std::uint32_t &cx, std::uint32_t &si,
                               std::uint32_t &di, std::uint32_t completed,
                               std::uint32_t width, bool source) {
        if (pending || (width != 1 && width != 2 && width != 4) ||
            completed >= cx || completed >= 4096u / width) return false;
        if (!completed) return true;
        ecx = cx; esi = si; edi = di; pending = true;
        cx -= completed;
        if (source) si += completed * width;
        di += completed * width;
        return true;
    }

    void resume(std::uint32_t &cx, std::uint32_t &si, std::uint32_t &di) {
        if (!pending) return;
        cx = ecx; si = esi; di = edi;
        pending = false;
    }

    void abandon() { pending = false; }
};

[[nodiscard]] inline bool store_matches_validated_backing(
    const access &store, const std::array<span, 2> &parts, std::uint8_t count,
    const std::array<backing_span, 2> &backing, bool permissions_validated) {
    if (!permissions_validated || !store.store || !store.size || store.size > 16 ||
        (count != 1 && count != 2)) return false;
    std::uint8_t next = 0;
    for (std::uint8_t part = 0; part < count; ++part) {
        if (!parts[part].size || parts[part].offset != next ||
            parts[part].size > store.size - next || !backing[part].bytes ||
            backing[part].available < parts[part].size) return false;
        next = static_cast<std::uint8_t>(next + parts[part].size);
    }
    if (next != store.size) return false;
    for (std::uint8_t part = 0; part < count; ++part)
        for (std::uint8_t n = 0; n < parts[part].size; ++n) {
            const std::uint8_t at = static_cast<std::uint8_t>(parts[part].offset + n);
            if ((store.mask >> at & 1u) && backing[part].bytes[n] != store.bytes[at])
                return false;
        }
    return true;
}

#if defined(__x86_64__)
// x86-64 host encoding order
enum : u32 { rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi };
inline constexpr u32 fxsave_mm = 32, fxsave_xmm = 160;
inline constexpr std::uint64_t status_flags = 0x8d5; // CF PF AF ZF SF OF

[[nodiscard]] inline bool condition_holds(u32 cc, std::uint64_t flags) {
    const bool cf = flags & 1, pf = flags & 4, zf = flags & 0x40, sf = flags & 0x80,
               of = flags & 0x800;
    bool r{};
    switch (cc >> 1) {
        case 0: r = of; break;
        case 1: r = cf; break;
        case 2: r = zf; break;
        case 3: r = cf || zf; break;
        case 4: r = sf; break;
        case 5: r = pf; break;
        case 6: r = sf != of; break;
        default: r = zf || sf != of; break;
    }
    return (cc & 1) ? !r : r;
}

// x86-64 byte naming: without REX, 4..7 name AH..BH.
[[nodiscard]] inline std::uint64_t register_value(const std::uint64_t *gprs, u32 r,
                                                  u32 size, bool rex) {
    if (size == 1 && !rex && r >= 4 && r < 8) return (gprs[r - 4] >> 8) & 0xffu;
    return gprs[r];
}

// x86-64 register write: 8/16-bit writes merge, 32-bit writes zero-extend.
inline void write_register(std::uint64_t *gprs, u32 r, u32 size, std::uint64_t value,
                           bool rex) {
    if (size == 1) {
        if (!rex && r >= 4 && r < 8)
            gprs[r - 4] = (gprs[r - 4] & ~0xff00ull) | ((value & 0xffu) << 8);
        else gprs[r] = (gprs[r] & ~0xffull) | (value & 0xffu);
    } else if (size == 2) gprs[r] = (gprs[r] & ~0xffffull) | (value & 0xffffu);
    else if (size == 4) gprs[r] = value & 0xffffffffull;
    else gprs[r] = value;
}

[[nodiscard]] inline u32 x87_store(std::uint8_t opcode, u32 sub,
                                        std::uint8_t *image, std::uint8_t *out) {
    alignas(16) std::uint8_t host[512];
    alignas(16) std::uint8_t buffer[16]{};
#define X86_HOST_FAULT_X87(insn, bytes)                                                   \
    do {                                                                                  \
        asm volatile("fxsave64 %[host]\n\tfxrstor64 %[image]\n\t" insn " %[buffer]\n\t"   \
                     "fxsave64 %[image]\n\tfxrstor64 %[host]"                             \
                     : [image] "+m"(*reinterpret_cast<std::uint8_t (*)[512]>(image)),      \
                       [buffer] "=m"(buffer), [host] "=m"(host)                           \
                     :                                                                    \
                     : "memory");                                                         \
        std::memcpy(out, buffer, bytes);                                                  \
        return bytes;                                                                     \
    } while (0)
    switch ((static_cast<u32>(opcode) << 3) | sub) {
        case (0xd9u << 3) | 2: X86_HOST_FAULT_X87("fsts", 4);
        case (0xd9u << 3) | 3: X86_HOST_FAULT_X87("fstps", 4);
        case (0xd9u << 3) | 7: X86_HOST_FAULT_X87("fnstcw", 2);
        case (0xddu << 3) | 1: X86_HOST_FAULT_X87("fisttpll", 8);
        case (0xddu << 3) | 2: X86_HOST_FAULT_X87("fstl", 8);
        case (0xddu << 3) | 3: X86_HOST_FAULT_X87("fstpl", 8);
        case (0xddu << 3) | 7: X86_HOST_FAULT_X87("fnstsw", 2);
        case (0xdbu << 3) | 1: X86_HOST_FAULT_X87("fisttpl", 4);
        case (0xdbu << 3) | 2: X86_HOST_FAULT_X87("fistl", 4);
        case (0xdbu << 3) | 3: X86_HOST_FAULT_X87("fistpl", 4);
        case (0xdbu << 3) | 7: X86_HOST_FAULT_X87("fstpt", 10);
        case (0xdfu << 3) | 1: X86_HOST_FAULT_X87("fisttps", 2);
        case (0xdfu << 3) | 2: X86_HOST_FAULT_X87("fists", 2);
        case (0xdfu << 3) | 3: X86_HOST_FAULT_X87("fistps", 2);
        case (0xdfu << 3) | 6: X86_HOST_FAULT_X87("fbstp", 10);
        case (0xdfu << 3) | 7: X86_HOST_FAULT_X87("fistpll", 8);
        default: return 0;
    }
#undef X86_HOST_FAULT_X87
}

// MMX register n is physical x87 register n; FXSAVE stores the stack in ST order. An MMX
// store also sets TOP=0 and tags every register valid.
[[nodiscard]] inline const std::uint8_t *mmx_register(u32 n, const std::uint8_t *image,
                                                      access &out) {
    std::uint16_t fsw{};
    std::memcpy(&fsw, image + 2, 2);
    const u32 top = (fsw >> 11) & 7u;
    if (top || image[4] != 0xffu) {
        std::memcpy(out.fpu_after.data(), image, 512);
        for (u32 r = 0; r < 8; ++r)
            std::memcpy(out.fpu_after.data() + fxsave_mm + 16 * r,
                        image + fxsave_mm + 16 * ((r - top) & 7u), 16);
        fsw = static_cast<std::uint16_t>(fsw & ~0x3800u);
        std::memcpy(out.fpu_after.data() + 2, &fsw, 2);
        out.fpu_after[4] = 0xffu;
        out.fpu_image = true;
    }
    return image + fxsave_mm + 16 * ((n - top) & 7u);
}

[[nodiscard]] inline bool decode_x64_access(const std::uint8_t *code, const std::uint64_t *gprs,
                                            std::uint64_t flags, const std::uint8_t *image,
                                            access &out, std::uint64_t fs_base = 0) {
    out.kind = access::form::store;
    out.address = 0;
    out.size = 0;
    out.store = false;
    out.bytes = {};
    out.mask = 0xffffu;
    out.length = 0;
    out.fpu_image = false;
    out.flags_written = false;
    out.reg_write = 0xffu;
    out.string_step = out.repeat = false;
    if (!code || !gprs) return false;
    const std::uint8_t *p = code;
    bool op16 = false, rep_f2 = false, rep_f3 = false, rex_seen = false, fs = false;
    u32 rex = 0;
    for (;;) {
        const std::uint8_t b = *p;
        if (b == 0x66) op16 = true;
        else if (b == 0xf2) rep_f2 = true;
        else if (b == 0xf3) rep_f3 = true;
        else if (b == 0xf0) { } // LOCK
        else if (b == 0x2e || b == 0x36 || b == 0x3e || b == 0x26) { } // ignored in long mode
        else if (b == 0x64) fs = true;
        else break;
        if (++p - code > 4) return false;
    }
    if ((*p & 0xf0) == 0x40) { rex = *p++ & 15u; rex_seen = true; }
    const bool w = rex & 8;
    std::uint8_t op = *p++;
    bool two = false;
    if (op == 0x0f) { two = true; op = *p++; }
    const u32 width = w ? 8 : op16 ? 2 : 4;
    out.opcode = op;
    out.two_byte = two;
    out.rex = rex_seen;
    out.op16 = op16;
    out.rex_w = w;
    out.repeat_prefix = rep_f3 || rep_f2;
    // String stores address [RDI] and carry no ModRM.
    if (!two && (op == 0xaa || op == 0xab || op == 0xa4 || op == 0xa5)) {
        if (rep_f2) return false;
        out.kind = access::form::string;
        out.address = gprs[rdi];
        out.size = static_cast<std::uint8_t>((op & 1) ? width : 1);
        out.store = true;
        out.length = static_cast<std::uint8_t>(p - code);
        return true;
    }
    const std::uint8_t modrm = *p++;
    const u32 mod = modrm >> 6, reg = ((modrm >> 3) & 7u) | ((rex & 4) ? 8u : 0u),
                   rm = modrm & 7u;
    const u32 sub = (modrm >> 3) & 7u;
    out.sub = static_cast<std::uint8_t>(sub);
    out.reg = static_cast<std::uint8_t>(reg);
    const bool maskmov = two && op == 0xf7;
    std::uint64_t address{};
    if (maskmov) {
        if (mod != 3) return false;
        address = gprs[rdi];
    } else {
        if (mod == 3) return false;
        if (rm == 4) {
            const std::uint8_t sib = *p++;
            const u32 scale = sib >> 6, index = ((sib >> 3) & 7u) | ((rex & 2) ? 8u : 0u),
                           base = (sib & 7u) | ((rex & 1) ? 8u : 0u);
            if ((sib & 7u) == 5 && mod == 0) {
                std::int32_t d{};
                std::memcpy(&d, p, 4);
                p += 4;
                address = static_cast<std::uint64_t>(static_cast<std::int64_t>(d));
            } else {
                address = gprs[base];
            }
            if (index != 4) address += gprs[index] << scale;
        } else if (rm == 5 && mod == 0) {
            return false; // RIP-relative
        } else {
            address = gprs[rm | ((rex & 1) ? 8u : 0u)];
        }
        if (mod == 1) {
            address += static_cast<std::uint64_t>(
                static_cast<std::int64_t>(static_cast<std::int8_t>(*p)));
            p += 1;
        } else if (mod == 2) {
            std::int32_t d{};
            std::memcpy(&d, p, 4);
            p += 4;
            address += static_cast<std::uint64_t>(static_cast<std::int64_t>(d));
        }
        if (fs) address += fs_base;
    }
    const auto gpr_bytes = [&](u32 r, u32 size) {
        const std::uint64_t value = register_value(gprs, r, size, rex_seen);
        std::memcpy(out.bytes.data(), &value, size);
        return size;
    };
    const auto imm = [&](u32 bytes) {
        std::uint64_t value{};
        if (bytes == 1) value = static_cast<std::uint64_t>(static_cast<std::int8_t>(*p));
        else if (bytes == 2) {
            std::int16_t v{};
            std::memcpy(&v, p, 2);
            value = static_cast<std::uint64_t>(static_cast<std::int64_t>(v));
        } else {
            std::int32_t v{};
            std::memcpy(&v, p, 4);
            value = static_cast<std::uint64_t>(static_cast<std::int64_t>(v));
        }
        p += bytes;
        return value;
    };
    const auto rmw = [&](u32 size, std::uint64_t source) {
        out.kind = access::form::rmw;
        out.source = source;
        return size;
    };
    const auto load = [&](u32 size) {
        out.kind = access::form::load;
        return size;
    };
    const auto xmm = [&](u32 r) { return image + fxsave_xmm + 16 * r; };
    u32 size = 0;
    if (!two) {
        const u32 alu = op >> 3;
        if (op < 0x40 && (op & 7u) < 2 && alu != 7) {
            // ALU r/m,reg (CMP never stores).
            const u32 s = (op & 1) ? width : 1;
            size = rmw(s, register_value(gprs, reg, s, rex_seen));
        } else if (op < 0x40 && (op & 7u) >= 2 && (op & 7u) < 4) {
            // ALU reg,r/m: the destination is a register.
            const u32 s = (op & 1) ? width : 1;
            size = load(s);
        } else switch (op) {
            case 0x80: case 0x82: if (sub == 7) return false; size = rmw(1, imm(1)); break;
            case 0x81: if (sub == 7) return false; size = rmw(width, imm(op16 ? 2 : 4)); break;
            case 0x83: if (sub == 7) return false; size = rmw(width, imm(1)); break;
            case 0x86: size = rmw(1, register_value(gprs, reg, 1, rex_seen)); break;
            case 0x87: size = rmw(width, gprs[reg]); break;
            case 0x88: size = gpr_bytes(reg, 1); break;
            case 0x89: size = gpr_bytes(reg, width); break;
            case 0x8a: size = load(1); break;
            case 0x8b: size = load(width); break;
            case 0xc0: size = rmw(1, *p++ & 0xffu); break;
            case 0xc1: size = rmw(width, *p++ & 0xffu); break;
            case 0xd0: size = rmw(1, 1); break;
            case 0xd1: size = rmw(width, 1); break;
            case 0xd2: size = rmw(1, gprs[rcx] & 0xffu); break;
            case 0xd3: size = rmw(width, gprs[rcx] & 0xffu); break;
            case 0xc6:
                if (sub) return false;
                out.bytes[0] = *p++;
                size = 1;
                break;
            case 0xc7: {
                if (sub) return false;
                const std::uint64_t value = imm(op16 ? 2 : 4);
                size = width;
                std::memcpy(out.bytes.data(), &value, size);
                break;
            }
            case 0xf6: case 0xf7:
                if (sub != 2 && sub != 3) return false; // NOT / NEG
                size = rmw(op == 0xf6 ? 1 : width, 0);
                break;
            case 0xfe: case 0xff:
                if (sub > 1) return false; // INC / DEC
                size = rmw(op == 0xfe ? 1 : width, 0);
                break;
            case 0xd9: case 0xdb: case 0xdd: case 0xdf: {
                if (!image) return false;
                std::memcpy(out.fpu_after.data(), image, 512);
                size = x87_store(op, sub, out.fpu_after.data(), out.bytes.data());
                if (!size) return false;
                out.fpu_image = true;
                break;
            }
            default: return false;
        }
    } else {
        const bool plain = !op16 && !rep_f2 && !rep_f3;
        switch (op) {
            case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
            case 0x98: case 0x99: case 0x9a: case 0x9b: case 0x9c: case 0x9d: case 0x9e: case 0x9f:
                out.bytes[0] = condition_holds(op & 15u, flags) ? 1 : 0;
                size = 1;
                break;
            case 0xc3: size = gpr_bytes(reg, w ? 8 : 4); break; // MOVNTI
            case 0xb0: size = rmw(1, register_value(gprs, reg, 1, rex_seen)); break; // CMPXCHG
            case 0xb1: size = rmw(width, gprs[reg]); break;
            case 0xc0: size = rmw(1, register_value(gprs, reg, 1, rex_seen)); break; // XADD
            case 0xc1: size = rmw(width, gprs[reg]); break;
            case 0xab: case 0xb3: case 0xbb: { // BTS/BTR/BTC with a register bit offset
                // The register offset addresses a bit string.
                const u32 bits = width * 8;
                std::int64_t offset = static_cast<std::int64_t>(gprs[reg]);
                if (width == 2) offset = static_cast<std::int16_t>(offset);
                else if (width == 4) offset = static_cast<std::int32_t>(offset);
                address += static_cast<std::uint64_t>((offset >> (bits == 16 ? 4 : bits == 32 ? 5 : 6)) *
                                                      static_cast<std::int64_t>(width));
                size = rmw(width, static_cast<std::uint64_t>(offset) & (bits - 1));
                break;
            }
            case 0xba: // BTS/BTR/BTC imm8 (BT never stores)
                if (sub < 5) return false;
                size = rmw(width, (*p++ & 0xffu) & (width * 8 - 1));
                break;
            case 0xa4: case 0xac: // SHLD/SHRD imm8
                size = rmw(width, *p++ & 0xffu);
                break;
            case 0xa5: case 0xad: // SHLD/SHRD CL
                size = rmw(width, gprs[rcx] & 0xffu);
                break;
            case 0xb6: size = load(1); break; // MOVZX
            case 0xb7: size = load(2); break;
            case 0xbe: size = load(1); break; // MOVSX
            case 0xbf: size = load(2); break;
            default: {
                if (!image) return false;
                const std::uint8_t *source{};
                u32 high = 0;
                if (op == 0x11 || op == 0x29 || op == 0x2b || op == 0x13 || op == 0x17) {
                    if (op == 0x11) size = rep_f3 ? 4 : rep_f2 ? 8 : 16; // MOVSS/SD/UPS/UPD
                    else if (op == 0x29 || op == 0x2b) {
                        if (rep_f2 || rep_f3) return false;
                        size = 16; // MOVAPS/APD, MOVNTPS/PD
                    } else {
                        if (rep_f2 || rep_f3) return false;
                        size = 8; // MOVLPS/LPD, MOVHPS/HPD
                        if (op == 0x17) high = 8;
                    }
                    source = xmm(reg);
                } else if (op == 0x7e) {
                    if (rep_f2 || rep_f3) return false; // F3 0F 7E is a load
                    size = w ? 8 : 4;
                    source = op16 ? xmm(reg) : mmx_register(reg & 7u, image, out);
                } else if (op == 0x7f) {
                    if (rep_f2) return false;
                    if (plain) { size = 8; source = mmx_register(reg & 7u, image, out); }
                    else { size = 16; source = xmm(reg); } // MOVDQA / MOVDQU
                } else if (op == 0xd6) {
                    if (!op16 || rep_f2 || rep_f3) return false;
                    size = 8;
                    source = xmm(reg);
                } else if (op == 0xe7) {
                    if (rep_f2 || rep_f3) return false;
                    if (op16) { size = 16; source = xmm(reg); } // MOVNTDQ
                    else { size = 8; source = mmx_register(reg & 7u, image, out); } // MOVNTQ
                } else if (maskmov) {
                    if (rep_f2 || rep_f3) return false;
                    const std::uint8_t *mask_source{};
                    if (op16) {
                        size = 16;
                        source = xmm(reg);
                        mask_source = xmm(rm | ((rex & 1) ? 8u : 0u));
                    } else {
                        size = 8;
                        source = mmx_register(reg & 7u, image, out);
                        mask_source = mmx_register(rm, image, out);
                    }
                    out.mask = 0;
                    for (u32 n = 0; n < size; ++n)
                        if (mask_source[n] & 0x80u)
                            out.mask = static_cast<std::uint16_t>(out.mask | 1u << n);
                } else {
                    return false;
                }
                std::memcpy(out.bytes.data(), source + high, size);
                break;
            }
        }
    }
    out.address = address;
    out.size = static_cast<std::uint8_t>(size);
    out.store = out.kind != access::form::load;
    out.length = static_cast<std::uint8_t>(p - code);
    return true;
}

#define X86_HOST_FAULT_PRE \
    "pushfq\n\tpop %[t]\n\tand $-0x8d6, %[t]\n\tor %[in], %[t]\n\tpush %[t]\n\tpopfq\n\t"
#define X86_HOST_FAULT_POST "\n\tpushfq\n\tpop %[t]"
#define X86_HOST_FAULT_WORDS(mnemonic, source_operands, ...)                              \
        case 2: asm volatile(X86_HOST_FAULT_PRE mnemonic "w " source_operands("w") "%[m]" \
                             X86_HOST_FAULT_POST : [m] "+m"(v.w), [t] "=&r"(t) __VA_ARGS__); \
                break;                                                                    \
        case 4: asm volatile(X86_HOST_FAULT_PRE mnemonic "l " source_operands("k") "%[m]" \
                             X86_HOST_FAULT_POST : [m] "+m"(v.l), [t] "=&r"(t) __VA_ARGS__); \
                break;                                                                    \
        default: asm volatile(X86_HOST_FAULT_PRE mnemonic "q " source_operands("q") "%[m]" \
                              X86_HOST_FAULT_POST : [m] "+m"(v.q), [t] "=&r"(t) __VA_ARGS__); \
                 break;
#define X86_HOST_FAULT_SIZED(mnemonic, source_operands, ...)                              \
    do {                                                                                  \
        switch (size) {                                                                   \
        case 1: asm volatile(X86_HOST_FAULT_PRE mnemonic "b " source_operands("b") "%[m]" \
                             X86_HOST_FAULT_POST : [m] "+m"(v.b), [t] "=&r"(t) __VA_ARGS__); \
                break;                                                                    \
        X86_HOST_FAULT_WORDS(mnemonic, source_operands, __VA_ARGS__)                      \
        }                                                                                 \
    } while (0)
// Bit-test and double-shift forms have no byte operand.
#define X86_HOST_FAULT_WIDE(mnemonic, source_operands, ...)                               \
    do {                                                                                  \
        switch (size) {                                                                   \
        X86_HOST_FAULT_WORDS(mnemonic, source_operands, __VA_ARGS__)                      \
        }                                                                                 \
    } while (0)
#define X86_HOST_FAULT_REG(mod) "%" mod "[s], "
#define X86_HOST_FAULT_CL(mod) "%%cl, "
#define X86_HOST_FAULT_CL_REG(mod) "%%cl, %" mod "[s], "
#define X86_HOST_FAULT_NONE(mod) ""

[[nodiscard]] inline bool complete_x64_access(access &a, const std::uint8_t *old,
                                              const std::uint64_t *gprs,
                                              std::uint64_t interrupted_flags) {
    union { std::uint8_t b; std::uint16_t w; std::uint32_t l; std::uint64_t q; } v{};
    const u32 size = a.size;
    if (a.kind == access::form::string) {
        const bool movs = a.opcode == 0xa4 || a.opcode == 0xa5;
        if (movs) std::memcpy(a.bytes.data(), reinterpret_cast<const void *>(gprs[rsi]), size);
        else std::memcpy(a.bytes.data(), &gprs[rax], size);
        const std::uint64_t step = (interrupted_flags & 0x400) ? 0 - std::uint64_t{size} : size;
        a.string_step = true;
        a.rdi = gprs[rdi] + step;
        a.rsi = movs ? gprs[rsi] + step : gprs[rsi];
        a.rcx = gprs[rcx];
        if (a.repeat_prefix) {
            a.rcx -= 1;
            a.repeat = a.rcx != 0;
        }
        return true;
    }
    std::memcpy(&v, old, size <= 8 ? size : 8);
    if (a.kind == access::form::load) {
        std::uint64_t value = v.q;
        u32 dest = a.rex_w ? 8 : a.op16 ? 2 : 4;
        if (!a.two_byte) {
            if (a.opcode == 0x8a) dest = 1;
            else if (a.opcode == 0x8b) { }
            else {
                const u32 s = (a.opcode & 1) ? dest : 1;
                std::uint64_t t{}, in = interrupted_flags & status_flags;
                union { std::uint8_t b; std::uint16_t w; std::uint32_t l; std::uint64_t q; } d{};
                d.q = register_value(gprs, a.reg, s, a.rex);
                const std::uint64_t src = v.q;
                const u32 alu = a.opcode >> 3;
#define X86_HOST_FAULT_ALU_REG(insn)                                                       \
    do { switch (s) {                                                                      \
        case 1: asm volatile(X86_HOST_FAULT_PRE insn "b %b[s], %[m]" X86_HOST_FAULT_POST     \
                             : [m] "+m"(d.b), [t] "=&r"(t) : [s] "q"(src), [in] "r"(in) : "cc"); break; \
        case 2: asm volatile(X86_HOST_FAULT_PRE insn "w %w[s], %[m]" X86_HOST_FAULT_POST     \
                             : [m] "+m"(d.w), [t] "=&r"(t) : [s] "r"(src), [in] "r"(in) : "cc"); break; \
        case 4: asm volatile(X86_HOST_FAULT_PRE insn "l %k[s], %[m]" X86_HOST_FAULT_POST     \
                             : [m] "+m"(d.l), [t] "=&r"(t) : [s] "r"(src), [in] "r"(in) : "cc"); break; \
        default: asm volatile(X86_HOST_FAULT_PRE insn "q %q[s], %[m]" X86_HOST_FAULT_POST    \
                              : [m] "+m"(d.q), [t] "=&r"(t) : [s] "r"(src), [in] "r"(in) : "cc"); break; \
    } } while (0)

                switch (alu) {
                    case 0: X86_HOST_FAULT_ALU_REG("add"); break;
                    case 1: X86_HOST_FAULT_ALU_REG("or"); break;
                    case 2: X86_HOST_FAULT_ALU_REG("adc"); break;
                    case 3: X86_HOST_FAULT_ALU_REG("sbb"); break;
                    case 4: X86_HOST_FAULT_ALU_REG("and"); break;
                    case 5: X86_HOST_FAULT_ALU_REG("sub"); break;
                    case 6: X86_HOST_FAULT_ALU_REG("xor"); break;
                    default: X86_HOST_FAULT_ALU_REG("cmp"); break;
                }
#undef X86_HOST_FAULT_ALU_REG
                a.flags_written = true;
                a.flags = (interrupted_flags & ~status_flags) | (t & status_flags);
                if (alu != 7) {
                    a.reg_write = a.reg;
                    a.reg_write_size = static_cast<std::uint8_t>(s);
                    a.reg_value = d.q;
                }
                return true;
            }
        } else if (a.opcode == 0xb6 || a.opcode == 0xb7) {
            value = a.opcode == 0xb6 ? (v.q & 0xffu) : (v.q & 0xffffu);
        } else {
            value = a.opcode == 0xbe
                ? static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int8_t>(v.b)))
                : static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int16_t>(v.w)));
        }
        a.reg_write = a.reg;
        a.reg_write_size = static_cast<std::uint8_t>(dest);
        a.reg_value = value;
        return true;
    }
    if (a.kind != access::form::rmw) return true;
    std::uint64_t t{}, in = interrupted_flags & status_flags;
    std::uint64_t s = a.source;
    const std::uint8_t op = a.opcode;
    bool flags = true;
    if (!a.two_byte) {
        const u32 alu = op < 0x40 ? op >> 3u : a.sub;
        if (op < 0x40 || (op >= 0x80 && op <= 0x83)) {
            switch (alu) {
                case 0: X86_HOST_FAULT_SIZED("add", X86_HOST_FAULT_REG, : [s] "r"(s), [in] "r"(in) : "cc"); break;
                case 1: X86_HOST_FAULT_SIZED("or", X86_HOST_FAULT_REG, : [s] "r"(s), [in] "r"(in) : "cc"); break;
                case 2: X86_HOST_FAULT_SIZED("adc", X86_HOST_FAULT_REG, : [s] "r"(s), [in] "r"(in) : "cc"); break;
                case 3: X86_HOST_FAULT_SIZED("sbb", X86_HOST_FAULT_REG, : [s] "r"(s), [in] "r"(in) : "cc"); break;
                case 4: X86_HOST_FAULT_SIZED("and", X86_HOST_FAULT_REG, : [s] "r"(s), [in] "r"(in) : "cc"); break;
                case 5: X86_HOST_FAULT_SIZED("sub", X86_HOST_FAULT_REG, : [s] "r"(s), [in] "r"(in) : "cc"); break;
                case 6: X86_HOST_FAULT_SIZED("xor", X86_HOST_FAULT_REG, : [s] "r"(s), [in] "r"(in) : "cc"); break;
                default: return false;
            }
        } else if (op == 0x86 || op == 0x87) {
            // XCHG: no flags; the register receives the old operand.
            flags = false;
            a.reg_write = a.reg;
            a.reg_write_size = static_cast<std::uint8_t>(size);
            a.reg_value = v.q;
            v.q = s;
        } else if (op >= 0xc0 && op <= 0xd3) {
            switch (a.sub) {
                case 0: X86_HOST_FAULT_SIZED("rol", X86_HOST_FAULT_CL, : "c"(s), [in] "r"(in) : "cc"); break;
                case 1: X86_HOST_FAULT_SIZED("ror", X86_HOST_FAULT_CL, : "c"(s), [in] "r"(in) : "cc"); break;
                case 2: X86_HOST_FAULT_SIZED("rcl", X86_HOST_FAULT_CL, : "c"(s), [in] "r"(in) : "cc"); break;
                case 3: X86_HOST_FAULT_SIZED("rcr", X86_HOST_FAULT_CL, : "c"(s), [in] "r"(in) : "cc"); break;
                case 4: case 6: X86_HOST_FAULT_SIZED("shl", X86_HOST_FAULT_CL, : "c"(s), [in] "r"(in) : "cc"); break;
                case 5: X86_HOST_FAULT_SIZED("shr", X86_HOST_FAULT_CL, : "c"(s), [in] "r"(in) : "cc"); break;
                default: X86_HOST_FAULT_SIZED("sar", X86_HOST_FAULT_CL, : "c"(s), [in] "r"(in) : "cc"); break;
            }
        } else if (op == 0xf6 || op == 0xf7) {
            if (a.sub == 2) { X86_HOST_FAULT_SIZED("not", X86_HOST_FAULT_NONE, : [in] "r"(in) : "cc"); flags = false; }
            else X86_HOST_FAULT_SIZED("neg", X86_HOST_FAULT_NONE, : [in] "r"(in) : "cc");
        } else if (op == 0xfe || op == 0xff) {
            if (a.sub == 0) X86_HOST_FAULT_SIZED("inc", X86_HOST_FAULT_NONE, : [in] "r"(in) : "cc");
            else X86_HOST_FAULT_SIZED("dec", X86_HOST_FAULT_NONE, : [in] "r"(in) : "cc");
        } else {
            return false;
        }
    } else if (op == 0xb0 || op == 0xb1) {
        // CMPXCHG: RAX is the accumulator.
        std::uint64_t acc = gprs[rax];
        switch (size) {
            case 1: asm volatile(X86_HOST_FAULT_PRE "cmpxchgb %b[s], %[m]" X86_HOST_FAULT_POST
                                 : [m] "+m"(v.b), [t] "=&r"(t), "+a"(acc) : [s] "q"(s), [in] "r"(in) : "cc"); break;
            case 2: asm volatile(X86_HOST_FAULT_PRE "cmpxchgw %w[s], %[m]" X86_HOST_FAULT_POST
                                 : [m] "+m"(v.w), [t] "=&r"(t), "+a"(acc) : [s] "r"(s), [in] "r"(in) : "cc"); break;
            case 4: asm volatile(X86_HOST_FAULT_PRE "cmpxchgl %k[s], %[m]" X86_HOST_FAULT_POST
                                 : [m] "+m"(v.l), [t] "=&r"(t), "+a"(acc) : [s] "r"(s), [in] "r"(in) : "cc"); break;
            default: asm volatile(X86_HOST_FAULT_PRE "cmpxchgq %q[s], %[m]" X86_HOST_FAULT_POST
                                  : [m] "+m"(v.q), [t] "=&r"(t), "+a"(acc) : [s] "r"(s), [in] "r"(in) : "cc"); break;
        }
        a.reg_write = rax;
        a.reg_write_size = 8;
        a.reg_value = acc;
    } else if (op == 0xc0 || op == 0xc1) {
        // XADD: the register receives the old operand.
        const std::uint64_t old_value = v.q;
        X86_HOST_FAULT_SIZED("add", X86_HOST_FAULT_REG, : [s] "r"(s), [in] "r"(in) : "cc");
        a.reg_write = a.reg;
        a.reg_write_size = static_cast<std::uint8_t>(size);
        a.reg_value = old_value;
    } else if (op == 0xab || (op == 0xba && a.sub == 5)) {
        X86_HOST_FAULT_WIDE("bts", X86_HOST_FAULT_REG, : [s] "r"(s), [in] "r"(in) : "cc");
    } else if (op == 0xb3 || (op == 0xba && a.sub == 6)) {
        X86_HOST_FAULT_WIDE("btr", X86_HOST_FAULT_REG, : [s] "r"(s), [in] "r"(in) : "cc");
    } else if (op == 0xbb || (op == 0xba && a.sub == 7)) {
        X86_HOST_FAULT_WIDE("btc", X86_HOST_FAULT_REG, : [s] "r"(s), [in] "r"(in) : "cc");
    } else if (op == 0xa4 || op == 0xa5 || op == 0xac || op == 0xad) {
        // SHLD/SHRD: the register operand is modrm.reg.
        const std::uint64_t count = s;
        s = gprs[a.reg];
        if (op == 0xa4 || op == 0xa5)
            X86_HOST_FAULT_WIDE("shld", X86_HOST_FAULT_CL_REG, : [s] "r"(s), "c"(count), [in] "r"(in) : "cc");
        else
            X86_HOST_FAULT_WIDE("shrd", X86_HOST_FAULT_CL_REG, : [s] "r"(s), "c"(count), [in] "r"(in) : "cc");
    } else {
        return false;
    }
    std::memcpy(a.bytes.data(), &v, size);
    if (flags) {
        a.flags_written = true;
        a.flags = (interrupted_flags & ~status_flags) | (t & status_flags);
    }
    return true;
}
#undef X86_HOST_FAULT_PRE
#undef X86_HOST_FAULT_POST
#undef X86_HOST_FAULT_SIZED
#undef X86_HOST_FAULT_WIDE
#undef X86_HOST_FAULT_WORDS
#undef X86_HOST_FAULT_REG
#undef X86_HOST_FAULT_CL
#undef X86_HOST_FAULT_CL_REG
#undef X86_HOST_FAULT_NONE
#endif

} // namespace X86::host_fault
