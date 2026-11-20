#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <dirent.h>

#include "helpers/int.h"
#include "helpers/path_util.h"
#include "component/cpu/x86/x86.h"

#include "x86_tests.h"

// Runs the SingleStepTests 8088 v2 corpus (converted by convert_8088.py) against X86::core.
// Compares final registers (delta-encoded), flags (through the per-file undefined-flags mask),
// and final RAM. Cycle counts are collected as statistics only -- the core has no BIU model.

namespace x86test {

static constexpr u32 MAGIC_V1 = 0x1A863F71;
static constexpr u32 MAGIC_V2 = 0x1A863F72; // adds per-test exception record (HALT-corpus, MOO-converted)
static constexpr u32 MAGIC_V3 = 0x1A863F73; // 386: 20 32-bit registers (cr0,cr3,eax..esp,sregs,eip,eflags,dr6,dr7)
static const char *REG32_NAMES[20] = {"cr0", "cr3", "eax", "ebx", "ecx", "edx", "esi", "edi",
                                      "ebp", "esp", "cs", "ds", "es", "fs", "gs", "ss", "eip", "eflags", "dr6", "dr7"};
static const char *REG_NAMES[14] = {"ax", "bx", "cx", "dx", "cs", "ss", "ds", "es",
                                    "sp", "bp", "si", "di", "ip", "flags"};

// files that need core features not yet implemented (kept empty on purpose: see failures instead)
static const char *test_skips[] = {""};

template<X86::variants V>
struct testbench {
    X86::core<V> cpu;
    u8 *mem{};
    u64 io_reads{}, io_writes{};
    u32 wlog[256]{};
    u32 wlog_n{};

    static u8 rd8(void *ptr, u32 addr) {
        auto *th = static_cast<testbench *>(ptr);
        return th->mem[addr & 0xFFFFFF];
    }

    static void wr8(void *ptr, u32 addr, u8 val) {
        auto *th = static_cast<testbench *>(ptr);
        th->mem[addr & 0xFFFFFF] = val;
        if (th->wlog_n < 256) th->wlog[th->wlog_n++] = addr & 0xFFFFFF;
    }

    static u8 in8(void *ptr, u16 port) {
        auto *th = static_cast<testbench *>(ptr);
        th->io_reads++;
        // The corpus README says every I/O read returns 0xFF, and every port on the capture rig does
        // -- except 0x22 and 0x23, where something on that board answers 0x7F and 0x42. That is a
        // property of the rig's I/O bus, not of the CPU, so it is modelled here in the bench and
        // never in the core. Five executions across E5 and 66E5 depend on it, all multi-byte reads
        // that spill into those ports (in ax,21h, in eax,1Fh, in eax,21h); the last of those is the
        // only one in the whole corpus that reaches 0x23.
        if (V == X86::v80386 && port == 0x22) return 0x7F;
        if (V == X86::v80386 && port == 0x23) return 0x42;
        return 0xFF;
    }

    static void out8(void *ptr, u16, u8) {
        auto *th = static_cast<testbench *>(ptr);
        th->io_writes++;
    }
};

struct reader {
    u8 *buf{};
    size_t sz{}, pos{};

    bool load(const char *path) {
        FILE *f = fopen(path, "rb");
        if (!f) return false;
        fseek(f, 0, SEEK_END);
        sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        buf = static_cast<u8 *>(malloc(sz));
        size_t got = fread(buf, 1, sz, f);
        fclose(f);
        pos = 0;
        return got == sz;
    }

    u8 r8() { return buf[pos++]; }

    u16 r16() {
        u16 v = buf[pos] | (static_cast<u16>(buf[pos + 1]) << 8);
        pos += 2;
        return v;
    }

    u32 r32() {
        u32 v;
        memcpy(&v, buf + pos, 4);
        pos += 4;
        return v;
    }
};

template<X86::variants V>
static void set_reg(X86::core<V> &cpu, u32 idx, u16 val) {
    X86::REGS &r = cpu.regs;
    switch (idx) {
        case 0: r.AX = val; break;
        case 1: r.BX = val; break;
        case 2: r.CX = val; break;
        case 3: r.DX = val; break;
        case 4: r.CS = val; break;
        case 5: r.SS = val; break;
        case 6: r.DS = val; break;
        case 7: r.ES = val; break;
        case 8: r.SP = val; break;
        case 9: r.BP = val; break;
        case 10: r.SI = val; break;
        case 11: r.DI = val; break;
        case 12: r.IP = val; break;
        case 13: r.F.setword(val, 0x0FD5, X86::cpu_traits<V>::flags_top_zero ? 0x0002 : 0xF002); break;
        default: break;
    }
}

template<X86::variants V>
static void set_reg32(X86::core<V> &cpu, u32 idx, u32 val) {
    X86::REGS &r = cpu.regs;
    switch (idx) {
        case 0: r.CR0 = val; break;
        case 1: r.CR3 = val; break;
        case 2: r.EAX = val; break;
        case 3: r.EBX = val; break;
        case 4: r.ECX = val; break;
        case 5: r.EDX = val; break;
        case 6: r.ESI = val; break;
        case 7: r.EDI = val; break;
        case 8: r.EBP = val; break;
        case 9: r.ESP = val; break;
        case 10: r.CS = val & 0xFFFF; break;
        case 11: r.DS = val & 0xFFFF; break;
        case 12: r.ES = val & 0xFFFF; break;
        case 13: r.FS = val & 0xFFFF; break;
        case 14: r.GS = val & 0xFFFF; break;
        case 15: r.SS = val & 0xFFFF; break;
        case 16: r.EIP = val; break;
        case 17: r.F.unpack(val); break;
        case 18: r.DR6 = val; break;
        case 19: r.DR7 = val; break;
        default: break;
    }
}

template<X86::variants V>
static u32 get_reg32(X86::core<V> &cpu, u32 idx) {
    X86::REGS &r = cpu.regs;
    switch (idx) {
        case 0: return r.CR0;
        case 1: return r.CR3;
        case 2: return r.EAX;
        case 3: return r.EBX;
        case 4: return r.ECX;
        case 5: return r.EDX;
        case 6: return r.ESI;
        case 7: return r.EDI;
        case 8: return r.EBP;
        case 9: return r.ESP;
        case 10: return r.CS;
        case 11: return r.DS;
        case 12: return r.ES;
        case 13: return r.FS;
        case 14: return r.GS;
        case 15: return r.SS;
        case 16: return r.EIP;
        case 17: return r.F.pack();
        case 18: return r.DR6;
        case 19: return r.DR7;
        default: return 0;
    }
}

template<X86::variants V>
static u16 get_reg(X86::core<V> &cpu, u32 idx) {
    X86::REGS &r = cpu.regs;
    switch (idx) {
        case 0: return r.AX;
        case 1: return r.BX;
        case 2: return r.CX;
        case 3: return r.DX;
        case 4: return r.CS;
        case 5: return r.SS;
        case 6: return r.DS;
        case 7: return r.ES;
        case 8: return r.SP;
        case 9: return r.BP;
        case 10: return r.SI;
        case 11: return r.DI;
        case 12: return r.IP;
        case 13: return r.F.getword(0x0FD5, X86::cpu_traits<V>::flags_top_zero ? 0x0002 : 0xF002);
        default: return 0;
    }
}

#include "x86_386ex_silicon_runs.inc"

static bool x86_386ex_silicon_run(const char *file, u32 test) {
    static const auto runs = [] {
        std::unordered_map<std::string, std::unordered_set<u32>> map;
        for (const auto &entry : x86_386ex_silicon_runs) {
            auto &tests = map[entry.file];
            for (const char *p = entry.tests; *p;) {
                char *end{};
                tests.insert(static_cast<u32>(strtoul(p, &end, 10)));
                p = *end ? end + 1 : end;
            }
        }
        return map;
    }();
    const auto found = runs.find(file);
    return found != runs.end() && found->second.count(test);
}

struct file_result {
    u32 passed{}, failed{};
    u32 undefined_sib_matched{}, silicon_specific{};
    i64 cyc_delta_sum{};
    u64 cyc_total{};
};

template<X86::variants V>
static bool do_file(const char *path, const char *fname, testbench<V> &tb, file_result &fr, u32 max_fail_prints) {
    reader rd{};
    if (!rd.load(path)) {
        printf("\ncould not read %s", path);
        return false;
    }
    u32 magic = rd.r32();
    if (magic != MAGIC_V1 && magic != MAGIC_V2 && magic != MAGIC_V3) {
        printf("\nbad magic in %s", fname);
        free(rd.buf);
        return false;
    }
    bool v3 = magic == MAGIC_V3;
    bool v2 = magic == MAGIC_V2 || v3;
    u32 nreg = v3 ? 20 : 14;
    u16 flags_mask = rd.r16();
    u32 num_tests = rd.r32();
    u32 printed = 0;

    struct ramrec {
        u32 addr;
        u8 val;
    };
    static ramrec iram[4096], fram[4096];

    for (u32 tn = 0; tn < num_tests; tn++) {
        char name[128];
        u16 nlen = rd.r16();
        u32 ncopy = nlen < 127 ? nlen : 127;
        memcpy(name, rd.buf + rd.pos, ncopy);
        name[ncopy] = 0;
        rd.pos += nlen;

        tb.cpu.reset();
        u32 initial_regs[20]{};
        if (v3) {
            for (u32 i = 0; i < 20; i++) {
                initial_regs[i] = rd.r32();
                set_reg32(tb.cpu, i, initial_regs[i]);
            }
        } else {
            for (u32 i = 0; i < 14; i++) set_reg(tb.cpu, i, rd.r16());
        }
        { // caches follow the directly-poked selectors (corpus state is plain real mode)
            X86::REGS &r = tb.cpu.regs;
            u16 sels[6] = {r.ES, r.CS, r.SS, r.DS, r.FS, r.GS};
            for (u32 i = 0; i < 6; i++) tb.cpu.segd[i] = {static_cast<u32>(sels[i]) << 4, 0xFFFF, false};
        }

        u32 n_iram = rd.r32();
        for (u32 i = 0; i < n_iram; i++) {
            u32 addr = rd.r32();
            u8 val = rd.r8();
            tb.mem[addr & 0xFFFFFF] = val;
            if (i < 4096) iram[i] = {addr, val};
        }

        tb.wlog_n = 0;
        u64 cyc_before = tb.cpu.cycles;
        u16 start_cs = tb.cpu.regs.CS, start_ip = tb.cpu.regs.IP;
        tb.cpu.step();
        // the v3 (MOO/HALT) capture rig runs until HLT: an instruction that lands exactly back
        // on itself (e.g. RET whose stack slot holds its own address) executes again on hardware.
        // The 8088 corpus is true single-step -- no rerun there.
        for (u32 spin = 0; v3 && spin < 4 && !tb.cpu.halted &&
                           tb.cpu.regs.CS == start_cs && tb.cpu.regs.IP == start_ip; spin++)
            tb.cpu.step();
        u64 took = tb.cpu.cycles - cyc_before;

        u32 present = v3 ? rd.r32() : rd.r16();
        u32 exp_regs[20];
        for (u32 i = 0; i < nreg; i++)
            if (present & (1u << i)) exp_regs[i] = v3 ? rd.r32() : rd.r16();

        u32 n_fram = rd.r32();
        for (u32 i = 0; i < n_fram; i++) {
            u32 addr = rd.r32();
            u8 val = rd.r8();
            if (i < 4096) fram[i] = {addr, val};
        }

        u32 num_cycles = rd.r32();
        fr.cyc_delta_sum += static_cast<i64>(took) - num_cycles;
        fr.cyc_total += num_cycles;
        u8 has_exc = 0, exc_num = 0;
        u32 flag_addr = 0;
        if (v2) {
            has_exc = rd.r8();
            exc_num = rd.r8();
            flag_addr = rd.r32();
        }

        bool ok = true;
        char why[256];
        why[0] = 0;
        // divide-error path: divider flags are undefined (corpus FAQ: mask them); success-path
        // flags stay fully verified through the file mask
        u16 fmask = flags_mask;
        for (u32 i = 0; i < nreg; i++) {
            if (!(present & (1u << i))) continue;
            u32 expected = exp_regs[i];
            u32 got = v3 ? get_reg32(tb.cpu, i) : get_reg(tb.cpu, i);
            if (!v3 && i == 13) {
                expected &= fmask;
                got &= fmask;
            }
            if (v3 && i == 17) {
                expected = (expected & 0xFFFF0000u) | (expected & fmask & 0xFFFF);
                got = (got & 0xFFFF0000u) | (got & fmask & 0xFFFF);
            }
            if (got != expected && ok) {
                snprintf(why, sizeof(why), "%s expected %08X got %08X", v3 ? REG32_NAMES[i] : REG_NAMES[i], expected, got);
                ok = false;
            }
        }
        for (u32 i = 0; i < n_fram && i < 4096; i++) {
            u32 a = fram[i].addr & 0xFFFFFF;
            if (tb.mem[a] == fram[i].val) continue;
            // Pushed flags are undefined bits (corpus FAQ). JOC_X86_DE_FLAGS=1 compares them for
            // divide errors anyway, to measure the divider model against the captured silicon.
            static const bool de_flags = getenv("JOC_X86_DE_FLAGS") != nullptr;
            if (has_exc && a >= flag_addr && a <= flag_addr + 1 && !(de_flags && exc_num == 0))
                continue;
            if (ok) {
                snprintf(why, sizeof(why), "ram[%05X] expected %02X got %02X", fram[i].addr, fram[i].val, tb.mem[a]);
                ok = false;
            }
        }

        // scrub all touched RAM (initial setup, expected finals, and every actual write) so tests stay independent
        for (u32 i = 0; i < n_iram && i < 4096; i++) tb.mem[iram[i].addr & 0xFFFFFF] = 0;
        for (u32 i = 0; i < n_fram && i < 4096; i++) tb.mem[fram[i].addr & 0xFFFFFF] = 0;
        for (u32 i = 0; i < tb.wlog_n; i++) tb.mem[tb.wlog[i]] = 0;

        // The 80386 corpus was recorded on a KU80C386EX, a low-power part that resolves several
        // cases differently from a normal 386. We emulate a normal 386. An execution of the
        // undefined SIB row is outside the defined ISA whatever it produces, so it never counts
        // as a pass. A mismatch is excused only for a run on the checked-in 386EX list, which
        // was proven once by replaying each run as that chip (x86_386ex_silicon_runs.inc).
        // Everything else is a real failure.
        if constexpr (V == X86::v80386) {
            if (tb.cpu.d.undefined_sib && ok) { fr.undefined_sib_matched++; continue; }
            if (!ok && x86_386ex_silicon_run(fname, tn)) { fr.silicon_specific++; continue; }
        }

        if (ok) fr.passed++;
        else {
            fr.failed++;
            if (printed < max_fail_prints) {
                printf("\n  FAIL %s #%d (%s): %s", fname, tn, name, why);
                if (v3 && getenv("JOC_X86_VERBOSE"))
                    printf("\n    init cr0=%08X eax=%08X ebx=%08X ecx=%08X edx=%08X "
                           "esi=%08X edi=%08X ebp=%08X esp=%08X cs=%04X ds=%04X ss=%04X "
                           "eip=%08X eflags=%08X",
                           initial_regs[0], initial_regs[2], initial_regs[3], initial_regs[4],
                           initial_regs[5], initial_regs[6], initial_regs[7], initial_regs[8],
                           initial_regs[9], initial_regs[10] & 0xFFFF, initial_regs[11] & 0xFFFF,
                           initial_regs[15] & 0xFFFF, initial_regs[16], initial_regs[17]);
                if (v3 && getenv("JOC_X86_VERBOSE")) {
                    printf("\n    exception=%s vector=%u flag_addr=%08X initial_ram:",
                           has_exc ? "yes" : "no", exc_num, flag_addr);
                    for (u32 i = 0; i < std::min<u32>(n_iram, 16); i++)
                        printf(" %05X:%02X", iram[i].addr, iram[i].val);
                }
                printed++;
            }
        }
    }
    free(rd.buf);
    return true;
}

} // namespace x86test

template<X86::variants V>
static void run_x86_corpus(const char *subdir, const char *label) {
    using namespace x86test;
    char PATH[500];
    construct_path_with_home(PATH, sizeof(PATH), subdir);

    testbench<V> tb{};
    tb.mem = static_cast<u8 *>(calloc(1, 0x1000000));
    tb.cpu.bus_ptr = &tb;
    tb.cpu.read8 = &testbench<V>::rd8;
    tb.cpu.write8 = &testbench<V>::wr8;
    tb.cpu.in8 = &testbench<V>::in8;
    tb.cpu.out8 = &testbench<V>::out8;

    DIR *dir = opendir(PATH);
    if (!dir) {
        printf("\nno 8088 test corpus at %s (run convert_8088.py)", PATH);
        free(tb.mem);
        return;
    }

    u32 files_run = 0, files_clean = 0;
    u64 total_pass = 0, total_fail = 0;
    u64 total_undefined_sib_matched = 0, total_silicon_specific = 0;
    struct dirent *ep;
    while ((ep = readdir(dir))) {
        if (!strstr(ep->d_name, ".json.bin")) continue;
        if (const char *only = getenv("JOC_X86_ONLY_FILE"))
            if (!strstr(ep->d_name, only)) continue;
        bool skip = false;
        for (auto &s : test_skips)
            if (s[0] && strstr(ep->d_name, s)) skip = true;
        if (skip) continue;

        char fpath[600];
        snprintf(fpath, sizeof(fpath), "%s%s", PATH, ep->d_name);
        file_result fr{};
        if (!do_file(fpath, ep->d_name, tb, fr, 3)) continue;
        files_run++;
        total_pass += fr.passed;
        total_fail += fr.failed;
        total_undefined_sib_matched += fr.undefined_sib_matched;
        total_silicon_specific += fr.silicon_specific;
        if (fr.failed == 0) {
            files_clean++;
            f64 cpi = fr.cyc_total ? static_cast<f64>(fr.cyc_delta_sum) / static_cast<f64>(fr.cyc_total) : 0;
            printf("\n%-16s pass %5d", ep->d_name, fr.passed);
            if (fr.undefined_sib_matched || fr.silicon_specific)
                printf("  %d excluded", fr.undefined_sib_matched + fr.silicon_specific);
            printf("  (cyc delta %+.1f%%)", 100.0 * cpi);
        } else printf("\n%-16s pass %5d FAIL %5d", ep->d_name, fr.passed, fr.failed);
    }
    closedir(dir);

    printf("\n\n%s: %d/%d files clean, %llu passed, %llu failed\n",
           label, files_clean, files_run, static_cast<unsigned long long>(total_pass),
           static_cast<unsigned long long>(total_fail));
    if (total_undefined_sib_matched || total_silicon_specific)
        printf("%s: %llu executions excluded from the defined-ISA result -- %llu used the undefined "
               "SIB row and agreed with the capture anyway, %llu differed and are on the "
               "checked-in list of KU80C386EX capture-chip runs\n",
               label,
               static_cast<unsigned long long>(total_undefined_sib_matched + total_silicon_specific),
               static_cast<unsigned long long>(total_undefined_sib_matched),
               static_cast<unsigned long long>(total_silicon_specific));
    free(tb.mem);
}

void test_x86() {
    const bool only_386 = getenv("JOC_X86_ONLY_386");
    if (!only_386) {
        run_x86_corpus<X86::v8086>("dev/i8086_json/v2/", "x86 8088 SSTs");
        run_x86_corpus<X86::v80286>("dev/i80286_json/v1/", "x86 80286 SSTs");
    }
    run_x86_corpus<X86::v80386>("dev/i80386_json/v1/", "x86 80386 SSTs");
}
