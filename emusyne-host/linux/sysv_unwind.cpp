#include "sysv_unwind.h"
#include <link.h>
#include <cstddef>
#include <cstring>

extern "C" void sysv_unwind_capture(uint64_t *regs) noexcept;
asm(R"(
    .text
    .p2align 4
    .globl sysv_unwind_capture
    .type sysv_unwind_capture, @function
sysv_unwind_capture:
    .cfi_startproc
    movq %rax, 0(%rdi)
    movq %rcx, 8(%rdi)
    movq %rdx, 16(%rdi)
    movq %rbx, 24(%rdi)
    leaq 8(%rsp), %rax
    movq %rax, 32(%rdi)
    movq %rbp, 40(%rdi)
    movq %rsi, 48(%rdi)
    movq %rdi, 56(%rdi)
    movq %r8, 64(%rdi)
    movq %r9, 72(%rdi)
    movq %r10, 80(%rdi)
    movq %r11, 88(%rdi)
    movq %r12, 96(%rdi)
    movq %r13, 104(%rdi)
    movq %r14, 112(%rdi)
    movq %r15, 120(%rdi)
    movq (%rsp), %rax
    movq %rax, 128(%rdi)
    movq 0(%rdi), %rax
    ret
    .cfi_endproc
    .size sysv_unwind_capture, . - sysv_unwind_capture
)");

namespace sysv_unwind {
namespace {
struct loaded_module { uintptr_t lo, hi; const uint8_t *hdr; };
constexpr unsigned module_capacity = 512;
loaded_module modules[module_capacity];
unsigned module_count;

int collect(dl_phdr_info *info, size_t, void *) {
    if (module_count == module_capacity) return 1;
    uintptr_t lo = UINTPTR_MAX, hi = 0;
    const uint8_t *hdr = nullptr;
    for (unsigned n = 0; n < info->dlpi_phnum; ++n) {
        const auto &p = info->dlpi_phdr[n];
        const uintptr_t at = info->dlpi_addr + p.p_vaddr;
        if (p.p_type == PT_LOAD && (p.p_flags & PF_X)) {
            if (at < lo) lo = at;
            if (at + p.p_memsz > hi) hi = at + p.p_memsz;
        } else if (p.p_type == PT_GNU_EH_FRAME) hdr = reinterpret_cast<const uint8_t *>(at);
    }
    if (hdr && lo < hi) modules[module_count++] = {lo, hi, hdr};
    return 0;
}

const loaded_module *find_module(uintptr_t pc) {
    for (int pass = 0; pass < 2; ++pass) {
        for (unsigned n = 0; n < module_count; ++n)
            if (pc >= modules[n].lo && pc < modules[n].hi) return &modules[n];
        if (pass) break;
        module_count = 0;
        dl_iterate_phdr(&collect, nullptr);
    }
    return nullptr;
}

uint64_t uleb(const uint8_t *&p) {
    uint64_t v = 0; unsigned s = 0; uint8_t b;
    do { b = *p++; v |= uint64_t(b & 0x7f) << s; s += 7; } while (b & 0x80);
    return v;
}

int64_t sleb(const uint8_t *&p) {
    int64_t v = 0; unsigned s = 0; uint8_t b;
    do { b = *p++; v |= int64_t(b & 0x7f) << s; s += 7; } while (b & 0x80);
    if (s < 64 && (b & 0x40)) v |= -(int64_t(1) << s);
    return v;
}

template<typename T> T load(const uint8_t *p) { T v; std::memcpy(&v, p, sizeof v); return v; }

bool encoded(const uint8_t *&p, uint8_t enc, uintptr_t datarel, uint64_t &out) {
    if (enc == 0xff) { out = 0; return true; }
    const uint8_t *field = p;
    uint64_t v;
    switch (enc & 0x0f) {
        case 0x00: v = load<uint64_t>(p); p += 8; break;
        case 0x01: v = uleb(p); break;
        case 0x02: v = load<uint16_t>(p); p += 2; break;
        case 0x03: v = load<uint32_t>(p); p += 4; break;
        case 0x04: v = load<uint64_t>(p); p += 8; break;
        case 0x09: v = static_cast<uint64_t>(sleb(p)); break;
        case 0x0a: v = static_cast<uint64_t>(int64_t(load<int16_t>(p))); p += 2; break;
        case 0x0b: v = static_cast<uint64_t>(int64_t(load<int32_t>(p))); p += 4; break;
        case 0x0c: v = load<uint64_t>(p); p += 8; break;
        default: return false;
    }
    switch (enc & 0x70) {
        case 0x00: break;
        case 0x10: v += reinterpret_cast<uintptr_t>(field); break;
        case 0x30: v += datarel; break;
        default: return false;
    }
    if (enc & 0x80) v = load<uint64_t>(reinterpret_cast<const uint8_t *>(v));
    out = v;
    return true;
}

struct entry {
    const uint8_t *cie_insns, *cie_end, *fde_insns, *fde_end;
    uint64_t start;
    uint64_t code_align;
    int64_t data_align;
    unsigned ra;
    bool signal;
};
bool parse(const uint8_t *fde, uintptr_t hdr, uint64_t pc, entry &e) {
    uint64_t length = load<uint32_t>(fde);
    const uint8_t *p = fde + 4;
    if (length == 0xffffffff) { length = load<uint64_t>(p); p += 8; }
    const uint8_t *fde_end = p + length;
    const uint8_t *cie_field = p;
    const uint32_t cie_offset = load<uint32_t>(p); p += 4;
    if (!cie_offset) return false; // a CIE, not an FDE
    const uint8_t *cie = cie_field - cie_offset;
    uint64_t cie_length = load<uint32_t>(cie);
    const uint8_t *c = cie + 4;
    if (cie_length == 0xffffffff) { cie_length = load<uint64_t>(c); c += 8; }
    const uint8_t *cie_end = c + cie_length;
    if (load<uint32_t>(c) != 0) return false;
    c += 4;
    const uint8_t version = *c++;
    const char *augmentation = reinterpret_cast<const char *>(c);
    c += std::strlen(augmentation) + 1;
    if (version >= 4) c += 2; // address and segment-selector sizes
    e.code_align = uleb(c);
    e.data_align = sleb(c);
    e.ra = version == 1 ? *c++ : static_cast<unsigned>(uleb(c));
    uint8_t fde_enc = 0, lsda_enc = 0xff;
    e.signal = false;
    bool sized = false;
    if (augmentation[0] == 'z') {
        sized = true;
        const uint64_t aug_len = uleb(c);
        const uint8_t *aug_end = c + aug_len;
        for (const char *a = augmentation + 1; *a; ++a) {
            if (*a == 'R') fde_enc = *c++;
            else if (*a == 'L') lsda_enc = *c++;
            else if (*a == 'P') { const uint8_t enc = *c++; uint64_t ignored; if (!encoded(c, enc, hdr, ignored)) return false; }
            else if (*a == 'S') e.signal = true;
            else if (*a != 'B') break;
        }
        c = aug_end;
    }
    e.cie_insns = c;
    e.cie_end = cie_end;
    uint64_t begin, range;
    if (!encoded(p, fde_enc, hdr, begin)) return false;
    const uint8_t *q = p;
    if (!encoded(q, fde_enc & 0x0f, hdr, range)) return false;
    p = q;
    if (pc < begin || pc - begin >= range) return false;
    if (sized) { const uint64_t aug_len = uleb(p); p += aug_len; }
    e.fde_insns = p;
    e.fde_end = fde_end;
    e.start = begin;
    return true;
}

bool find_entry(uint64_t pc, entry &e) {
    const loaded_module *m = find_module(pc);
    if (!m) return false;
    const uint8_t *h = m->hdr;
    if (h[0] != 1) return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(h);
    const uint8_t *p = h + 4;
    uint64_t eh_frame, count;
    if (!encoded(p, h[1], base, eh_frame) || !encoded(p, h[2], base, count) || !count) return false;
    if (h[3] != 0x3b) return false; // datarel sdata4 table
    const auto *table = reinterpret_cast<const int32_t *>(p);
    uint64_t lo = 0, hi = count;
    while (hi - lo > 1) {
        const uint64_t mid = (lo + hi) / 2;
        if (base + static_cast<int64_t>(table[mid * 2]) <= pc) lo = mid; else hi = mid;
    }
    if (base + static_cast<int64_t>(table[lo * 2]) > pc) return false;
    return parse(reinterpret_cast<const uint8_t *>(base + static_cast<int64_t>(table[lo * 2 + 1])), base, pc, e);
}

enum rule_kind : uint8_t { same, undefined, offset, val_offset, in_register };
struct rule { rule_kind kind{same}; int64_t value{}; };
constexpr unsigned dwarf_registers = 17; // 0..15 GPRs, 16 the return address
struct row { unsigned cfa_reg{7}; int64_t cfa_off{8}; rule r[dwarf_registers]; };
// DWARF x86-64 numbering (rax rdx rcx rbx rsi rdi rbp rsp r8..r15) to x86 encoding order.
constexpr unsigned to_x86[16] = {0, 2, 1, 3, 6, 7, 5, 4, 8, 9, 10, 11, 12, 13, 14, 15};

bool execute(const uint8_t *p, const uint8_t *end, const entry &e, uint64_t target, row &state,
             const row &initial, bool stop_at_target) {
    uint64_t loc = e.start;
    row stack[8];
    unsigned depth = 0;
    auto set = [&](uint64_t reg, rule_kind kind, int64_t value) {
        if (reg < dwarf_registers) state.r[reg] = {kind, value};
    };
    while (p < end) {
        const uint8_t op = *p++;
        const uint8_t high = op & 0xc0, low = op & 0x3f;
        if (high == 0x40) { loc += low * e.code_align; if (stop_at_target && loc > target) return true; continue; }
        if (high == 0x80) { set(low, offset, static_cast<int64_t>(uleb(p)) * e.data_align); continue; }
        if (high == 0xc0) { if (low < dwarf_registers) state.r[low] = initial.r[low]; continue; }
        switch (op) {
            case 0x00: break;
            case 0x01: { uint64_t v = load<uint64_t>(p); p += 8; loc = v; break; }
            case 0x02: loc += *p++ * e.code_align; break;
            case 0x03: loc += load<uint16_t>(p) * e.code_align; p += 2; break;
            case 0x04: loc += load<uint32_t>(p) * e.code_align; p += 4; break;
            case 0x05: { const uint64_t r = uleb(p); set(r, offset, static_cast<int64_t>(uleb(p)) * e.data_align); break; }
            case 0x06: { const uint64_t r = uleb(p); if (r < dwarf_registers) state.r[r] = initial.r[r]; break; }
            case 0x07: set(uleb(p), undefined, 0); break;
            case 0x08: set(uleb(p), same, 0); break;
            case 0x09: { const uint64_t r = uleb(p); set(r, in_register, static_cast<int64_t>(uleb(p))); break; }
            case 0x0a: if (depth == 8) return false; stack[depth++] = state; break;
            case 0x0b: if (!depth) return false; state = stack[--depth]; break;
            case 0x0c: state.cfa_reg = static_cast<unsigned>(uleb(p)); state.cfa_off = static_cast<int64_t>(uleb(p)); break;
            case 0x0d: state.cfa_reg = static_cast<unsigned>(uleb(p)); break;
            case 0x0e: state.cfa_off = static_cast<int64_t>(uleb(p)); break;
            case 0x11: { const uint64_t r = uleb(p); set(r, offset, sleb(p) * e.data_align); break; }
            case 0x12: state.cfa_reg = static_cast<unsigned>(uleb(p)); state.cfa_off = sleb(p) * e.data_align; break;
            case 0x13: state.cfa_off = sleb(p) * e.data_align; break;
            case 0x14: { const uint64_t r = uleb(p); set(r, val_offset, static_cast<int64_t>(uleb(p)) * e.data_align); break; }
            case 0x15: { const uint64_t r = uleb(p); set(r, val_offset, sleb(p) * e.data_align); break; }
            case 0x2e: (void)uleb(p); break; // GNU_args_size
            case 0x2f: { const uint64_t r = uleb(p); set(r, offset, -static_cast<int64_t>(uleb(p)) * e.data_align); break; }
            default: return false;
        }
        if (stop_at_target && loc > target) return true;
    }
    return true;
}

bool step(uint64_t (&regs)[17], bool pc_is_return, uint64_t stack_lo, uint64_t stack_hi) {
    const uint64_t pc = regs[16];
    entry e{};
    if (!find_entry(pc_is_return ? pc - 1 : pc, e)) {
        const uint64_t sp = regs[4];
        if (sp < stack_lo || sp + 8 > stack_hi || (sp & 7)) return false;
        regs[16] = load<uint64_t>(reinterpret_cast<const uint8_t *>(sp));
        regs[4] = sp + 8;
        return true;
    }
    const uint64_t target = (pc_is_return && !e.signal) ? pc - 1 : pc;
    row initial{};
    if (!execute(e.cie_insns, e.cie_end, e, ~uint64_t{0}, initial, initial, false)) return false;
    row state = initial;
    if (!execute(e.fde_insns, e.fde_end, e, target, state, initial, true)) return false;
    if (state.cfa_reg >= 16) return false;
    const uint64_t cfa = regs[to_x86[state.cfa_reg]] + static_cast<uint64_t>(state.cfa_off);
    uint64_t next[17];
    std::memcpy(next, regs, sizeof next);
    for (unsigned d = 0; d < dwarf_registers; ++d) {
        const rule &r = state.r[d];
        const unsigned x = d < 16 ? to_x86[d] : 16;
        switch (r.kind) {
            case same: if (d == 16) return false; break;
            case undefined: if (d == 16) return false; break;
            case offset: {
                const uint64_t at = cfa + static_cast<uint64_t>(r.value);
                if (at < stack_lo || at + 8 > stack_hi) return false;
                next[x] = load<uint64_t>(reinterpret_cast<const uint8_t *>(at));
                break;
            }
            case val_offset: next[x] = cfa + static_cast<uint64_t>(r.value); break;
            case in_register: if (r.value >= 16) return false; next[x] = regs[to_x86[r.value]]; break;
        }
    }
    next[4] = cfa;
    std::memcpy(regs, next, sizeof next);
    return true;
}
} // namespace

uint64_t walk(uint64_t pc, const uint64_t *gprs, bool pc_is_return, stop_predicate stop,
              void *opaque) noexcept {
    uint64_t regs[17];
    std::memcpy(regs, gprs, 16 * sizeof(uint64_t));
    regs[16] = pc;
    const uint64_t stack_lo = regs[4], stack_hi = regs[4] + (1u << 20);
    bool is_return = pc_is_return;
    for (unsigned depth = 0; depth < 64 && regs[16]; ++depth) {
        if (stop(regs[16], opaque)) return regs[16];
        const uint64_t previous_sp = regs[4];
        if (!step(regs, is_return, stack_lo, stack_hi) || regs[4] <= previous_sp) return 0;
        is_return = true;
    }
    return 0;
}

uint64_t walk_from_here(stop_predicate stop, void *opaque) noexcept {
    uint64_t regs[17];
    sysv_unwind_capture(regs);
    return walk(regs[16], regs, true, stop, opaque);
}
}
