#include "helpers/page_aligned_ram.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "helpers/int.h"
#include "component/cpu/x86/x86.h"

#include "x86_fastmem_tests.h"

// Equivalence tests for the core's direct DRAM window (X86::core::fast_ram).
//
// The window lets the core load and store straight through a host pointer instead of dispatching
// into the bus, and lets a multi-byte operand be satisfied with one translation instead of one per
// byte. Both are pure optimizations: for every access the window claims, the observable result must
// be bit-identical to what the byte-at-a-time bus path produced. That is the property tested here.
//
// Each case runs the same code on two identical machines -- one with the window published, one
// without -- and compares architectural state and the full memory image afterwards. The SST corpora
// cannot cover this, because their harness records writes through the write callback in order to
// scrub memory between cases, so enabling the window there would defeat test isolation rather than
// test the window.
//
// The harness bus deliberately does NOT return the backing array for every address. The 640K-1MB
// hole reads as a marker and swallows writes, and so does everything at or above the window limit.
// That is what gives the test teeth: if ram_at() ever claims an address it should have declined,
// the window reads real memory where the bus would have reported the marker, and the two machines
// diverge. A harness that mapped the whole array flat would agree no matter how wrong ram_at was.

namespace x86testfast {

static constexpr u32 MEM_SIZE = 0x1000000; // 16MB backing store
static constexpr u32 WINDOW = 0x800000;    // 8MB window: leaves 8MB of "MMIO" above it
static constexpr u8 HOLE_MARK = 0xA5;      // what the bus reports inside 640K-1MB
static constexpr u8 OVER_MARK = 0x5A;      // what the bus reports at/above the window limit

static u32 failures = 0;
static u32 checks = 0;

// True when the bus -- not the window -- owns this address.
static bool bus_owned(u32 a) { return (a >= 0xA0000 && a < 0x100000) || a >= WINDOW; }

template<X86::variants V>
struct machine {
    X86::core<V> cpu{};
    u8 *mem{};

    static u8 rd8(void *ptr, u32 addr) {
        addr &= MEM_SIZE - 1;
        if (addr >= 0xA0000 && addr < 0x100000) return HOLE_MARK;
        if (addr >= WINDOW) return OVER_MARK;
        return static_cast<machine *>(ptr)->mem[addr];
    }

    static void wr8(void *ptr, u32 addr, u8 val) {
        addr &= MEM_SIZE - 1;
        if (bus_owned(addr)) return; // device space: the store is swallowed
        static_cast<machine *>(ptr)->mem[addr] = val;
    }

    static u8 in8(void *, u16) { return 0xFF; }
    static void out8(void *, u16, u8) {}

    explicit machine(bool fast) {
        mem = static_cast<u8 *>(page_aligned_ram::allocate(MEM_SIZE));
        cpu.bus_ptr = this;
        cpu.read8 = &machine::rd8;
        cpu.write8 = &machine::wr8;
        cpu.in8 = &machine::in8;
        cpu.out8 = &machine::out8;
        if (fast) cpu.set_fast_ram(mem, WINDOW);
    }

    ~machine() { page_aligned_ram::release(mem); }

    void reset_real() {
        cpu.reset();
        cpu.regs = X86::REGS{};
        cpu.regs.F.unpack(0x0002);
        cpu.regs.EIP = 0x100;
        // Reset leaves CS.base at the FFFF0000 reset vector. Flatten every descriptor cache with a
        // 4GB limit ("unreal mode") so the cases can reach the hole and the window's top edge --
        // without this the machines merely agree on garbage fetched from outside the window, and
        // the whole suite passes vacuously.
        for (u32 s = 0; s < 6; s++) {
            cpu.segd[s].base = 0;
            cpu.segd[s].limit = 0xFFFFFFFFu;
            cpu.segd[s].db = false;
            cpu.segd[s].wr = true;
            cpu.segd[s].ed = false;
            cpu.segd[s].pl = 0;
            cpu.segd[s].flat = true;
            cpu.segd[s].flat_write = true;
        }
        memset(mem, 0, MEM_SIZE);
    }
};

struct width_machine {
    X86::core<X86::v80586> cpu{};
    u8 *mem{};
    u32 read16_count{}, read32_count{}, write16_count{}, write32_count{};
    u32 in32_count{}, out32_count{};
    u16 last_in_port{}, last_out_port{};
    u32 last_out_value{};

    static width_machine *self(void *ptr) { return static_cast<width_machine *>(ptr); }
    static u8 rd8(void *ptr, u32 addr) { return self(ptr)->mem[addr & (MEM_SIZE - 1)]; }
    static u16 rd16(void *ptr, u32 addr) {
        auto *m = self(ptr);
        m->read16_count++;
        return m->mem[addr & (MEM_SIZE - 1)] |
               (static_cast<u16>(m->mem[(addr + 1) & (MEM_SIZE - 1)]) << 8);
    }

    static u32 rd32(void *ptr, u32 addr) {
        auto *m = self(ptr);
        m->read32_count++;
        return m->mem[addr & (MEM_SIZE - 1)] |
               (m->mem[(addr + 1) & (MEM_SIZE - 1)] << 8) |
               (m->mem[(addr + 2) & (MEM_SIZE - 1)] << 16) |
               (static_cast<u32>(m->mem[(addr + 3) & (MEM_SIZE - 1)]) << 24);
    }

    static void wr8(void *ptr, u32 addr, u8 val) { self(ptr)->mem[addr & (MEM_SIZE - 1)] = val; }
    static void wr16(void *ptr, u32 addr, u16 val) {
        auto *m = self(ptr);
        m->write16_count++;
        m->mem[addr & (MEM_SIZE - 1)] = static_cast<u8>(val);
        m->mem[(addr + 1) & (MEM_SIZE - 1)] = static_cast<u8>(val >> 8);
    }

    static void wr32(void *ptr, u32 addr, u32 val) {
        auto *m = self(ptr);
        m->write32_count++;
        m->mem[addr & (MEM_SIZE - 1)] = static_cast<u8>(val);
        m->mem[(addr + 1) & (MEM_SIZE - 1)] = static_cast<u8>(val >> 8);
        m->mem[(addr + 2) & (MEM_SIZE - 1)] = static_cast<u8>(val >> 16);
        m->mem[(addr + 3) & (MEM_SIZE - 1)] = static_cast<u8>(val >> 24);
    }

    static u8 in8(void *, u16) { return 0xFF; }
    static void out8(void *, u16, u8) {}
    static u32 in32(void *ptr, u16 port) {
        auto *m = self(ptr);
        m->in32_count++;
        m->last_in_port = port;
        return 0xA1B2C3D4u;
    }

    static void out32(void *ptr, u16 port, u32 val) {
        auto *m = self(ptr);
        m->out32_count++;
        m->last_out_port = port;
        m->last_out_value = val;
    }

    width_machine() {
        mem = static_cast<u8 *>(page_aligned_ram::allocate(MEM_SIZE));
        cpu.bus_ptr = this;
        cpu.read8 = &rd8; cpu.read16 = &rd16; cpu.read32 = &rd32;
        cpu.write8 = &wr8; cpu.write16 = &wr16; cpu.write32 = &wr32;
        cpu.in8 = &in8; cpu.in32 = &in32;
        cpu.out8 = &out8; cpu.out32 = &out32;
        reset_flat();
    }

    ~width_machine() { page_aligned_ram::release(mem); }

    void reset_flat() {
        cpu.reset();
        cpu.regs = X86::REGS{};
        cpu.regs.F.unpack(0x0002);
        cpu.regs.EIP = 0x100;
        for (u32 s = 0; s < 6; s++) {
            cpu.segd[s].base = 0;
            cpu.segd[s].limit = 0xFFFFFFFFu;
            cpu.segd[s].db = true;
            cpu.segd[s].wr = true;
            cpu.segd[s].ed = false;
            cpu.segd[s].pl = 0;
        }
        memset(mem, 0, MEM_SIZE);
        read16_count = read32_count = write16_count = write32_count = 0;
        in32_count = out32_count = 0;
        last_in_port = last_out_port = 0;
        last_out_value = 0;
    }
};

// Build the flat 4K-page identity mapping the paging cases run under, at the physical addresses
// given. Every page is present, user, writable unless the caller marks one read-only.
static void build_page_tables(u8 *mem, u32 pd, u32 pt_base, u32 pages, u32 ro_page = 0xFFFFFFFFu) {
    for (u32 t = 0; t * 1024 < pages; t++) {
        const u32 pt = pt_base + t * 0x1000;
        const u32 pde = pt | 0x07; // present | write | user
        memcpy(mem + pd + t * 4, &pde, 4);
    }
    for (u32 p = 0; p < pages; p++) {
        u32 pte = (p * 0x1000) | 0x07;
        if (p == ro_page) pte &= ~0x02u; // present | user, but not writable
        memcpy(mem + pt_base + p * 4, &pte, 4);
    }
}

static void map_page(u8 *mem, u32 pt_base, u32 linear, u32 physical, u32 flags = 0x07) {
    const u32 pte = (physical & 0xFFFFF000u) | flags;
    memcpy(mem + pt_base + ((linear >> 12) & 0x3FFu) * 4, &pte, 4);
}

template<typename M>
static void enable_flat_paging(M &m, u32 pd, bool wp = false) {
    m.cpu.regs.CR3 = pd;
    m.cpu.regs.CR0 = 0x80000001u | (wp ? 0x00010000u : 0u); // PG | PE | optional WP
    for (u32 s = 0; s < 6; s++) {
        m.cpu.segd[s].base = 0;
        m.cpu.segd[s].limit = 0xFFFFFFFFu;
        m.cpu.segd[s].db = true;
        m.cpu.segd[s].wr = true;
        m.cpu.segd[s].ed = false;
        m.cpu.segd[s].pl = 0;
        m.cpu.segd[s].flat = true;
        m.cpu.segd[s].flat_write = true;
    }
}

struct scenario {
    const char *name;
    u8 code[32];
    u8 len;
    u32 steps;
    // Applied to both machines identically before execution.
    void (*setup)(X86::REGS &r, u8 *mem);
};

// ---- scenario setups -------------------------------------------------------------------------

static void s_flat(X86::REGS &r, u8 *mem) {
    r.EBX = 0x2000;
    memcpy(mem + 0x2000, "\x11\x22\x33\x44\x55\x66\x77\x88", 8);
}

// Straddle the lower edge of the 640K hole: the last dword that starts below A0000 but runs past it.
static void s_hole_edge(X86::REGS &r, u8 *mem) {
    r.EBX = 0x9FFFE;
    memcpy(mem + 0x9FFFE, "\xDE\xAD\xBE\xEF", 4);
}

// Wholly inside the hole -- the window must decline and let the bus answer with HOLE_MARK.
static void s_hole_inside(X86::REGS &r, u8 *) { r.EBX = 0xB8000; }

// Straddle the top of the window.
static void s_limit_edge(X86::REGS &r, u8 *mem) {
    r.EBX = WINDOW - 2;
    memcpy(mem + WINDOW - 2, "\x01\x02", 2);
}

// Last dword fully inside the window.
static void s_limit_inside(X86::REGS &r, u8 *mem) {
    r.EBX = WINDOW - 4;
    memcpy(mem + WINDOW - 4, "\xAA\xBB\xCC\xDD", 4);
}

// 16-bit address wrap: DS:BX at FFFF, so the operand's bytes wrap to offset 0 rather than
// continuing linearly. The window must never fold a wrapped operand into one contiguous load.
static void s_wrap16(X86::REGS &r, u8 *mem) {
    r.EBX = 0xFFFF;
    mem[0xFFFF] = 0x77;
    mem[0x0000] = 0x99;
}

static void s_string(X86::REGS &r, u8 *mem) {
    r.ESI = 0x3000;
    r.EDI = 0x4000;
    r.ECX = 64;
    for (u32 i = 0; i < 256; i++) mem[0x3000 + i] = static_cast<u8>(i * 7 + 1);
}

static void s_string_cross(X86::REGS &r, u8 *mem) {
    r.ESI = 0x2FF0;
    r.EDI = 0x4FF0;
    r.ECX = 32;
    for (u32 i = 0; i < 128; i++) mem[0x2FF0 + i] = static_cast<u8>(i * 11 + 3);
}

static void s_string_overlap(X86::REGS &r, u8 *mem) {
    r.ESI = 0x3000;
    r.EDI = 0x3001;
    r.ECX = 64;
    mem[0x3000] = 0x6D;
    memset(mem + 0x3001, 0, 64);
}

static void s_stos(X86::REGS &r, u8 *mem) {
    r.EAX = 0xA1B2C3D4;
    r.EDI = 0x4FF0;
    r.ECX = 32;
    memset(mem + 0x4FF0, 0xCC, 128);
}

// ---- paging scenarios ------------------------------------------------------------------------
// Page directory at 0x10000, page tables from 0x11000. Identity-mapped, so the code at 0x100 and
// the data all keep their physical addresses.

static void s_paged_flat(X86::REGS &r, u8 *mem) {
    build_page_tables(mem, 0x10000, 0x11000, 2048);
    r.CR3 = 0x10000;
    r.EBX = 0x2000;
    memcpy(mem + 0x2000, "\x0F\x1E\x2D\x3C", 4);
}

static void s_paged_string(X86::REGS &r, u8 *mem) {
    build_page_tables(mem, 0x10000, 0x11000, 2048);
    r.CR3 = 0x10000;
    s_string_cross(r, mem);
}

// Dword straddling a page boundary: two translations, so the window must decline the wide path.
static void s_paged_cross(X86::REGS &r, u8 *mem) {
    build_page_tables(mem, 0x10000, 0x11000, 2048);
    r.CR3 = 0x10000;
    r.EBX = 0x2FFE;
    memcpy(mem + 0x2FFE, "\xA1\xB2\xC3\xD4", 4);
}

// Dword store straddling into a read-only page. The whole store must be discarded -- neither half
// may commit -- which is exactly the atomicity guarantee wr_probe exists to provide and which the
// wide store path must not quietly bypass.
static void s_paged_cross_ro(X86::REGS &r, u8 *mem) {
    build_page_tables(mem, 0x10000, 0x11000, 2048, /*ro_page=*/3);
    r.CR3 = 0x10000;
    r.EBX = 0x2FFE;
    memcpy(mem + 0x2FFE, "\x5A\x5B\x5C\x5D", 4);
}

static void s_paged_mmio(X86::REGS &r, u8 *mem) {
    build_page_tables(mem, 0x10000, 0x11000, 2048);
    r.CR3 = 0x10000;
    r.EBX = 0xB8000;
}

// ---- the scenario table ----------------------------------------------------------------------

static const scenario real_cases[] = {
    {"rd32 flat",            {0x67, 0x66, 0x8B, 0x03}, 4, 1, s_flat},              // mov eax,[ebx]
    {"wr32 flat",            {0x67, 0x66, 0x89, 0x0B}, 4, 1, s_flat},              // mov [ebx],ecx
    {"rd16 flat",            {0x67, 0x8B, 0x03},       3, 1, s_flat},
    {"wr16 flat",            {0x67, 0x89, 0x0B},       3, 1, s_flat},
    {"rd8 flat",             {0x67, 0x8A, 0x03},       3, 1, s_flat},
    {"rd32 hole lower edge", {0x67, 0x66, 0x8B, 0x03}, 4, 1, s_hole_edge},
    {"wr32 hole lower edge", {0x67, 0x66, 0x89, 0x0B}, 4, 1, s_hole_edge},
    {"rd32 inside hole",     {0x67, 0x66, 0x8B, 0x03}, 4, 1, s_hole_inside},
    {"wr32 inside hole",     {0x67, 0x66, 0x89, 0x0B}, 4, 1, s_hole_inside},
    {"rd32 across limit",    {0x67, 0x66, 0x8B, 0x03}, 4, 1, s_limit_edge},
    {"wr32 across limit",    {0x67, 0x66, 0x89, 0x0B}, 4, 1, s_limit_edge},
    {"rd32 last in window",  {0x67, 0x66, 0x8B, 0x03}, 4, 1, s_limit_inside},
    {"wr32 last in window",  {0x67, 0x66, 0x89, 0x0B}, 4, 1, s_limit_inside},
    {"rd16 offset wrap",     {0x8B, 0x07},             2, 1, s_wrap16},            // mov ax,[bx]
    {"wr16 offset wrap",     {0x89, 0x0F},             2, 1, s_wrap16},
    {"rep movsd",            {0xF3, 0x66, 0xA5},       3, 1, s_string},
    {"rep movsb",            {0xF3, 0xA4},             2, 1, s_string},
    {"rep movsd a32",        {0xF3, 0x67, 0x66, 0xA5}, 4, 1, s_string_cross},
    {"rep movsb a32 overlap",{0xF3, 0x67, 0xA4},       3, 1, s_string_overlap},
    {"rep stosd a32",        {0xF3, 0x67, 0x66, 0xAB}, 4, 1, s_stos},
    {"push/pop dword",       {0x66, 0x53, 0x66, 0x5A}, 4, 2, s_flat},
};

static const scenario paged_cases[] = {
    {"paged rd32",             {0x67, 0x66, 0x8B, 0x03}, 4, 1, s_paged_flat},
    {"paged wr32",             {0x67, 0x66, 0x89, 0x0B}, 4, 1, s_paged_flat},
    {"paged rd32 page cross",  {0x67, 0x66, 0x8B, 0x03}, 4, 1, s_paged_cross},
    {"paged wr32 page cross",  {0x67, 0x66, 0x89, 0x0B}, 4, 1, s_paged_cross},
    {"paged wr32 into RO page",{0x67, 0x66, 0x89, 0x0B}, 4, 1, s_paged_cross_ro},
    {"paged rep movsd",        {0xF3, 0xA5},             2, 1, s_paged_string},
    {"paged rd32 MMIO",        {0x67, 0x66, 0x8B, 0x03}, 4, 1, s_paged_mmio},
    {"paged wr32 MMIO",        {0x67, 0x66, 0x89, 0x0B}, 4, 1, s_paged_mmio},
};

// ---- runner ----------------------------------------------------------------------------------

template<X86::variants V>
static void prepare(machine<V> &m, const scenario &sc, bool paging) {
    m.reset_real();
    m.cpu.regs.ECX = 0xCAFEF00D;
    sc.setup(m.cpu.regs, m.mem);
    m.cpu.regs.EIP = 0x100;
    m.cpu.regs.ESP = 0x8000;
    memcpy(m.mem + 0x100, sc.code, sc.len);
    if (paging) {
        m.cpu.regs.CR0 |= 0x80000001u; // PG | PE
        // Flat 4GB ring-0 code and data descriptors so protected mode addresses stay identity.
        for (u32 s = 0; s < 6; s++) {
            m.cpu.segd[s].base = 0;
            m.cpu.segd[s].limit = 0xFFFFFFFFu;
            m.cpu.segd[s].db = true;
            m.cpu.segd[s].wr = true;
            m.cpu.segd[s].pl = 0;
            m.cpu.segd[s].flat = true;
            m.cpu.segd[s].flat_write = true;
        }
    }
}

template<X86::variants V>
static void run_case(const scenario &sc, bool paging) {
    machine<V> slow(false), fast(true);
    prepare(slow, sc, paging);
    prepare(fast, sc, paging);

    for (u32 i = 0; i < sc.steps; i++) {
        slow.cpu.step();
        fast.cpu.step();
    }

    checks++;
    const auto &a = slow.cpu.regs;
    const auto &b = fast.cpu.regs;
    bool ok = true;
    const char *what = "";
    if (a.EAX != b.EAX) { ok = false; what = "EAX"; }
    else if (a.EBX != b.EBX) { ok = false; what = "EBX"; }
    else if (a.ECX != b.ECX) { ok = false; what = "ECX"; }
    else if (a.EDX != b.EDX) { ok = false; what = "EDX"; }
    else if (a.ESI != b.ESI) { ok = false; what = "ESI"; }
    else if (a.EDI != b.EDI) { ok = false; what = "EDI"; }
    else if (a.ESP != b.ESP) { ok = false; what = "ESP"; }
    else if (a.EIP != b.EIP) { ok = false; what = "EIP"; }
    else if (a.F.pack() != b.F.pack()) { ok = false; what = "EFLAGS"; }
    else if (a.CR2 != b.CR2) { ok = false; what = "CR2"; }

    if (ok && memcmp(slow.mem, fast.mem, MEM_SIZE) != 0) {
        ok = false;
        what = "memory";
        for (u32 i = 0; i < MEM_SIZE; i++) {
            if (slow.mem[i] != fast.mem[i]) {
                printf("\n    first difference at %06x: bus path %02x, window path %02x",
                       i, slow.mem[i], fast.mem[i]);
                break;
            }
        }
    }

    if (!ok) {
        failures++;
        printf("\nFAIL [%s] %s diverged between the bus path and the direct window",
               sc.name, what);
    }
}

static void expect(bool ok, const char *name) {
    checks++;
    if (ok) return;
    failures++;
    printf("\nFAIL [%s]", name);
}

static void test_width_callbacks() {
    width_machine m;
    m.cpu.regs.ESP = 0x4000;
    m.cpu.regs.EBX = 0x11223344;
    // push ebx; pop eax; in eax,dx; out dx,eax
    const u8 code[] = {0x53, 0x58, 0xED, 0xEF};
    memcpy(m.mem + 0x100, code, sizeof code);
    m.cpu.regs.DX = 0x1F0;

    m.cpu.step();
    expect(m.write32_count == 1 && m.cpu.regs.ESP == 0x3FFC,
           "32-bit stack push uses one dword write");
    m.cpu.step();
    expect(m.read32_count == 1 && m.cpu.regs.EAX == 0x11223344 && m.cpu.regs.ESP == 0x4000,
           "32-bit stack pop uses one dword read");
    m.cpu.step();
    expect(m.in32_count == 1 && m.last_in_port == 0x1F0 && m.cpu.regs.EAX == 0xA1B2C3D4,
           "dword IN is one transaction at DX");
    m.cpu.step();
    expect(m.out32_count == 1 && m.last_out_port == 0x1F0 &&
               m.last_out_value == 0xA1B2C3D4,
           "dword OUT is one transaction at DX");
}

static void test_debug_bus_selection() {
    width_machine m;
    X86::x86_bus_access normal{}, debug{};
    normal.read8 = &width_machine::rd8;
    normal.read32 = &width_machine::rd32;
    debug.read8 = &width_machine::rd8;
    m.cpu.bus_access[0] = normal;
    m.cpu.bus_access[1] = debug;
    m.cpu.set_fast_ram(m.mem, WINDOW);

    m.cpu.select_bus_access<true>();
    expect(m.cpu.read8 == debug.read8 && m.cpu.read32 == normal.read32 &&
               m.cpu.fast_ram_limit == 0,
           "debug bus selection and width fallback");
    m.cpu.select_bus_access<false>();
    expect(m.cpu.read8 == normal.read8 && m.cpu.read32 == normal.read32 &&
               m.cpu.fast_ram_limit == WINDOW,
           "no-debug bus selection restores direct RAM");
}

static void test_software_mmu_host_pointer_invalidation() {
    width_machine m;
    X86::x86_bus_access normal{}, debug{};
    normal.read8 = &width_machine::rd8;
    normal.read32 = &width_machine::rd32;
    debug.read8 = &width_machine::rd8;
    m.cpu.bus_access[0] = normal;
    m.cpu.bus_access[1] = debug;
    m.cpu.set_fast_ram(m.mem, WINDOW);
    build_page_tables(m.mem, 0x10000, 0x11000, 2048);
    enable_flat_paging(m, 0x10000);
    m.cpu.regs.EBX = 0x4000;
    const u32 value = 0x44332211;
    memcpy(m.mem + 0x4000, &value, 4);
    const u8 code[] = {0x8B, 0x03, 0x8B, 0x03, 0x8B, 0x03}; // three MOV EAX,[EBX]
    memcpy(m.mem + 0x100, code, sizeof code);

    m.cpu.step(); // fills the translated host page
    m.cpu.step(); // software-DTLB hit
    expect(m.cpu.regs.EAX == value && m.read32_count == 0,
           "software MMU serves a warmed RAM page directly");

    // Debug selection disables the direct RAM window without changing the guest translation.
    // The next access must not retain the old host pointer and must reach the debug-selected bus.
    m.cpu.select_bus_access<true>();
    m.cpu.step();
    expect(m.cpu.regs.EAX == value && m.read32_count == 1,
           "software MMU drops host pages when bus selection changes");
}

static void test_software_mmu_invlpg_and_cr3() {
    {
        machine<X86::v80586> m(true);
        m.reset_real();
        build_page_tables(m.mem, 0x10000, 0x11000, 2048);
        enable_flat_paging(m, 0x10000);
        map_page(m.mem, 0x11000, 0x4000, 0x5000);
        const u32 old_value = 0x11223344, new_value = 0xA1B2C3D4;
        memcpy(m.mem + 0x5000, &old_value, 4);
        memcpy(m.mem + 0x6000, &new_value, 4);
        m.cpu.regs.EBX = 0x4000;
        const u8 code[] = {
            0x8B, 0x13,             // MOV EDX,[EBX] -- warm the old mapping
            0x0F, 0x01, 0x3B,       // INVLPG [EBX]
            0x8B, 0x0B,             // MOV ECX,[EBX]
        };
        memcpy(m.mem + 0x100, code, sizeof code);

        m.cpu.step();
        map_page(m.mem, 0x11000, 0x4000, 0x6000);
        m.cpu.step();
        m.cpu.step();
        expect(m.cpu.regs.EDX == old_value && m.cpu.regs.ECX == new_value,
               "INVLPG invalidates the software-MMU host page");
    }

    {
        machine<X86::v80586> m(true);
        m.reset_real();
        build_page_tables(m.mem, 0x10000, 0x11000, 2048);
        build_page_tables(m.mem, 0x20000, 0x21000, 2048);
        map_page(m.mem, 0x11000, 0x4000, 0x5000);
        map_page(m.mem, 0x21000, 0x4000, 0x6000);
        enable_flat_paging(m, 0x10000);
        const u32 old_value = 0x55667788, new_value = 0xD4C3B2A1;
        memcpy(m.mem + 0x5000, &old_value, 4);
        memcpy(m.mem + 0x6000, &new_value, 4);
        m.cpu.regs.EBX = 0x4000;
        const u8 code[] = {
            0x8B, 0x13,                         // MOV EDX,[EBX]
            0xB8, 0x00, 0x00, 0x02, 0x00,       // MOV EAX,20000h
            0x0F, 0x22, 0xD8,                   // MOV CR3,EAX
            0x8B, 0x0B,                         // MOV ECX,[EBX]
        };
        memcpy(m.mem + 0x100, code, sizeof code);

        for (u32 n = 0; n < 4; n++) m.cpu.step();
        expect(m.cpu.regs.EDX == old_value && m.cpu.regs.ECX == new_value &&
                   m.cpu.regs.CR3 == 0x20000,
               "CR3 reload invalidates the software-MMU host page");
    }
}

static void test_software_mmu_permissions_and_dirty() {
    {
        machine<X86::v80586> m(true);
        m.reset_real();
        build_page_tables(m.mem, 0x10000, 0x11000, 2048);
        enable_flat_paging(m, 0x10000);
        m.cpu.regs.EBX = 0x4000;
        m.cpu.regs.ECX = 0xAABBCCDD;
        m.cpu.regs.EDX = 0x10203040;
        const u8 code[] = {
            0x8B, 0x03, // MOV EAX,[EBX] -- read-filled entry, D remains clear
            0x89, 0x0B, // MOV [EBX],ECX -- must re-enter xlate and set D
            0x89, 0x13, // MOV [EBX],EDX -- now eligible for a direct write hit
        };
        memcpy(m.mem + 0x100, code, sizeof code);
        const u32 pte_address = 0x11000 + 4 * 4;

        m.cpu.step();
        expect((m.mem[pte_address] & 0x60) == 0x20,
               "software MMU read sets A but not D");
        m.cpu.step();
        u32 stored{};
        memcpy(&stored, m.mem + 0x4000, 4);
        expect((m.mem[pte_address] & 0x60) == 0x60 && stored == m.cpu.regs.ECX,
               "software MMU first write sets D before storing");
        m.cpu.step();
        memcpy(&stored, m.mem + 0x4000, 4);
        expect(stored == m.cpu.regs.EDX,
               "software MMU writes directly after the D transition");
    }

    {
        machine<X86::v80586> m(true);
        m.reset_real();
        build_page_tables(m.mem, 0x10000, 0x11000, 2048, /*ro_page=*/4);
        enable_flat_paging(m, 0x10000, /*wp=*/true);
        m.cpu.regs.EBX = 0x4000;
        m.cpu.regs.ECX = 0xDEADBEEF;
        const u32 before = 0x89ABCDEF;
        memcpy(m.mem + 0x4000, &before, 4);
        const u8 code[] = {
            0x8B, 0x03, // warm a readable host page
            0x89, 0x0B, // supervisor write with CR0.WP=1 must #PF
        };
        memcpy(m.mem + 0x100, code, sizeof code);

        m.cpu.step();
        m.cpu.step();
        u32 after{};
        memcpy(&after, m.mem + 0x4000, 4);
        expect(after == before,
               "software MMU does not bypass read-only page permissions");
    }
}

static void test_paged_stack_fault_atomicity() {
    width_machine m;
    build_page_tables(m.mem, 0x10000, 0x11000, 2048, /*ro_page=*/3);
    m.cpu.regs.CR3 = 0x10000;
    m.cpu.regs.CR0 = 0x80010001u; // PG | WP | PE
    m.cpu.regs.ESP = 0x3002;
    m.cpu.regs.EBX = 0x44332211;
    m.mem[0x100] = 0x53; // push ebx: destination 2FFE-3001 crosses into the RO page
    const u8 before[4] = {m.mem[0x2FFE], m.mem[0x2FFF], m.mem[0x3000], m.mem[0x3001]};

    m.cpu.step();

    // Fault delivery uses the same unusable stack in this intentionally minimal machine and
    // therefore escalates through #DF to shutdown; CR2 is not stable after that second rollback.
    // The property under test is the first access's atomicity and restartable ESP.
    expect(m.cpu.regs.ESP == 0x3002 &&
               m.mem[0x2FFE] == before[0] && m.mem[0x2FFF] == before[1] &&
               m.mem[0x3000] == before[2] && m.mem[0x3001] == before[3] &&
               m.write32_count == 0,
           "page-crossing stack dword faults before committing");
}

} // namespace x86testfast

int test_x86_fastmem() {
    using namespace x86testfast;
    failures = checks = 0;

    for (const auto &sc : real_cases) {
        run_case<X86::v80386>(sc, false);
        run_case<X86::v80486>(sc, false);
        run_case<X86::v80586>(sc, false);
    }
    for (const auto &sc : paged_cases) {
        run_case<X86::v80386>(sc, true);
        run_case<X86::v80486>(sc, true);
        run_case<X86::v80586>(sc, true);
    }
    test_width_callbacks();
    test_debug_bus_selection();
    test_software_mmu_host_pointer_invalidation();
    test_software_mmu_invlpg_and_cr3();
    test_software_mmu_permissions_and_dirty();
    test_paged_stack_fault_atomicity();

    printf("\nx86 fastmem equivalence: %u checks, %u failed", checks, failures);
    if (failures) printf("  <-- the direct RAM window is NOT transparent");
    printf("\n");
    return failures ? 1 : 0;
}
