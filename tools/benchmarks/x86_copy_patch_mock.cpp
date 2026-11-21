#include "component/cpu/x86/native/baseline/stencil.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#endif

using X86::native_ci::instruction_template;
using X86::native_ci::parameter;
using X86::native_ci::sequence;
using Clock = std::chrono::steady_clock;

namespace {

struct Rng {
    uint32_t state = 0x6d2b79f5u;
    uint32_t next() {
        uint32_t x = state;
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        return state = x;
    }
};

struct Guest {
    uint32_t offset;
    uint8_t expected_len;
    uint8_t mode16;
};
struct Decoded {
    uint32_t pc, imm, disp;
    uint16_t opcode;
    uint8_t len, modrm, sib, prefixes;
};
struct Input {
    std::vector<uint8_t> bytes;
    std::vector<Guest> guests;
    std::vector<Decoded> cached;
};

void emit_num(std::vector<uint8_t> &out, uint32_t n, unsigned width) {
    for (unsigned i = 0; i < width; ++i) out.push_back(uint8_t(n >> (i * 8)));
}

uint32_t read_num(const uint8_t *p, unsigned width) {
    uint32_t n = 0;
    for (unsigned i = 0; i < width; ++i) n |= uint32_t(p[i]) << (8 * i);
    return n;
}

void emit_modrm(std::vector<uint8_t> &out, Rng &rng, bool addr16, unsigned reg,
                bool memory_only = false) {
    const uint32_t r = rng.next();
    const unsigned mod = memory_only ? ((r >> 8) % 3) : ((r >> 8) & 3);
    const unsigned rm = (r >> 13) & 7;
    out.push_back(uint8_t((mod << 6) | (reg << 3) | rm));
    if (mod == 3) return;
    if (addr16) {
        if (mod == 0 && rm == 6) emit_num(out, rng.next(), 2);
        else if (mod == 1) emit_num(out, rng.next(), 1);
        else if (mod == 2) emit_num(out, rng.next(), 2);
    } else {
        if (rm == 4) {
            const unsigned base = (rng.next() >> 7) & 7;
            out.push_back(uint8_t(((rng.next() >> 10) & 0x1f) << 3 | base));
            if (mod == 0 && base == 5) emit_num(out, rng.next(), 4);
        } else if (mod == 0 && rm == 5) emit_num(out, rng.next(), 4);
        if (mod == 1) emit_num(out, rng.next(), 1);
        else if (mod == 2) emit_num(out, rng.next(), 4);
    }
}

void emit_guest(Input &in, Rng &rng, bool mode16) {
    auto &out = in.bytes;
    const uint32_t start = uint32_t(out.size());
    const uint32_t r = rng.next();
    const bool p66 = (r & 7) == 0, p67 = ((r >> 3) & 7) == 0;
    if (p66) out.push_back(0x66);
    if (p67) out.push_back(0x67);
    const bool op16 = mode16 != p66, addr16 = mode16 != p67;
    const unsigned ow = op16 ? 2 : 4;
    const unsigned form = (r >> 8) % 14;
    switch (form) {
    case 0: out.push_back(uint8_t(0x40 | ((r >> 16) & 7))); break; // INC r
    case 1: out.push_back(uint8_t(0xb8 | ((r >> 16) & 7)));
            emit_num(out, rng.next(), ow); break; // MOV r,imm
    case 2: case 3: case 4: case 5: case 6: case 7:
        out.push_back(uint8_t(std::array<unsigned, 6>{0x89, 0x8b, 0x83, 0x81, 0xc7, 0x8d}[form - 2]));
        emit_modrm(out, rng, addr16, form == 4 ? 0 : form == 5 ? 5 : form == 6                                    ? 0 : (r >> 19) & 7,
                   form == 7); // LEA requires a memory addressing form.
        if (form == 4) emit_num(out, rng.next(), 1);
        if (form == 5 || form == 6) emit_num(out, rng.next(), ow);
        break;
    case 8: case 9: case 10:
        out.push_back(0x0f);
        out.push_back(uint8_t(std::array<unsigned, 3>{0xb6, 0xaf, 0xa3}[form - 8]));
        emit_modrm(out, rng, addr16, (r >> 19) & 7);
        break;
    case 11: out.push_back(0x05); emit_num(out, rng.next(), ow); break;
    case 12: out.push_back(0xe9); emit_num(out, rng.next(), ow); break;
    case 13: out.push_back(0x0f); out.push_back(0x84);
             emit_num(out, rng.next(), ow); break;
    }
    const size_t len = out.size() - start;
    if (len == 0 || len > 15) throw std::runtime_error("generator made invalid x86 length");
    in.guests.push_back({start, uint8_t(len), uint8_t(mode16)});
}

Decoded decode(const uint8_t *p, size_t available, uint32_t pc, bool mode16) {
    auto need = [&](size_t at, size_t n) {
        if (at + n > available || at + n > 15) throw std::runtime_error("truncated synthetic x86");
    };
    size_t at = 0;
    bool p66 = false, p67 = false;
    while (at < available && (p[at] == 0x66 || p[at] == 0x67)) {
        const uint8_t b = p[at++];
        if ((b == 0x66 && p66) || (b == 0x67 && p67))
            throw std::runtime_error("duplicate x86 prefix");
        b == 0x66 ? p66 = true : p67 = true;
    }
    need(at, 1);
    const bool op16 = mode16 != p66, addr16 = mode16 != p67;
    const unsigned ow = op16 ? 2 : 4;
    uint16_t op = p[at++];
    if (op == 0x0f) { need(at, 1); op = uint16_t(0x0f00 | p[at++]); }
    bool modrm = false;
    unsigned immw = 0;
    if ((op >= 0x40 && op <= 0x47)) { }
    else if (op >= 0xb8 && op <= 0xbf) immw = ow;
    else if (op == 0x89 || op == 0x8b || op == 0x8d || op == 0x83 ||
             op == 0x81 || op == 0xc7 || op == 0x0fb6 || op == 0x0faf || op == 0x0fa3) {
        modrm = true;
        if (op == 0x83) immw = 1;
        if (op == 0x81 || op == 0xc7) immw = ow;
    } else if (op == 0x05 || op == 0xe9 || op == 0x0f84) immw = ow;
    else throw std::runtime_error("unsupported synthetic x86 opcode");
    uint8_t m = 0, sib = 0;
    uint32_t disp = 0, imm = 0;
    if (modrm) {
        need(at, 1); m = p[at++];
        const unsigned mod = m >> 6, reg = (m >> 3) & 7, rm = m & 7;
        if (op == 0xc7 && reg != 0) throw std::runtime_error("invalid C7 group");
        unsigned dw = 0;
        if (mod != 3) {
            if (addr16) dw = mod == 0 && rm == 6 ? 2 : mod == 1 ? 1 : mod == 2                                      ? 2 : 0;
            else {
                if (rm == 4) {
                    need(at, 1); sib = p[at++];
                    if (mod == 0 && (sib & 7) == 5) dw = 4;
                } else if (mod == 0 && rm == 5) dw = 4;
                if (mod == 1) dw = 1;
                if (mod == 2) dw = 4;
            }
        }
        need(at, dw); disp = read_num(p + at, dw); at += dw;
    }
    need(at, immw); imm = read_num(p + at, immw); at += immw;
    return {pc, imm, disp, op, uint8_t(at), m, sib, uint8_t(p66 | (p67 << 1))};
}

void prepare(Input &in, size_t count, size_t block) {
    Rng rng;
    in.guests.reserve(count);
    in.cached.reserve(count);
    in.bytes.reserve(count * 8);
    for (size_t i = 0; i < count; ++i) emit_guest(in, rng, ((i / block) & 1) != 0);
    for (const Guest &g : in.guests) {
        Decoded d = decode(in.bytes.data() + g.offset, in.bytes.size() - g.offset,
                           g.offset, g.mode16 != 0);
        if (d.len != g.expected_len) throw std::runtime_error("x86 length disagreement");
        in.cached.push_back(d);
    }
}

instruction_template make_template(size_t size) {
    std::vector<uint8_t> code(size);
    for (size_t at = 0; at < size; at += 4)
        X86::native_ci::write_word(code.data() + at, 0xd503201fu); // ARM64 NOP
    std::array<MIR_stencil_patch_t, 4> patches{};
    for (unsigned k = 0; k < 3; ++k) {
        patches[k] = {MIR_STENCIL_PATCH_CONST64, size_t(k * 16), uint64_t(k + 1), 0, 0, MIR_reg_t(9 + k)};
        for (unsigned part = 0; part < 4; ++part)
            X86::native_ci::write_word(code.data() + k * 16 + part * 4,
                (part ? 0xf2800000u : 0xd2800000u) | (part << 21) | (9 + k));
    }
    patches[3] = {MIR_STENCIL_PATCH_JRET, size - 4, 0, 0, 0, MIR_reg_t(16)};
    X86::native_ci::write_word(code.data() + size - 4, 0xd61f0200u); // BR x16
    instruction_template result;
    instruction_template::capture(&result, size, size, patches.data(), patches.size());
    std::string error;
    if (!result.finish(code.data(), error)) throw std::runtime_error(error);
    return result;
}

struct Recovery { uint32_t guest_pc, host_offset; uint16_t opcode; uint8_t len, reserved; };

class Arena {
    std::vector<uint8_t> bytes_;
    size_t cursor_ = 0;
public:
    Arena() : bytes_(16u * 1024u * 1024u) {
        for (size_t i = 0; i < bytes_.size(); i += 4096) bytes_[i] = 0;
    }

    uint8_t *take(size_t n) {
        if (n > bytes_.size()) throw std::runtime_error("block exceeds arena");
        if (cursor_ + n > bytes_.size()) cursor_ = 0;
        uint8_t *p = bytes_.data() + cursor_;
        cursor_ += n;
        return p;
    }
};

uint64_t mix(uint64_t h, uint64_t n) {
    return (h ^ n) * 0x100000001b3ull;
}

uint64_t digest_decoded(uint64_t h, const Decoded &d) {
    h = mix(h, d.pc); h = mix(h, d.opcode); h = mix(h, d.len);
    h = mix(h, d.modrm); h = mix(h, d.sib); h = mix(h, d.prefixes);
    h = mix(h, d.disp); return mix(h, d.imm);
}

void cache_output(uint8_t *p, size_t n, bool enabled) {
    if (!enabled) return;
#ifdef __APPLE__
    sys_icache_invalidate(p, n);
#else
    __builtin___clear_cache(reinterpret_cast<char *>(p), reinterpret_cast<char *>(p + n));
#endif
}

uint64_t run_block(const Input &in, size_t first, size_t block, bool decode_now,
                   bool only_decode, const instruction_template &templ, Arena &arena,
                   bool icache) {
    uint64_t h = 0xcbf29ce484222325ull;
    std::vector<Recovery> recovery;
    if (!only_decode) recovery.reserve(block);
    sequence seq;
    std::string error;
    size_t cursor = in.guests[first].offset;
    for (size_t i = first; i < first + block; ++i) {
        const Guest &g = in.guests[i];
        if (cursor != g.offset) throw std::runtime_error("x86 sequential cursor disagreement");
        const Decoded d = decode_now
            ? decode(in.bytes.data() + cursor, in.bytes.size() - cursor,
                     uint32_t(cursor), g.mode16 != 0) : in.cached[i];
        if (d.len != g.expected_len) throw std::runtime_error("timed x86 length disagreement");
        cursor += d.len;
        if (only_decode) { h = digest_decoded(h, d); continue; }
        const std::array<parameter, 3> operands{{
            {1, (uint64_t(d.pc) << 32) | d.opcode},
            {2, (uint64_t(d.disp) << 32) | d.imm},
            {3, (uint64_t(d.modrm) << 56) | (uint64_t(d.sib) << 48) |
                (uint64_t(d.prefixes) << 40) | (uint64_t(d.len) << 32) | d.pc}
        }};
        if (!seq.append(templ, operands, error)) throw std::runtime_error(error);
        recovery.push_back({d.pc, uint32_t(seq.bodies().back().offset), d.opcode, d.len, 0});
    }
    if (only_decode) return h;
    for (size_t i = 0; i + 1 < block; ++i)
        if (!seq.link(i, i + 1, (i & 1) == 0, error)) throw std::runtime_error(error);
    auto src = seq.bytes();
    uint8_t *dst = arena.take(src.size());
    std::memcpy(dst, src.data(), src.size());
    cache_output(dst, src.size(), icache);
#if defined(__GNUC__) || defined(__clang__)
    asm volatile("" : : "r"(dst) : "memory");
#endif
    for (const Recovery &r : recovery) {
        const size_t off = r.host_offset;
        h = mix(h, X86::native_ci::read_word(dst + off));
        h = mix(h, X86::native_ci::read_word(dst + off + 16));
        h = mix(h, X86::native_ci::read_word(dst + off + 32));
        h = mix(h, X86::native_ci::read_word(dst + off + templ.size() - 4));
        h = mix(h, (uint64_t(r.guest_pc) << 32) | r.host_offset);
        h = mix(h, (uint64_t(r.opcode) << 8) | r.len);
    }
    return h;
}

struct Options {
    size_t count = 3000000, block = 16, body = 128, repeats = 3;
    std::string mode = "all";
    bool icache = false;
};

size_t positive(const char *p) {
    char *end = nullptr;
    const unsigned long long n = std::strtoull(p, &end, 10);
    if (p == end || *end || n == 0 || n > std::numeric_limits<uint32_t>::max())
        throw std::runtime_error("expected positive integer argument");
    return size_t(n);
}

Options parse(int argc, char **argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--icache") { o.icache = true; continue; }
        if (i + 1 >= argc) throw std::runtime_error("missing option value: " + a);
        if (a == "--count") o.count = positive(argv[++i]);
        else if (a == "--block") o.block = positive(argv[++i]);
        else if (a == "--body") o.body = positive(argv[++i]);
        else if (a == "--repeats") o.repeats = positive(argv[++i]);
        else if (a == "--mode") o.mode = argv[++i];
        else throw std::runtime_error("unknown option: " + a);
    }
    if (o.block != 8 && o.block != 16 && o.block != 32 && o.block != 64)
        throw std::runtime_error("--block must be 8, 16, 32 or 64");
    if (o.body != 64 && o.body != 128 && o.body != 256)
        throw std::runtime_error("--body must be 64, 128 or 256");
    if (o.mode != "all" && o.mode != "decoder" && o.mode != "cached" && o.mode != "combined")
        throw std::runtime_error("--mode must be all, decoder, cached or combined");
    if (o.count > std::numeric_limits<uint32_t>::max() / 15u)
        throw std::runtime_error("--count exceeds 32-bit synthetic PC range");
    o.count = (o.count + o.block - 1) / o.block * o.block;
    return o;
}

double q(std::vector<double> values, double fraction) {
    if (values.empty()) return 0;
    const size_t at = size_t((values.size() - 1) * fraction);
    std::nth_element(values.begin(), values.begin() + at, values.end());
    return values[at];
}

uint64_t measure(const std::string &mode, unsigned repeat, const Options &o,
                 const Input &in, const instruction_template &templ) {
    Arena arena;
    std::vector<double> samples;
    samples.reserve(o.count / o.block / 128 + 1);
    uint64_t checksum = 0xcbf29ce484222325ull;
    const bool only_decode = mode == "decoder", decode_now = mode != "cached";
    const auto begin = Clock::now();
    for (size_t i = 0, b = 0; i < o.count; i += o.block, ++b) {
        const bool sample = b % 127 == 0;
        const auto one = sample ? Clock::now() : Clock::time_point{};
        checksum = mix(checksum, run_block(in, i, o.block, decode_now, only_decode,
                                          templ, arena, o.icache && !only_decode));
        if (sample) {
            const auto end = Clock::now();
            samples.push_back(std::chrono::duration<double, std::micro>(end - one).count());
        }
    }
    const auto end = Clock::now();
    const double ns = std::chrono::duration<double, std::nano>(end - begin).count();
    const double blocks = double(o.count / o.block);
    std::cout << mode << ',' << repeat << ',' << o.count << ',' << o.block << ',' << o.body
              << ',' << (o.icache && !only_decode ? 1 : 0) << ',' << in.bytes.size()
              << ',' << (only_decode ? 0 : o.count * o.body)
              << ',' << ns / 1e6 << ',' << ns / o.count << ',' << ns / blocks / 1000.0
              << ',' << q(samples, .50) << ',' << q(samples, .95) << ',' << q(samples, .99)
              << ',' << samples.size() << ',' << checksum << '\n';
    return checksum;
}

} // namespace

int main(int argc, char **argv) {
    try {
        const Options o = parse(argc, argv);
        Input in;
        prepare(in, o.count, o.block);
        const auto templ = make_template(o.body);
        std::cout << "mode,repeat,guest_insns,block_insns,body_bytes,icache,guest_bytes,output_bytes,"
                     "total_ms,ns_per_insn,us_per_block,sample_p50_us,sample_p95_us,sample_p99_us,"
                     "sample_blocks,checksum\n";
        for (unsigned rep = 0; rep < o.repeats; ++rep) {
            if (o.mode == "all" || o.mode == "decoder")
                measure("decoder", rep, o, in, templ);
            uint64_t cached = 0, combined = 0;
            if (o.mode == "all" || o.mode == "cached") cached = measure("cached", rep, o, in, templ);
            if (o.mode == "all" || o.mode == "combined") combined = measure("combined", rep, o, in, templ);
            if (o.mode == "all" && cached != combined)
                throw std::runtime_error("cached/combined output checksum disagreement");
        }
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "x86_copy_patch_mock: " << e.what() << '\n';
        return 1;
    }
}
