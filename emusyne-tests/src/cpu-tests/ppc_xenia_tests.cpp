// Xenia's PowerPC instruction tests, run on emusyne's PPC core.
//
// usage: ppc-xenia-tests [DIR] [--only TEXT] [--verbose] [--jit]
//        ppc-xenia-tests --fuzz COUNT [--seed N] [--only NAMES] [--segment] (x86-64 Windows or Linux: random programs through its JIT tier)
//
// DIR (default ~/dev/ppc_xenia) holds the .ppctest files tools/ppc_xenia_tests.py makes from
// xenia's src/xenia/cpu/ppc/testing. Each test runs as Xenia's runner runs it: fresh zeroed
// registers and memory, the code at 0x80000000, lr 0xBCBCBCBC, until it returns there; then its
// REGISTER_OUT and MEMORY_OUT are compared. The CPU runs in 32-bit mode (MSR[SF] clear), as Xbox
// 360 titles do and as the tests expect: record forms compare a result's low word, carries come out
// of bit 32, and addresses are 32 bits.
//
// The CPU starts with MSR[FP] and MSR[VEC] set. Vector registers are four words, element 0 first:
// [41200000, C1200000, 41700000, C1700000]. A test that stops at an instruction the core does not
// decode counts as unimplemented. Only a
// wrong result, or any other stop, is a failure. Exit status: 0 when nothing failed, 1 when
// something did, 77 when there are no vectors.
//
// --jit (AArch64): each test also runs with the direct tier's native code wherever it compiles (the
// interpreter for the instructions it stops before), and its result is compared with Xenia's
// expectations and with the interpreter's own run, every register and every byte of memory either
// touched. A difference is a failure. The JIT's code runs in this process as engine::enter runs it at
// EL1: guest memory a 4 GB window, dispatch an aperture whose slots for the test's code and the
// return address end the native run (jit::ret_stub, entered through jit::entry_stub), a run state with its guard pages writable (none
// armed), the engine's own layout (ci::make_layout) and its choice of FP and VMX contexts.
// mir-code-alloc.h defines MAP_FAILED as NULL: taken first, and its definition dropped for mman's.
#include <cstddef>
#include "vendor/mir/mir-code-alloc.h"
#undef MAP_FAILED
#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "component/cpu/ppc/ppc.h"
// --jit's hosts: AArch64 (POSIX), and x86-64 Windows and Linux (the MIR tier's port).
#if defined(__aarch64__) || (defined(__x86_64__) && (defined(_WIN32) || defined(__linux__)))
#define PPC_TESTS_JIT 1
#include <new>
#include <csetjmp>
#include <csignal>
#if defined(_WIN32)
#include <windows.h>
#include <chrono>
#include <immintrin.h>
#include <thread>
#else
#include <chrono>
#include <pthread.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#if defined(__x86_64__)
#include <immintrin.h>
#include <ucontext.h>
#endif
#endif
#include "component/cpu/ppc/ci/ppc_ci.h"
#include "component/cpu/ppc/jit/ppc_jit.h"
#include "helpers/jit_guards.h"
#include "helpers/window_segment.h"
#include "helpers/mir_code_allocator.h"
#endif

namespace {

constexpr u32 START_ADDRESS = 0x80000000u;
constexpr u32 RETURN_ADDRESS = 0xbcbcbcbcu;
constexpr u64 STEP_LIMIT = 1'000'000;

struct test_case {
    std::string file, name, skip;
    std::shared_ptr<std::vector<u8>> code;
    u32 entry{};
    std::vector<std::pair<std::string, std::string>> in, out;
    std::vector<std::pair<u32, std::vector<u8>>> mem_in, mem_out;
};

std::vector<u8> hex_bytes(const std::string &text) {
    std::vector<u8> out;
    std::string digits;
    for (char c : text)
        if (std::isxdigit(static_cast<unsigned char>(c))) digits += c;
    for (size_t i = 0; i + 1 < digits.size(); i += 2) out.push_back(static_cast<u8>(std::stoul(digits.substr(i, 2), nullptr, 16)));
    return out;
}

std::vector<test_case> load_file(const std::string &path, const std::string &file) {
    std::vector<test_case> tests;
    std::ifstream in(path);
    std::shared_ptr<std::vector<u8>> code;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back(); // a file written with Windows' line ends, read elsewhere
        if (line.empty() || line[0] == '#') continue;
        std::istringstream words(line);
        std::string key;
        words >> key;
        std::string rest;
        std::getline(words, rest);
        rest.erase(0, rest.find_first_not_of(' '));
        if (key == "code") {
            code = std::make_shared<std::vector<u8>>(hex_bytes(rest));
        } else if (key == "test") {
            test_case t;
            std::istringstream fields(rest);
            std::string offset;
            fields >> t.name >> offset;
            t.file = file;
            t.code = code;
            t.entry = static_cast<u32>(std::stoul(offset, nullptr, 16));
            tests.push_back(std::move(t));
        } else if (!tests.empty()) {
            test_case &t = tests.back();
            const size_t space = rest.find(' ');
            const std::string first = rest.substr(0, space), second = space == std::string::npos ? "" : rest.substr(space + 1);
            if (key == "skip") t.skip = rest;
            else if (key == "in") t.in.emplace_back(first, second);
            else if (key == "out") t.out.emplace_back(first, second);
            else if (key == "mem_in") t.mem_in.emplace_back(static_cast<u32>(std::stoul(first, nullptr, 16)), hex_bytes(second));
            else if (key == "mem_out") t.mem_out.emplace_back(static_cast<u32>(std::stoul(first, nullptr, 16)), hex_bytes(second));
        }
    }
    return tests;
}

// Zeroed memory, in 4 KiB pages made as they are touched.
struct test_memory {
    std::unordered_map<u32, std::unique_ptr<std::array<u8, 4096>>> pages;
    void (*backdrop)(u8 *to, u32 page){}; // what a page holds at its first touch (none: zeros)
    u8 &at(u32 address) {
        auto &page = pages[address >> 12];
        if (!page) {
            page = std::make_unique<std::array<u8, 4096>>();
            if (backdrop) backdrop(page->data(), address >> 12);
        }
        return (*page)[address & 0xfff];
    }
    static u64 read(void *ctx, u64 ea, u32 size) {
        auto *m = static_cast<test_memory *>(ctx);
        u64 v = 0;
        for (u32 i = 0; i < size; ++i) v = (v << 8) | m->at(static_cast<u32>(ea) + i);
        return v;
    }
    static void write(void *ctx, u64 ea, u32 size, u64 value) {
        auto *m = static_cast<test_memory *>(ctx);
        for (u32 i = 0; i < size; ++i) m->at(static_cast<u32>(ea) + i) = static_cast<u8>(value >> (8 * (size - 1 - i)));
    }
    static u32 fetch(void *ctx, u64 ea) { return static_cast<u32>(read(ctx, ea, 4)); }
};

// A register value as Xenia's tests write it: hex with 0x, else decimal, either signed, perhaps with
// a C suffix (0x0123456789ABCDEFull).
bool parse_value(const std::string &text, u64 &out) {
    const char *s = text.c_str();
    const bool negative = *s == '-';
    if (negative) ++s;
    char *end = nullptr;
    const u64 v = std::strtoull(s, &end, 0);
    while (*end == 'u' || *end == 'U' || *end == 'l' || *end == 'L') ++end;
    if (end == s || *end) return false;
    out = negative ? ~v + 1 : v;
    return true;
}

enum class outcome { pass, fail, unimplemented, skipped };

struct result {
    outcome kind{};
    std::string detail;
};

// An FPR's value: its 64-bit image in hex, or a decimal number (25.0, -1.0) as a double.
bool parse_fpr(const std::string &text, u64 &out) {
    if (text.rfind("0x", 0) == 0 || text.rfind("0X", 0) == 0) return parse_value(text, out);
    char *end = nullptr;
    const double d = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || *end) return false;
    out = std::bit_cast<u64>(d);
    return true;
}

bool is_fpr(const std::string &reg, u32 &n) {
    if (reg.size() < 2 || reg[0] != 'f') return false;
    char *end = nullptr;
    n = static_cast<u32>(std::strtoul(reg.c_str() + 1, &end, 10));
    return *end == 0 && n < 32;
}

bool is_vr(const std::string &reg, u32 &n) {
    if (reg.size() < 2 || reg[0] != 'v') return false;
    char *end = nullptr;
    n = static_cast<u32>(std::strtoul(reg.c_str() + 1, &end, 10));
    return *end == 0 && n < 128;
}

// A vector register's value: [w0, w1, w2, w3], each a word in hex.
bool parse_vr(const std::string &text, PPC::vr128 &out) {
    if (text.empty() || text.front() != '[' || text.back() != ']') return false;
    std::stringstream in(text.substr(1, text.size() - 2));
    std::string item;
    int i = 0;
    while (std::getline(in, item, ',')) {
        if (i == 4) return false;
        char *end = nullptr;
        const unsigned long long v = std::strtoull(item.c_str(), &end, 16);
        while (end && std::isspace(static_cast<unsigned char>(*end))) ++end;
        if (end == item.c_str() || *end || v > 0xffffffffull) return false;
        out.w[i++] = static_cast<u32>(v);
    }
    return i == 4;
}

bool is_gpr(const std::string &reg, u32 &n) {
    if (reg.size() < 2 || reg[0] != 'r') return false;
    char *end = nullptr;
    n = static_cast<u32>(std::strtoul(reg.c_str() + 1, &end, 10));
    return *end == 0 && n < 32;
}

std::string disassembly(const test_case &t) {
    std::string text;
    for (u32 at = t.entry; at + 4 <= t.code->size() && at < t.entry + 4 * 32; at += 4) {
        const u8 *p = t.code->data() + at;
        const u32 op = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        char line[96];
        PPC::disassemble(op, START_ADDRESS + at, line, sizeof line);
        char row[128];
        std::snprintf(row, sizeof row, "      %08x  %08x  %s\n", START_ADDRESS + at, op, line);
        text += row;
        if (op == 0x4e800020) break; // blr
    }
    return text;
}

// The test's inputs into a fresh core, as Xenia's runner starts a test (its memory set by the caller).
std::string prepare(PPC::core &cpu, const test_case &t) {
    cpu.reset();
    cpu.regs.msr &= ~PPC::MSR_SF;
    cpu.regs.msr |= PPC::MSR_FP | PPC::MSR_VEC;
    // Xenia's thread: a stack below the code, the processor control region below that.
    cpu.regs.gpr[1] = START_ADDRESS - 0x100;
    cpu.regs.gpr[13] = START_ADDRESS - 0x10000 - 0x1000;
    for (const auto &[reg, value] : t.in) {
        u64 v{};
        u32 n{};
        if (is_fpr(reg, n)) {
            if (!parse_fpr(value, v)) return "cannot read REGISTER_IN " + reg + " " + value;
            cpu.regs.fpr[n] = v;
            continue;
        }
        if (is_vr(reg, n)) {
            if (!parse_vr(value, cpu.regs.vr[n])) return "cannot read REGISTER_IN " + reg + " " + value;
            continue;
        }
        if (!parse_value(value, v)) return "cannot read REGISTER_IN " + reg + " " + value;
        if (is_gpr(reg, n)) cpu.regs.gpr[n] = v;
        else if (reg == "cr") cpu.regs.set_cr_value(static_cast<u32>(v));
        else return "REGISTER_IN names " + reg + ", which the runner does not set";
    }
    cpu.regs.lr = RETURN_ADDRESS;
    cpu.regs.pc = START_ADDRESS + t.entry;
    return {};
}

// Its REGISTER_OUT and MEMORY_OUT against a finished core and its memory (byte_at): what is wrong,
// or nothing.
template<typename ByteAt> result check(const test_case &t, const PPC::core &cpu, ByteAt byte_at) {
    std::string wrong;
    for (const auto &[reg, value] : t.out) {
        u64 want{}, got{};
        u32 n{};
        if (is_vr(reg, n)) {
            PPC::vr128 vwant{};
            if (!parse_vr(value, vwant)) return {outcome::fail, "cannot read REGISTER_OUT " + reg + " " + value};
            const PPC::vr128 &vgot = cpu.regs.vr[n];
            if (std::memcmp(vwant.w, vgot.w, sizeof vwant.w)) {
                char line[160];
                std::snprintf(line, sizeof line, "    %-4s want [%08X, %08X, %08X, %08X] got [%08X, %08X, %08X, %08X]\n",
                              reg.c_str(), vwant.w[0], vwant.w[1], vwant.w[2], vwant.w[3], vgot.w[0], vgot.w[1],
                              vgot.w[2], vgot.w[3]);
                wrong += line;
            }
            continue;
        }
        if (is_fpr(reg, n)) {
            if (!parse_fpr(value, want)) return {outcome::fail, "cannot read REGISTER_OUT " + reg + " " + value};
            got = cpu.regs.fpr[n];
        } else if (!parse_value(value, want)) {
            return {outcome::fail, "cannot read REGISTER_OUT " + reg + " " + value};
        } else if (is_gpr(reg, n)) got = cpu.regs.gpr[n];
        else if (reg == "cr") { got = cpu.regs.cr_value(); want &= 0xffffffffu; }
        else return {outcome::fail, "REGISTER_OUT names " + reg + ", which the runner does not check"};
        if (got != want) {
            char line[128];
            std::snprintf(line, sizeof line, "    %-4s want %016llx got %016llx\n", reg.c_str(),
                          static_cast<unsigned long long>(want), static_cast<unsigned long long>(got));
            wrong += line;
        }
    }
    for (const auto &[address, bytes] : t.mem_out)
        for (size_t i = 0; i < bytes.size(); ++i) {
            const u8 got = byte_at(address + static_cast<u32>(i));
            if (got != bytes[i]) {
                char line[96];
                std::snprintf(line, sizeof line, "    mem %08x want %02x got %02x\n", address + static_cast<u32>(i), bytes[i], got);
                wrong += line;
            }
        }
    if (!wrong.empty()) return {outcome::fail, wrong + disassembly(t)};
    return {outcome::pass, {}};
}

// The interpreter's run of a test (the reference), its core and memory left for a comparison.
result run_interpreted(const test_case &t, PPC::core &cpu, test_memory &memory) {
    for (size_t i = 0; i < t.code->size(); ++i) memory.at(START_ADDRESS + static_cast<u32>(i)) = (*t.code)[i];
    for (const auto &[address, bytes] : t.mem_in)
        for (size_t i = 0; i < bytes.size(); ++i) memory.at(address + static_cast<u32>(i)) = bytes[i];
    if (std::string error = prepare(cpu, t); !error.empty()) return {outcome::fail, error};
    cpu.mem = {&memory, test_memory::read, test_memory::write, test_memory::fetch};
    u64 steps = 0;
    while (static_cast<u32>(cpu.regs.pc) != RETURN_ADDRESS && !cpu.stopped && steps < STEP_LIMIT) steps += cpu.run(1);
    if (cpu.stopped) {
        const bool unknown = !std::strncmp(cpu.stop_reason, "unknown instruction", 19);
        return {unknown ? outcome::unimplemented : outcome::fail, cpu.stop_reason};
    }
    if (steps >= STEP_LIMIT) return {outcome::fail, "did not return within a million instructions"};
    return check(t, cpu, [&](u32 a) { return memory.at(a); });
}

result run_test(const test_case &t) {
    if (!t.skip.empty()) return {outcome::skipped, t.skip};
    test_memory memory;
    PPC::core cpu;
    return run_interpreted(t, cpu, memory);
}

#if defined(PPC_TESTS_JIT)
namespace jit_mode {

#if defined(_WIN32)
// Windows: code memory read-write-execute throughout; the window and the aperture reserved, their pages committed
// (zero) at their first touch, by host code or native code alike (on_fault).
void write_mode(bool) {}
void *code_map(size_t len, void *) { return VirtualAlloc(nullptr, len, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE); }
int code_unmap(void *p, size_t, void *) { return VirtualFree(p, 0, MEM_RELEASE) ? 0 : -1; }
int code_protect(void *, size_t, MIR_mem_protect_t, void *) { return 0; }
MIR_code_alloc allocator{code_map, code_unmap, code_protect, nullptr, nullptr};

constexpr u64 WINDOW_BYTES = 4ull << 30, APERTURE_BYTES = 8ull << 30;
struct reserved_range { std::atomic<uintptr_t> base{}; std::atomic<u64> bytes{}; };
reserved_range reserved[64];
void catch_native_faults();
void *map_zeroed(u64 bytes) {
    catch_native_faults(); // the commit at a first touch, host code's included
    void *p = VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_READWRITE);
    if (!p) return nullptr;
    for (auto &r : reserved) {
        uintptr_t none = 0;
        if (r.base.compare_exchange_strong(none, reinterpret_cast<uintptr_t>(p))) {
            r.bytes = bytes;
            break;
        }
    }
    return p;
}
void munmap(void *p, u64) {
    for (auto &r : reserved)
        if (r.base == reinterpret_cast<uintptr_t>(p)) r.base = 0;
    VirtualFree(p, 0, MEM_RELEASE);
}
bool commit_on_touch(uintptr_t address) {
    for (auto &r : reserved) {
        const uintptr_t b = r.base.load();
        if (b && address - b < r.bytes.load())
            return VirtualAlloc(reinterpret_cast<void *>(address & ~uintptr_t{4095}), 4096, MEM_COMMIT, PAGE_READWRITE) != nullptr;
    }
    return false;
}
void *aligned_page_alloc(size_t bytes) { return _aligned_malloc(bytes, 4096); }
#else
// The JIT's code memory: MAP_JIT where macOS asks for it, writable around compiles (write_mode).
void write_mode(bool on) {
#if defined(__APPLE__)
    pthread_jit_write_protect_np(on ? 0 : 1);
#else
    (void)on;
#endif
}
void *code_map(size_t len, void *) {
#if defined(__APPLE__)
    void *p = mmap(nullptr, len, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
#else
    void *p = mmap(nullptr, len, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
#endif
    return p == reinterpret_cast<void *>(-1) ? nullptr : p;
}
int code_unmap(void *p, size_t len, void *) { return munmap(p, len); }
int code_protect(void *p, size_t len, MIR_mem_protect_t prot, void *) {
    write_mode(prot == PROT_WRITE_EXEC);
    if (prot != PROT_WRITE_EXEC) __builtin___clear_cache(static_cast<char *>(p), static_cast<char *>(p) + len);
    return 0;
}
MIR_code_alloc allocator{code_map, code_unmap, code_protect, nullptr, nullptr};

constexpr u64 WINDOW_BYTES = 4ull << 30, APERTURE_BYTES = 8ull << 30;

void *map_zeroed(u64 bytes) {
    void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    return p == reinterpret_cast<void *>(-1) ? nullptr : p;
}
void *aligned_page_alloc(size_t bytes) { return std::aligned_alloc(4096, bytes); }
#endif

// What every native run shares: the aperture, the run state (its four guard pages after it), the
// layout, and the record the test's dispatch slots hold (its code a ret: the native run ends).
struct env {
    u8 *aperture{};
    PPC::ci::run_state *rs{};
    PPC::jit::layout L{};
    struct alignas(16) record {
        const void *cells{};
        const void *entry{};
        u64 p[2]{};
    } stop{};
    bool ready{};
};
env &shared() {
    static env e = [] {
        env v;
        jsm::mir_code::select_allocator(&allocator);
        v.aperture = static_cast<u8 *>(map_zeroed(APERTURE_BYTES));
        void *page = aligned_page_alloc(5 * 4096);
        std::memset(page, 0, 5 * 4096);
        v.rs = new (page) PPC::ci::run_state{};
        PPC::core probe;
        write_mode(true);
        v.L = PPC::ci::make_layout(probe, *v.rs, true, false, false);
        v.stop.entry = PPC::jit::ret_stub();
        write_mode(false);
        v.ready = v.aperture && v.L.ready && v.stop.entry;
        return v;
    }();
    return e;
}

// Guest memory in the window (bytes in the guest's order, as native code reads them).
struct window_memory {
    u8 *base;
    static u64 read(void *ctx, u64 ea, u32 size) {
        const u8 *b = static_cast<window_memory *>(ctx)->base;
        u64 v = 0;
        for (u32 i = 0; i < size; ++i) v = (v << 8) | b[static_cast<u32>(ea + i)];
        return v;
    }
    static void write(void *ctx, u64 ea, u32 size, u64 value) {
        u8 *b = static_cast<window_memory *>(ctx)->base;
        for (u32 i = 0; i < size; ++i) b[static_cast<u32>(ea + i)] = static_cast<u8>(value >> (8 * (size - 1 - i)));
    }
    static u32 fetch(void *ctx, u64 ea) { return static_cast<u32>(read(ctx, ea, 4)); }
};

struct tally {
    u64 compared{}, differ{}, native_instructions{}, interpreted{}, blocks{}, tests_native{};
    std::map<std::string, u64> stopped_before;
};

// FPSCR[RN] as the host's FPCR rounding (engine::enter's: RN nearest, zero, +inf, -inf).
constexpr u64 RMODE_OF_RN[4] = {0, 3, 1, 2};

// --segment: the window as a segment's base (helpers/window_segment.h). Windows drops a user thread's FS base at a context
// switch: an access then is to the guest's address itself, faults, and is made again (on_native_fault).
const void *segment_window = nullptr;
void enter_window(const u8 *window) {
    if (g_window_segment == window_segment::none) return;
    segment_window = window;
    set_window_base(window);
}

// A fault inside native code (a wild access, a dispatch to an address the test has no slot for) is
// that test's failure, not the run's end: back to the call, the host pc noted.
#if defined(_WIN32)
// A fault inside native code: its pc noted, then back to the call through a landing that longjmps (no unwinding
// through native code, which has no unwind data). A touch of a reserved page commits it and goes on.
void *native_jump[5];
volatile LONG in_native = 0;
volatile u64 fault_pc = 0;
enum class fuzz_step { none, go_on, leave };
fuzz_step fuzz_fault(EXCEPTION_POINTERS *e, u64 address);
[[noreturn]] void native_landing() { __builtin_longjmp(native_jump, 1); }
LONG CALLBACK on_native_fault(EXCEPTION_POINTERS *e) {
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    if (in_native && segment_window && code == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->ExceptionInformation[1] < (1ull << 32) + 64) {
        set_window_base(segment_window);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    const fuzz_step step =
        in_native && code == EXCEPTION_ACCESS_VIOLATION ? fuzz_fault(e, e->ExceptionRecord->ExceptionInformation[1]) : fuzz_step::none;
    if (step == fuzz_step::go_on) return EXCEPTION_CONTINUE_EXECUTION;
    if (step == fuzz_step::none && code == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->NumberParameters >= 2 &&
        commit_on_touch(static_cast<uintptr_t>(e->ExceptionRecord->ExceptionInformation[1])))
        return EXCEPTION_CONTINUE_EXECUTION;
    if (!in_native || (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
                       code != EXCEPTION_PRIV_INSTRUCTION && code != EXCEPTION_INT_DIVIDE_BY_ZERO))
        return EXCEPTION_CONTINUE_SEARCH;
    fault_pc = e->ContextRecord->Rip;
    in_native = 0;
    e->ContextRecord->Rip = reinterpret_cast<DWORD64>(&native_landing);
    e->ContextRecord->Rsp = (e->ContextRecord->Rsp & ~DWORD64{15}) - 8;
    return EXCEPTION_CONTINUE_EXECUTION;
}
void catch_native_faults() {
    static const bool done = AddVectoredExceptionHandler(1, &on_native_fault) != nullptr;
    (void)done;
}
#else
sigjmp_buf native_jump;
volatile sig_atomic_t in_native = 0;
volatile u64 fault_pc = 0;
// The fuzzer's traps (as Windows'): a fault it goes on from, or one that leaves through the landing.
enum class fuzz_step { none, go_on, leave };
fuzz_step fuzz_fault(ucontext_t *uc, u64 address);
void on_native_fault(int sig, siginfo_t *info, void *uc) {
    if (!in_native) {
        std::signal(sig, SIG_DFL);
        std::raise(sig);
        return;
    }
    if ((sig == SIGSEGV || sig == SIGBUS) && fuzz_fault(static_cast<ucontext_t *>(uc), reinterpret_cast<u64>(info->si_addr)) == fuzz_step::go_on) return;
#if defined(__APPLE__)
    fault_pc = static_cast<ucontext_t *>(uc)->uc_mcontext->__ss.__pc;
#elif defined(__x86_64__)
    fault_pc = static_cast<u64>(static_cast<ucontext_t *>(uc)->uc_mcontext.gregs[REG_RIP]);
#else
    fault_pc = static_cast<ucontext_t *>(uc)->uc_mcontext.pc;
#endif
    in_native = 0;
    siglongjmp(native_jump, 1);
}
void catch_native_faults() {
    static const bool done = [] {
        struct sigaction sa{};
        sa.sa_sigaction = &on_native_fault;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, nullptr);
        sigaction(SIGBUS, &sa, nullptr);
        sigaction(SIGILL, &sa, nullptr);
        sigaction(SIGFPE, &sa, nullptr);
        return true;
    }();
    (void)done;
}
#endif

// The guest's rounding (FPSCR[RN]) as the host's for the native run, and the host's back after it.
struct host_rounding {
#if defined(__x86_64__)
    unsigned saved = _mm_getcsr();
    explicit host_rounding(u32 rn) {
        // MXCSR RC: 0 nearest, 1 down, 2 up, 3 toward zero; RN 0 nearest, 1 zero, 2 +inf, 3 -inf.
        static constexpr unsigned RC_OF_RN[4] = {0, 3, 2, 1};
        if (rn) _mm_setcsr((saved & ~(3u << 13)) | RC_OF_RN[rn] << 13);
    }
    void restore() const { _mm_setcsr(saved); }
#else
    u64 saved;
    explicit host_rounding(u32 rn) {
        asm volatile("mrs %0, fpcr" : "=r"(saved));
        if (rn) asm volatile("msr fpcr, %0" ::"r"((saved & ~(3ull << 22)) | RMODE_OF_RN[rn] << 22));
    }
    void restore() const { asm volatile("msr fpcr, %0" ::"r"(saved)); }
#endif
};

// A test run natively where the JIT compiles it. Its core and window are left for the comparison.
result run_native(const test_case &t, PPC::core &cpu, u8 *window, tally &n) {
    env &e = shared();
    window_memory memory{window};
    for (size_t i = 0; i < t.code->size(); ++i) window[START_ADDRESS + i] = (*t.code)[i];
    for (const auto &[address, bytes] : t.mem_in)
        for (size_t i = 0; i < bytes.size(); ++i) window[static_cast<u32>(address + i)] = bytes[i];
    const auto slot = [&](u32 pc) { *reinterpret_cast<u64 *>(e.aperture + (static_cast<u64>(pc) << 1)) = reinterpret_cast<u64>(&e.stop.p); };
    for (u32 at = 0; at <= t.code->size(); at += 4) slot(START_ADDRESS + at);
    slot(RETURN_ADDRESS);
    if (std::string error = prepare(cpu, t); !error.empty()) return {outcome::fail, error};
    cpu.mem = {&memory, window_memory::read, window_memory::write, window_memory::fetch};
    e.rs->window = window;
    enter_window(window);
    e.rs->aperture = e.aperture;
    std::vector<std::unique_ptr<PPC::jit::native_block>> blocks;
    const u32 code_end = START_ADDRESS + static_cast<u32>(t.code->size());
    u64 steps = 0, native = 0;
    while (static_cast<u32>(cpu.regs.pc) != RETURN_ADDRESS && !cpu.stopped && steps < STEP_LIMIT) {
        const u32 pc = static_cast<u32>(cpu.regs.pc);
        std::unique_ptr<PPC::jit::native_block> nb;
        if (pc >= START_ADDRESS && pc < code_end) {
            std::vector<u32> words;
            for (u32 at = pc; at + 4 <= code_end && words.size() < 64; at += 4)
                words.push_back(u32{window[at]} << 24 | u32{window[at + 1]} << 16 | u32{window[at + 2]} << 8 | window[at + 3]);
            const std::vector<bool> io(words.size(), false);
            u32 ended = 0;
            write_mode(true);
            nb = PPC::jit::compile(e.L, words, io, pc, pc - START_ADDRESS + 0x100000u, false, &ended, false);
            write_mode(false);
            if (ended) {
                const PPC::op_entry *op = PPC::decode(ended);
                ++n.stopped_before[op ? op->name : "(unknown)"];
            }
        }
        // The engine's contexts: FP or VMX code only where its context allows it.
        if (nb && (((nb->page & PPC::jit::G_FP) && PPC::ci::fp_off(cpu)) || ((nb->page & PPC::jit::G_VEC) && PPC::ci::vec_off(cpu)))) nb.reset();
        if (nb) {
            // The step limit as its budget: a loop that never ends leaves when it is spent.
            constexpr i64 BUDGET = static_cast<i64>(STEP_LIMIT);
            e.rs->budget = BUDGET;
            e.rs->exit = PPC::ci::exit_kind::none;
            const host_rounding rounding(cpu.regs.fpscr & 3);
            catch_native_faults();
#if defined(_WIN32)
            if (__builtin_setjmp(native_jump)) {
#else
            if (sigsetjmp(native_jump, 1)) {
#endif
                rounding.restore();
                char text[160];
                std::snprintf(text, sizeof text, "native code faulted at host pc %#llx (block at %08x, +%#llx)",
                              static_cast<unsigned long long>(fault_pc), pc,
                              static_cast<unsigned long long>(fault_pc - reinterpret_cast<u64>(nb->code)));
                return {outcome::fail, text};
            }
            in_native = 1;
            // Through the entry stub, as engine::enter: the exit stub takes sp and x30 back from it.
            typedef void (*entry_fn)(PPC_CI_ORDER(PPC::ci::cpu_at, const PPC::ci::cell *, PPC::ci::run_state *, u8 *), PPC::ci::handler) PPC_CI_CC;
            reinterpret_cast<entry_fn>(PPC::jit::entry_stub())(PPC_CI_ORDER(&cpu, nullptr, e.rs, e.aperture), reinterpret_cast<PPC::ci::handler>(nb->code));
            in_native = 0;
            rounding.restore();
            const u64 ran = static_cast<u64>(BUDGET - e.rs->budget);
            native += ran, steps += ran, ++n.blocks;
            blocks.push_back(std::move(nb));
            if (ran) continue;
        }
        steps += cpu.run(1);
        ++n.interpreted;
    }
    n.native_instructions += native;
    if (native) ++n.tests_native;
    if (cpu.stopped) {
        const bool unknown = !std::strncmp(cpu.stop_reason, "unknown instruction", 19);
        return {unknown ? outcome::unimplemented : outcome::fail, cpu.stop_reason};
    }
    if (steps >= STEP_LIMIT) return {outcome::fail, "did not return within a million instructions"};
    return check(t, cpu, [&](u32 a) { return window[a]; });
}

// Every register the two runs could differ in, and every byte of memory either touched (the
// interpreter's pages, and the window's resident pages, which must be zero where it has none).
std::string compare(const PPC::core &ref, const test_memory &ref_memory, const PPC::core &got, u8 *window) {
    std::string out;
    char line[200];
    const auto word = [&](const char *name, u64 a, u64 b) {
        if (a == b) return;
        std::snprintf(line, sizeof line, "    %-6s interpreter %016llx native %016llx\n", name, static_cast<unsigned long long>(a),
                      static_cast<unsigned long long>(b));
        out += line;
    };
    char name[16];
    for (u32 r = 0; r < 32; ++r) std::snprintf(name, sizeof name, "r%u", r), word(name, ref.regs.gpr[r], got.regs.gpr[r]);
    for (u32 r = 0; r < 32; ++r) std::snprintf(name, sizeof name, "f%u", r), word(name, ref.regs.fpr[r], got.regs.fpr[r]);
    word("cr", ref.regs.cr_value(), got.regs.cr_value());
    word("xer", ref.regs.xer, got.regs.xer);
    word("lr", ref.regs.lr, got.regs.lr);
    word("ctr", ref.regs.ctr, got.regs.ctr);
    word("msr", ref.regs.msr, got.regs.msr);
    word("fpscr", ref.regs.fpscr, got.regs.fpscr);
    word("vscr", ref.regs.vscr, got.regs.vscr);
    for (u32 v = 0; v < 128; ++v)
        if (std::memcmp(ref.regs.vr[v].w, got.regs.vr[v].w, sizeof ref.regs.vr[v].w)) {
            const PPC::vr128 &a = ref.regs.vr[v], &b = got.regs.vr[v];
            std::snprintf(line, sizeof line, "    v%-5u interpreter [%08X %08X %08X %08X] native [%08X %08X %08X %08X]\n", v, a.w[0], a.w[1],
                          a.w[2], a.w[3], b.w[0], b.w[1], b.w[2], b.w[3]);
            out += line;
        }
    u32 bytes_wrong = 0;
    for (const auto &[page, data] : ref_memory.pages)
        for (u32 i = 0; i < 4096; ++i) {
            const u32 a = page << 12 | i;
            if ((*data)[i] != window[a] && bytes_wrong++ < 16) {
                std::snprintf(line, sizeof line, "    mem %08x interpreter %02x native %02x\n", a, (*data)[i], window[a]);
                out += line;
            }
        }
    // The window's other resident pages: written only by native code, so zero if it matches.
#if defined(_WIN32)
    for (u64 at = 0; at < WINDOW_BYTES;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(window + at, &info, sizeof info)) break;
        const u64 from = static_cast<u64>(static_cast<u8 *>(info.BaseAddress) - window), to = from + info.RegionSize;
        if (info.State == MEM_COMMIT)
            for (u64 a = from; a < to && a < WINDOW_BYTES; a += 4096) {
                if (ref_memory.pages.count(static_cast<u32>(a >> 12))) continue;
                for (u32 i = 0; i < 4096; ++i)
                    if (window[a + i] && bytes_wrong++ < 16) {
                        std::snprintf(line, sizeof line, "    mem %08llx interpreter 00 native %02x\n", static_cast<unsigned long long>(a + i), window[a + i]);
                        out += line;
                    }
            }
        at = to;
    }
#else
    const u64 host_page = static_cast<u64>(getpagesize());
#if defined(__APPLE__)
    std::vector<char> resident(WINDOW_BYTES / host_page);
    const int got_resident = mincore(reinterpret_cast<char *>(window), WINDOW_BYTES, resident.data());
#else
    std::vector<unsigned char> resident(WINDOW_BYTES / host_page);
    const int got_resident = mincore(window, WINDOW_BYTES, resident.data());
#endif
    if (got_resident == 0)
        for (u64 hp = 0; hp < WINDOW_BYTES / host_page; ++hp) {
            if (!(resident[hp] & 1)) continue;
            for (u64 a = hp * host_page; a < (hp + 1) * host_page; a += 4096) {
                if (ref_memory.pages.count(static_cast<u32>(a >> 12))) continue;
                for (u32 i = 0; i < 4096; ++i)
                    if (window[a + i] && bytes_wrong++ < 16) {
                        std::snprintf(line, sizeof line, "    mem %08llx interpreter 00 native %02x\n", static_cast<unsigned long long>(a + i), window[a + i]);
                        out += line;
                    }
            }
        }
#endif
    if (bytes_wrong > 16) {
        std::snprintf(line, sizeof line, "    ... %u bytes differ\n", bytes_wrong);
        out += line;
    }
    return out;
}

// --jit's run of one test: the interpreter's (the reference), then native, then the two compared.
result run_jit_test(const test_case &t, tally &n) {
    if (!t.skip.empty()) return {outcome::skipped, t.skip};
    env &e = shared();
    if (!e.ready) return {outcome::fail, "the JIT could not be set up in this process"};
    test_memory ref_memory;
    PPC::core ref;
    const result want = run_interpreted(t, ref, ref_memory);
    if (want.kind == outcome::unimplemented) return want;
    u8 *window = static_cast<u8 *>(map_zeroed(WINDOW_BYTES));
    if (!window) return {outcome::fail, "no 4 GB window"};
    PPC::core got;
    const result native = run_native(t, got, window, n);
    std::string diff = compare(ref, ref_memory, got, window);
    munmap(window, WINDOW_BYTES);
    ++n.compared;
    if (!diff.empty()) ++n.differ;
    if (native.kind == outcome::pass && diff.empty()) return native;
    std::string detail = native.kind == outcome::pass ? "" : "  natively: " + native.detail + "\n";
    if (want.kind != outcome::pass) detail += "  (the interpreter fails it too: " + want.detail.substr(0, want.detail.find('\n')) + ")\n";
    if (!diff.empty()) detail += "  native against the interpreter:\n" + diff + disassembly(t);
    return {outcome::fail, detail};
}

// ---- --fuzz ----
// Random programs through the x86-64 tier (compile_trace_x64), on AArch64 through the direct one, against the interpreter: a trace of one to five segments
// (branches followed taken and not, calls and their returns, side exits, a loop back to its start), in either mode and
// layout, its registers and memory random. Where a page of its data is trapped, the native run faults at its first access
// there: the state the fault's site gives goes on in the interpreter (as engine's native faults do). A program that
// differs is made smaller, its instructions one by one taken out while it still differs, and printed.
// (AArch64: without the x86-64 tier's counted blocks, first code, unit guards and asking a thread to leave.)
struct fuzzer {
#if defined(__x86_64__)
    static constexpr bool X64 = true, TRAPS = true;
#elif defined(__APPLE__)
    static constexpr bool X64 = false, TRAPS = true;
#else
    static constexpr bool X64 = false, TRAPS = false; // (Linux's fault context: its SIMD registers not read here)
#endif
    static u64 host_page() {
#if defined(_WIN32)
        return 4096;
#else
        static const u64 bytes = static_cast<u64>(getpagesize());
        return bytes;
#endif
    }
    struct rng {
        u64 s;
        u64 next() {
            u64 z = (s += 0x9e3779b97f4a7c15ull);
            z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
            z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
            return z ^ (z >> 31);
        }
        u32 below(u32 n) { return static_cast<u32>(next() % n); }
        bool chance(u32 percent) { return below(100) < percent; }
    };
    struct program {
        PPC::jit::trace t;
        std::vector<u32> ends;
        bool sf{}, free{};
        u64 state{}; // the registers' and memory's seed
        int trap{-1}; // the pointer whose page faults
        int rounds{-1}; // free running: the loop's rounds before the thread is asked to leave it
        i64 budget{1'000'000};
        bool counted{}; // free running, its blocks counted (jit::block_count)
        bool page_gone{}; // a page the program goes on into is not the one it was compiled from
        u32 unit_off{}; // the unit whose guard's page faults (jit::G_FP, G_VEC; 0 neither)
        u64 lr{};
        std::vector<u32> calls; // where its calls go: functions that return at once
        bool real{}; // a game's region: it ends where the interpreter first leaves it
    };
    // At a function it calls: back from it.
    static bool returned(const program &p, PPC::core &cpu) {
        if (cpu.stopped || std::find(p.calls.begin(), p.calls.end(), static_cast<u32>(cpu.regs.pc)) == p.calls.end()) return false;
        cpu.regs.pc = cpu.regs.lr & ~3ull;
        return true;
    }
    static constexpr u32 NOP = 0x60000000u, POINTERS = 28, INDICES = 26, EXITS = START_ADDRESS + 0x7000;
    static constexpr u32 DATA[4] = {0x00110000u, 0x00230000u, 0x90350000u, 0xa0470000u};

    std::vector<const PPC::op_entry *> pool;
    bool first{}; // --first: blocks alone, as a first run compiles them (jit::trace::first)
    bool regions{}; // --regions: whole functions' blocks (jit::trace::flow)
    static inline i32 runs = 0x7fffffff;
    bool nans{}; // the programs with a NaN in them reported too (its bits may differ rightly)
    std::string only; // names wanted, by prefix (comma separated)
    u64 programs{}, instructions{}, differ{}, by_nan{}, faults{}, declined{}, given_up{};

    static bool memory_op(std::string_view n) { return n[0] == 'l' || n.starts_with("st") || n == "dcbz"; }
    void make_pool() {
        std::map<std::string, const PPC::op_entry *> found;
        rng r{1};
        for (u32 primary = 0; primary < 64; ++primary)
            for (u32 low = 0; low < 2048; ++low)
                for (u32 k = 0; k < 6; ++k)
                    if (const PPC::op_entry *e = PPC::decode(primary << 26 | (static_cast<u32>(r.next()) & 0x03fff800u) | low); e && e->name) found[e->name] = e;
        static constexpr const char *without[] = {"b",    "bc",   "bclr",  "bcctr", "sc",      "rfid",   "hrfid",  "rfi",  "tw",       "twi", "td", "tdi",
                                                  "mfmsr", "mtmsr", "mtmsrd", "mftb",  "hostcall", "isync",  "mtspr",  "mfspr"};
        for (const auto &[name, e] : found) {
            if (std::any_of(std::begin(without), std::end(without), [&](const char *w) { return name == w; })) continue;
            if (!only.empty()) {
                bool wanted = false;
                std::istringstream names(only);
                for (std::string one; std::getline(names, one, ',');) wanted = wanted || name.starts_with(one);
                if (!wanted) continue;
            }
            pool.push_back(e);
        }
        roundings = std::ranges::any_of(pool, [](const PPC::op_entry *e) { return std::string_view(e->name) == "mtfsf"; });
        std::printf("fuzz: %zu instructions in the pool\n", pool.size());
    }
    static std::unique_ptr<PPC::jit::native_block> compile(const program &p) {
        u32 ended = 0;
#if defined(__x86_64__)
        return PPC::jit::compile_trace_x64(shared().L, p.t, p.sf, &ended, p.free);
#else
        write_mode(true);
        auto nb = PPC::jit::compile_trace(shared().L, p.t, p.sf, &ended, p.free);
        write_mode(false);
        return nb;
#endif
    }
    bool wide_reservations{};
    bool roundings{};
    u32 instruction(rng &r, bool sf) {
        for (;;) {
            if (r.chance(4)) { // mfspr or mtxer
                const u32 spr = r.below(3) ? 8 + r.below(2) : 1, rd = r.below(24);
                if (spr == 1 && r.chance(50)) return 31u << 26 | rd << 21 | (spr & 31) << 16 | 467 << 1;
                return 31u << 26 | rd << 21 | (spr & 31) << 16 | 339 << 1;
            }
            // The rounding changed as compiled code does it (mtfsf 7, from a register that holds the mode, below).
            if (r.chance(4) && roundings) return 63u << 26 | 1u << 17 | (28 + r.below(4)) << 11 | 711u << 1;
            const PPC::op_entry *e = pool[r.below(static_cast<u32>(pool.size()))];
            const std::string_view name = e->name;
            // (A reservation of one width taken up by a store of the other is nothing a program may do.)
            if (name == (wide_reservations ? "lwarx" : "ldarx") || name.starts_with(wide_reservations ? "stwcx" : "stdcx")) continue;
            u32 op = static_cast<u32>(r.next());
            const auto field = [&](u32 shift, u32 v) { op = (op & ~(31u << shift)) | v << shift; };
            // Registers from a few, so that they meet.
            const u32 span = r.chance(50) ? 6 : 24;
            if (memory_op(name)) {
                field(21, name[0] == 'l' && name[1] != 'v' && !name.starts_with("lf") ? r.below(span) : r.below(24));
                const bool update = name.back() == 'u' || name.ends_with("ux");
                const bool indexed = (e->mask & 0x7feu) == 0x7feu || (e->match >> 26) == 31 || (e->match >> 26) == 4;
                const bool no_base = !update && r.chance(15); // (rA 0: the index, or the displacement, by itself)
                field(16, no_base ? 0 : POINTERS + r.below(4));
                if (indexed) field(11, no_base ? POINTERS + r.below(4) : INDICES + r.below(2));
                else op = (op & ~0xffffu) | (static_cast<u32>(static_cast<i32>(r.below(512)) - (no_base ? 0 : 256)) & 0xffff);
            } else if (name[0] == 'v') {
                if (r.chance(70)) field(21, r.below(6)), field(16, r.below(6)), field(11, r.below(6)), field(6, r.below(6));
            } else {
                const bool any = name.starts_with("cmp") || name.starts_with("fcmp") || name.starts_with("cr") || name.starts_with("mcrf");
                if (!any) {
                    field(21, r.below(span)), field(16, r.below(name[0] == 'f' ? 24 : span));
                    if (r.chance(60)) field(11, r.below(span));
                } else if (r.chance(70) && !name.starts_with("cr")) field(16, r.below(span)), field(11, r.below(span));
            }
            if (name.starts_with("vupk") && name.ends_with("sb128")) op = (op & ~0x001f0420u) | (r.chance(50) ? 0x420u : 0u); // (vA 0 or 0x60)
            op = (op & ~e->mask) | e->match;
            const PPC::op_entry *d = PPC::decode(op);
            if (!d || d != e) continue;
            // One the tier has, by itself.
            program one;
            one.sf = sf;
            one.t.segments.push_back({START_ADDRESS, 0x100000u, {op}, {false}, {}});
            if (!compile(one)) continue;
            return op;
        }
    }
    static u32 bc(u32 bo, u32 bi, u32 from, u32 to) { return 16u << 26 | bo << 21 | bi << 16 | ((to - from) & 0xfffcu); }
    // A function's saves or restores: std or ld of one register after another.
    static void saves(rng &r, std::vector<u32> &to) {
        const u32 count = 3 + r.below(9), first = r.below(26 - count), base = POINTERS + r.below(4), what = r.chance(50) ? 62u : 58u;
        const u32 at = (r.below(64) * 8 + (r.chance(20) ? 4 : 0)) & 0xffff;
        for (u32 k = 0; k < count; ++k) to.push_back(what << 26 | (first + k) << 21 | base << 16 | ((at + 8 * k) & 0xfffc));
    }
    // LR or CTR into a register, others between that leave it alone, and back, as a function keeps its return; or CTR set to a small
    // count, as before a loop.
    void moves(rng &r, bool sf, std::vector<u32> &to) {
        const u32 spr = 8 + r.below(2), kept = r.below(24);
        const auto move = [&](u32 number) { return 31u << 26 | kept << 21 | spr << 16 | number << 1; };
        if (spr == 9 && r.chance(50)) {
            to.push_back(14u << 26 | kept << 21 | (1 + r.below(6))); // li
            to.push_back(move(467));
            return;
        }
        to.push_back(move(339));
        for (u32 n = r.below(4); n;) {
            const u32 op = instruction(r, sf);
            const bool to_spr = op >> 26 == 31 && (op >> 1 & 0x3ff) == 467;
            if ((op >> 21 & 31) == kept || (op >> 16 & 31) == kept || to_spr) continue;
            to.push_back(op), --n;
        }
        to.push_back(move(467));
    }
    // A small function as a region folds it in: one to four blocks, on or forward, each way out a return; LR left alone.
    struct callee {
        std::vector<PPC::jit::trace_segment> blocks;
        std::vector<PPC::jit::block_flow> flow; // `taken` RETURNS: to where it was called from
    };
    static constexpr i32 RETURNS = 1000;
    static inline u64 folds{};
    callee make_callee(rng &r, bool sf, u32 ea) {
        const u32 count = 1 + r.below(4);
        callee f;
        std::vector<std::vector<u32>> bodies(count);
        std::vector<u32> at(count + 1, ea);
        for (u32 k = 0; k < count; ++k) {
            for (u32 n = r.below(5); n; --n) bodies[k].push_back(instruction(r, sf));
            if (r.chance(15)) saves(r, bodies[k]);
            at[k + 1] = at[k] + 4 * (static_cast<u32>(bodies[k].size()) + 1);
        }
        for (u32 k = 0; k < count; ++k) {
            const u32 here = at[k + 1] - 4, bi = r.chance(70) ? r.below(4) : r.below(32);
            static constexpr u32 forms[] = {12, 4, 16, 18, 8, 0};
            PPC::jit::block_flow w;
            u32 word;
            const u32 kind = k + 1 == count ? 0 : r.below(4);
            if (kind == 0) word = 0x4e800020u, w.taken = RETURNS;
            else if (kind == 1) word = 0x4c000020u | forms[r.below(6)] << 21 | bi << 16, w.taken = RETURNS, w.next = static_cast<i32>(k) + 1;
            else if (kind == 2) word = instruction(r, sf), w.next = static_cast<i32>(k) + 1;
            else {
                const u32 to = k + 1 + r.below(count - k - 1);
                word = bc(forms[r.below(6)], bi, here, at[to]), w.taken = static_cast<i32>(to), w.next = static_cast<i32>(k) + 1;
            }
            bodies[k].push_back(word);
            PPC::jit::trace_segment g;
            g.ea = at[k], g.physical = at[k] - START_ADDRESS + 0x100000u, g.io.assign(bodies[k].size(), false), g.words = std::move(bodies[k]);
            f.blocks.push_back(std::move(g)), f.flow.push_back(w);
        }
        return f;
    }
    // --regions: a region (jit::trace::flow), its blocks one after another in memory, branches between them any way, laid out in
    // another order now and then. Its loops end by CTR or by a condition, or the program is given up.
    program make_region(u64 seed) {
        rng r{seed};
        program p;
        p.free = r.chance(75), p.sf = r.chance(25);
        wide_reservations = r.chance(50);
        p.state = r.next();
        p.trap = r.chance(30) ? static_cast<int>(r.below(4)) : -1;
        p.rounds = p.free && r.chance(35) ? static_cast<int>(r.below(6)) : -1;
        p.counted = p.free && r.chance(50);
        if (p.counted && r.chance(25)) p.unit_off = 1 + r.below(2);
        if (!p.free && r.chance(50)) p.budget = r.below(200); // (spent on the way: out at a block's start)
        p.lr = EXITS + 0x800;
        p.ends.push_back(EXITS + 0x800);
        p.t.mappings_followed = r.chance(50);
        const u32 count = 2 + r.below(r.chance(30) ? 14 : 6), longest = r.chance(60) ? 5 : 16;
        std::vector<PPC::jit::trace_segment> blocks(count);
        std::vector<PPC::jit::block_flow> flow(count);
        std::vector<std::vector<u32>> bodies(count);
        std::vector<u32> at(count + 1);
        at[0] = START_ADDRESS;
        for (u32 k = 0; k < count; ++k) {
            for (u32 n = r.below(longest) + (k ? 0 : 1); n; --n) {
                bodies[k].push_back(instruction(r, p.sf));
                if (r.chance(6)) saves(r, bodies[k]);
                if (r.chance(8)) moves(r, p.sf, bodies[k]);
            }
            at[k + 1] = at[k] + 4 * (static_cast<u32>(bodies[k].size()) + 1);
        }
        u32 exits = 0;
        const auto exit_at = [&] { return p.ends.emplace_back(EXITS + 16 * exits++); };
        std::vector<callee> callees;
        std::vector<PPC::jit::trace_segment> folded; // copies of them, one for each call
        std::vector<PPC::jit::block_flow> folded_flow;
        for (u32 k = 0; k < count; ++k) {
            const u32 here = at[k + 1] - 4;
            const bool last = k + 1 == count;
            const bool entered = flow[k].entry;
            block_flow_to(r, k, count, flow[k]);
            flow[k].entry = entered;
            const auto to = [&](i32 block) { return block >= 0 ? at[static_cast<size_t>(block)] : exit_at(); };
            u32 word;
            const u32 bi = r.chance(70) ? r.below(4) : r.below(32);
            const u32 kind = last ? 7 + r.below(3) : r.below(12);
            static constexpr u32 forms[] = {12, 4, 12, 4, 16, 16, 18, 8, 0, 10, 2};
            if (kind < 5) { // either way
                const bool back = flow[k].taken >= 0 && flow[k].taken <= static_cast<i32>(k);
                word = bc(back && r.chance(60) ? 16 : forms[r.below(11)], bi, here, to(flow[k].taken));
                flow[k].next = static_cast<i32>(k) + 1;
            } else if (kind == 5) { // on by itself: a place others come to
                word = instruction(r, p.sf);
                flow[k].taken = -1, flow[k].next = static_cast<i32>(k) + 1;
            } else if (kind == 6) { // a conditional return
                word = 0x4c000020u | forms[r.below(4)] << 21 | bi << 16;
                flow[k].taken = -1, flow[k].next = static_cast<i32>(k) + 1;
            } else if (kind == 7) { // b, forward (one back might never end)
                if (flow[k].taken >= 0 && flow[k].taken <= static_cast<i32>(k)) flow[k].taken = -1;
                word = 18u << 26 | ((to(flow[k].taken) - here) & 0x03fffffcu);
                flow[k].next = -1;
            } else if (kind == 8) {
                word = 0x4e800020u;
                flow[k].taken = flow[k].next = -1;
            } else if (kind >= 10 && at[count] < START_ADDRESS + 0xc00 && r.chance(60)) { // a call of a small function folded into the region, on from its returns
                if (callees.empty() || (callees.size() < 3 && r.chance(60))) callees.push_back(make_callee(r, p.sf, START_ADDRESS + (p.t.mappings_followed ? 0x6000 : 0xc00) + 0x140 * static_cast<u32>(callees.size())));
                const callee &f = callees[r.below(static_cast<u32>(callees.size()))];
                word = 18u << 26 | ((static_cast<u32>(f.blocks[0].ea) - here) & 0x03fffffcu) | 1;
                flow[k].taken = static_cast<i32>(count + folded.size()), flow[k].next = -1;
                for (size_t x = 0; x < f.blocks.size(); ++x) {
                    PPC::jit::block_flow g = f.flow[x];
                    const i32 base = static_cast<i32>(count + folded.size());
                    g.next = g.next < 0 ? -1 : base + g.next, g.taken = g.taken < 0 ? -1 : g.taken == RETURNS ? static_cast<i32>(k) + 1 : base + g.taken;
                    folded_flow.push_back(g);
                }
                folded.insert(folded.end(), f.blocks.begin(), f.blocks.end());
                ++folds;
            } else if (kind >= 10) { // a call, on where it returns by a way in
                word = 18u << 26 | ((p.calls.emplace_back(EXITS + 0x900 + 16 * static_cast<u32>(p.calls.size())) - here) & 0x03fffffcu) | 1;
                flow[k].taken = -1, flow[k].next = static_cast<i32>(k) + 1;
                flow[k + 1].entry = true;
            } else { // either way, both out
                word = bc(forms[r.below(4)], bi, here, exit_at());
                p.ends.push_back(here + 4);
                flow[k].taken = flow[k].next = -1;
                if (!last) p.ends.pop_back(), flow[k].next = static_cast<i32>(k) + 1;
            }
            bodies[k].push_back(word);
            blocks[k].ea = at[k], blocks[k].physical = at[k] - START_ADDRESS + 0x100000u;
            blocks[k].words = std::move(bodies[k]);
            blocks[k].io.assign(blocks[k].words.size(), false);
        }
        blocks.insert(blocks.end(), folded.begin(), folded.end()), flow.insert(flow.end(), folded_flow.begin(), folded_flow.end());
        const u32 all = static_cast<u32>(blocks.size());
        // The order they are laid out in: as they are, or the start and then any.
        std::vector<u32> order(all), place(all);
        for (u32 k = 0; k < all; ++k) order[k] = k;
        if (r.chance(50))
            for (u32 k = all - 1; k > 1; --k) std::swap(order[k], order[1 + r.below(k)]);
        for (u32 k = 0; k < all; ++k) place[order[k]] = k;
        for (u32 k = 0; k < all; ++k) {
            PPC::jit::block_flow f = flow[order[k]];
            for (i32 *to : {&f.taken, &f.next})
                if (*to >= 0) *to = static_cast<i32>(place[static_cast<size_t>(*to)]);
            f.depth = static_cast<u8>(r.below(3)), f.entry |= !k;
            p.t.segments.push_back(std::move(blocks[order[k]]));
            p.t.flow.push_back(f);
        }
        for (u32 k = 0; k < all; ++k)
            for (const i32 to : {p.t.flow[k].taken, p.t.flow[k].next})
                if (to >= 0 && to <= static_cast<i32>(k)) p.t.flow[static_cast<size_t>(to)].head = true;
        if (p.t.mappings_followed)
            for (u32 a : p.ends) p.t.far_exits.push_back({a, a});
        if (p.t.mappings_followed)
            for (u32 a : p.calls) p.t.far_exits.push_back({a, a});
        return p;
    }
    static void block_flow_to(rng &r, u32 k, u32 count, PPC::jit::block_flow &f) {
        f.taken = r.chance(80) ? static_cast<i32>(r.chance(35) ? r.below(k + 1) : k + 1 < count ? k + 1 + r.below(count - k - 1) : r.below(count)) : -1;
        f.next = -1;
    }
    // --regions-from FILE: the regions a game made (XBOX360_JIT_REGIONS_KEEP), one after another, on registers that are mostly pointers
    // and small numbers.
    std::vector<PPC::jit::trace> kept;
    bool read_kept(const char *path) {
        std::FILE *f = std::fopen(path, "rb");
        if (!f) return false;
        const auto take = [&](auto &v) { return std::fread(&v, sizeof v, 1, f) == 1; };
        std::unordered_set<u64> seen;
        for (u32 count = 0; take(count);) {
            PPC::jit::trace t;
            bool ok = true, plain = true;
            u64 hash = count;
            for (u32 i = 0; ok && i < count; ++i) {
                PPC::jit::trace_segment g;
                PPC::jit::block_flow b;
                u32 words = 0, bits = 0;
                ok = take(g.ea) && take(g.physical) && take(words);
                g.words.resize(ok ? words : 0), g.io.assign(g.words.size(), false);
                ok = ok && std::fread(g.words.data(), 4, words, f) == words && take(b.taken) && take(b.next) && take(bits) && take(b.live);
                b.depth = static_cast<u8>(bits), b.head = bits >> 8 & 1, b.entry = bits >> 16 & 1;
                for (const u32 w : g.words) {
                    hash = (hash ^ w) * 0x100000001b3ull;
                    // (The time base and the decrementer go by themselves; the MSR's changes are the machine's.)
                    const PPC::op_entry *e = PPC::decode(w);
                    const std::string_view name = e && e->name ? e->name : "";
                    const u32 spr = (w >> 16 & 31) | (w >> 6 & 0x3e0);
                    plain = plain && !name.empty() && name != "mftb" && name != "mfmsr" && !name.starts_with("mtmsr") && ((name != "mfspr" && name != "mtspr") || spr == 1 || spr == 8 || spr == 9);
                }
                t.segments.push_back(std::move(g)), t.flow.push_back(b);
            }
            if (!ok) break;
            if (plain && seen.insert(hash).second) kept.push_back(std::move(t));
        }
        std::fclose(f);
        std::printf("fuzz: %zu different regions of %s\n", kept.size(), path);
        return !kept.empty();
    }
    program make_kept(u64 seed) {
        rng r{seed};
        program p;
        p.t = kept[seed % kept.size()];
        p.real = true, p.free = r.chance(60);
        p.state = r.next();
        p.trap = r.chance(20) ? static_cast<int>(r.below(4)) : -1;
        p.rounds = p.free && r.chance(35) ? static_cast<int>(r.below(12)) : -1;
        p.counted = p.free && r.chance(25);
        if (!p.free && r.chance(60)) p.budget = r.below(400); // (spent on the way: out at a block's start)
        p.lr = EXITS + 0x800;
        p.t.mappings_followed = true;
        const auto inside = [&](u32 a) { return std::ranges::any_of(p.t.segments, [&](const auto &g) { return a - static_cast<u32>(g.ea) < 4 * g.words.size(); }); };
        for (size_t i = 0; i < p.t.segments.size(); ++i) {
            const auto &g = p.t.segments[i];
            const u32 last = static_cast<u32>(g.ea + 4 * (g.words.size() - 1)), w = g.words.back(), primary = w >> 26;
            const u32 by = primary == 18 ? static_cast<u32>(static_cast<i32>((w & 0x03fffffc) << 6) >> 6) : static_cast<u32>(static_cast<i32>(static_cast<i16>(w & 0xfffc)));
            if (primary != 18 && primary != 16) continue;
            const u32 to = (w & 2 ? 0 : last) + by;
            if (w & 1 && p.t.flow[i].next >= 0 && !inside(to)) p.calls.push_back(to);
            for (const u32 a : {to, last + 4})
                if (a >> 12 != p.t.segments[0].ea >> 12) p.t.far_exits.push_back({a, a & 0x1fffffffu});
        }
        return p;
    }
    program make(u64 seed) {
        if (!kept.empty()) return make_kept(seed);
        if (regions) return make_region(seed);
        rng r{seed};
        program p;
        p.sf = r.chance(30), p.free = r.chance(60);
        wide_reservations = r.chance(50);
        p.state = r.next();
        p.trap = r.chance(35) ? static_cast<int>(r.below(4)) : -1;
        p.rounds = p.free && r.chance(50) ? static_cast<int>(r.below(4)) : -1;
        if (!p.free && r.chance(50)) p.budget = 1 + r.below(120);
        p.counted = p.free && r.chance(50);
        p.lr = EXITS + 0x800;
        p.ends.push_back(EXITS + 0x800);
        p.t.mappings_followed = r.chance(50); // (nothing checks its pages then: they stay)
        p.page_gone = !p.t.mappings_followed && r.chance(24);
        if ((!p.free || p.counted) && r.chance(35)) p.unit_off = 1 + r.below(2);
        if (!X64) p.rounds = -1, p.counted = false, p.unit_off = 0;
        if (!TRAPS) p.trap = -1;
        if (first) p.free = true, p.rounds = -1, p.counted = false, p.budget = 1'000'000, p.unit_off = 0;
        const u32 segments = first ? 1 : 1 + r.below(5), longest = r.chance(50) ? 6 : 30;
        u32 ea = START_ADDRESS, exits = 0, placed = 1, return_to = 0;
        bool called = false;
        const auto exit_at = [&] { return p.ends.emplace_back(EXITS + 16 * exits++); };
        const auto place = [&] { return START_ADDRESS + (r.chance(20) ? 0x2000u : 0u) + 0x400u * placed++; };
        for (u32 k = 0; k < segments; ++k) {
            PPC::jit::trace_segment seg;
            seg.ea = ea, seg.physical = ea - START_ADDRESS + 0x100000u;
            for (u32 count = 1 + r.below(longest); count; --count) {
                seg.words.push_back(instruction(r, p.sf));
                if (r.chance(4)) saves(r, seg.words);
                if (r.chance(5)) moves(r, p.sf, seg.words);
            }
            const u32 at = ea + 4 * static_cast<u32>(seg.words.size());
            const auto condition = [&](bool plain) { // BO
                static constexpr u32 forms[] = {12, 4, 12, 4, 16, 18, 8, 0, 10, 2};
                return forms[r.below(plain ? 4 : 10)];
            };
            const u32 bi = r.chance(70) ? r.below(4) : r.below(32);
            if (k + 1 < segments) {
                const u32 kind = return_to ? 6 : r.below(6);
                if (kind == 6) { // the called segment's return
                    seg.words.push_back(0x4e800020u);
                    ea = return_to, return_to = 0;
                } else if (kind == 5 && k + 2 < segments) {
                    ea = place();
                    seg.words.push_back(18u << 26 | ((ea - at) & 0x03fffffcu) | 1);
                    return_to = at + 4, called = true;
                } else if (kind == 0) {
                    ea = place();
                    seg.words.push_back(18u << 26 | ((ea - at) & 0x03fffffcu));
                } else if (kind <= 2) {
                    ea = place();
                    p.ends.push_back(at + 4);
                    seg.words.push_back(bc(condition(false), bi, at, ea));
                } else {
                    seg.words.push_back(bc(condition(false), bi, at, exit_at()));
                    ea = at + 4;
                }
            } else if (!first && r.chance(55)) {
                static constexpr u32 loops[] = {16, 16, 8, 0};
                seg.words.push_back(bc(loops[r.below(4)], bi, at, START_ADDRESS));
                p.t.loops = true;
                p.ends.push_back(at + 4);
            } else {
                switch (r.below(4)) {
                    case 0: p.ends.push_back(at); break;
                    case 1: seg.words.push_back(18u << 26 | ((exit_at() - at) & 0x03fffffcu)); break;
                    case 2:
                        seg.words.push_back(bc(condition(false), bi, at, exit_at()));
                        p.ends.push_back(at + 4);
                        break;
                    default:
                        if (called) p.ends.push_back(at);
                        else {
                            seg.words.push_back(0x4e800020u);
                            // Expected back at a place: the right one, or another.
                            if (!first && r.chance(60)) p.t.return_to = r.chance(60) ? p.lr : exit_at();
                        }
                }
            }
            seg.io.assign(seg.words.size(), false);
            p.t.segments.push_back(std::move(seg));
        }
        if (first) p.t.first = &runs, p.t.first_exit = 0x55;
        // Its exits as ones the engine follows, to be linked (link_exits).
        if (p.t.mappings_followed)
            for (u32 a : p.ends) p.t.far_exits.push_back({a, a});
        return p;
    }

    static u64 integer(rng &r) {
        static constexpr u64 edges[] = {0,          1,          2,           ~0ull,       0x80000000ull, 0x7fffffffull, 0xffffffffull, 0xffffffff80000000ull,
                                        1ull << 63, 31,         32,          63,          64,            0xffull,       0x8000ull,     0xffffffffffff8000ull};
        switch (r.below(6)) {
            case 0: case 1: return edges[r.below(std::size(edges))];
            case 2: return r.below(256);
            case 3: return static_cast<u32>(r.next());
            case 4: return static_cast<u64>(static_cast<i64>(static_cast<i32>(r.next())));
            default: return r.next();
        }
    }
    static float single(rng &r) {
        switch (r.below(16)) {
            case 0: return 0.0f;
            case 1: return -0.0f;
            case 2: return std::bit_cast<float>(r.below(0x7fffff) | (r.below(2) << 31)); // a denormal
            case 3: return r.chance(30) ? std::bit_cast<float>(0x7f800000u | r.below(2) << 31) : 1.0f;
            case 4: case 5: return static_cast<float>(static_cast<i32>(r.below(200)) - 100);
            case 6: return std::bit_cast<float>(static_cast<u32>(r.next()) & 0xff7fffffu);
            default: return std::bit_cast<float>(static_cast<u32>(r.next()) & 0x807fffffu | (110 + r.below(36)) << 23);
        }
    }
    static double number(rng &r) {
        if (r.chance(50)) return single(r);
        if (r.chance(5)) return std::bit_cast<double>(r.next() & 0xffefffffffffffffull);
        return std::bit_cast<double>((r.next() & 0x800fffffffffffffull) | static_cast<u64>(1000 + r.below(48)) << 52);
    }
    void registers(const program &p, PPC::core &cpu) {
        rng r{p.state};
        for (u32 k = 0; k < 32; ++k) cpu.regs.gpr[k] = integer(r);
        for (u32 k = 0; k < 4; ++k) {
            u64 v = DATA[k] + (r.chance(60) ? 16 * r.below(64) : r.below(1024));
            if (!p.sf && k == 1) v |= r.next() << 32;
            if (!p.sf && k == 2) v = static_cast<u64>(static_cast<i64>(static_cast<i32>(v)));
            cpu.regs.gpr[POINTERS + k] = v;
        }
        for (u32 k = 0; k < 2; ++k) cpu.regs.gpr[INDICES + k] = r.chance(50) ? 16 * r.below(16) : r.below(256);
        for (u32 k = 0; k < POINTERS && p.real; ++k)
            if (k == 1 || r.chance(50)) cpu.regs.gpr[k] = DATA[r.below(4)] + 16 * r.below(64);
            else if (r.chance(60)) cpu.regs.gpr[k] = r.below(r.chance(50) ? 4 : 64);
        for (u32 k = 0; k < 32; ++k) cpu.regs.fpr[k] = std::bit_cast<u64>(number(r));
        // (No arithmetic writes these: FPSCR's last field, a rounding mode, now and then with NI.)
        for (u32 k = 28; k < 32; ++k) cpu.regs.fpr[k] = r.below(4) | (r.chance(10) ? 4 : 0);
        for (u32 k = 0; k < 128; ++k)
            for (u32 &w : cpu.regs.vr[k].w)
                switch (r.below(4)) {
                    case 0: w = static_cast<u32>(integer(r)); break;
                    case 1: w = static_cast<u32>(r.next()) & 0x1f1f1f1fu; break;
                    default: w = std::bit_cast<u32>(single(r));
                }
        for (u32 k = 0; k < 8; ++k) cpu.regs.crf[k] = static_cast<u8>(r.below(16));
        cpu.regs.xer = static_cast<u32>(r.below(8)) << 29;
        cpu.regs.lr = p.lr;
        cpu.regs.ctr = 1 + r.below(8);
        cpu.regs.vscr = 1u << 16;
        cpu.regs.fpscr = 0;
        cpu.regs.msr |= PPC::MSR_FP | PPC::MSR_VEC;
        if (p.sf) cpu.regs.msr |= 1ull << 63;
        cpu.regs.pc = p.real ? p.t.segments[0].ea : START_ADDRESS;
    }
    // A games' region's memory: pointers to the data, small numbers, floats, some zeros, wherever it looks.
    static void backdrop(u8 *to, u32 page) {
        rng r{(static_cast<u64>(page) << 20) + 0x1234567};
        for (u32 i = 0; i < 4096; i += 4) {
            const u32 kind = r.below(100);
            const u32 w = kind < 45 ? DATA[r.below(4)] + 4 * r.below(256) : kind < 70 ? r.below(64) : kind < 78 ? 0 : kind < 92 ? std::bit_cast<u32>(single(r)) : static_cast<u32>(r.next());
            for (u32 k = 0; k < 4; ++k) to[i + k] = static_cast<u8>(w >> (24 - 8 * k));
        }
    }
    template<class Put> void fill(const program &p, Put &&put) {
        rng r{p.state ^ 0x5a5a5a5aull};
        for (u32 base : DATA)
            if (!p.real)
            for (u32 a = base - 512; a < base + 2048; a += 4) {
                const u32 w = r.chance(50) ? std::bit_cast<u32>(single(r)) : static_cast<u32>(integer(r));
                for (u32 i = 0; i < 4; ++i) put(a + i, static_cast<u8>(w >> (24 - 8 * i)));
            }
        for (const auto &seg : p.t.segments)
            for (size_t k = 0; k < seg.words.size(); ++k)
                for (u32 i = 0; i < 4; ++i) put(static_cast<u32>(seg.ea + 4 * k + i), static_cast<u8>(seg.words[k] >> (24 - 8 * i)));
    }
    static bool ended(const program &p, const PPC::core &cpu) {
        if (p.real && p.ends.empty() && !cpu.stopped)
            return std::ranges::find(p.calls, static_cast<u32>(cpu.regs.pc)) == p.calls.end() &&
                   std::ranges::none_of(p.t.segments, [&](const auto &g) { return static_cast<u32>(cpu.regs.pc) - static_cast<u32>(g.ea) < 4 * g.words.size(); });
        return cpu.stopped || std::find(p.ends.begin(), p.ends.end(), static_cast<u32>(cpu.regs.pc)) != p.ends.end();
    }

    // The native run's fault at a trapped page: its site's state, the interpreter to go on from it.
    static inline PPC::jit::native_block *running{};
    static inline PPC::core *running_core{};
    static inline u8 *trapped{};
    static inline bool sites_missing{}, faulted{};
    static inline u8 *leaves{}; // a region without access: the guards' stores while the thread is asked to leave
    static constexpr u64 LEAVES = 1u << 20;
    static inline int rounds_left{};
    // A fault's registers: the general ones in their encoding's order (rax first), the XMMs, the pc, and rax to change.
    struct fault_registers {
        const u64 *gprs, *simd;
        u64 pc;
        u64 *rax;
    };
    static fuzz_step on_fault(const fault_registers &c, u64 address) {
        if (!running) return fuzz_step::none;
        const bool guard = leaves && address - reinterpret_cast<u64>(leaves) < LEAVES;
        const bool unit = unit_page && (address - reinterpret_cast<u64>(unit_page) < 4096 || address - reinterpret_cast<u64>(both_page) < 4096);
        const bool outside = address - (reinterpret_cast<u64>(window_) - WINDOW_ENDS) < WINDOW_ENDS || address - (reinterpret_cast<u64>(window_) + WINDOW_BYTES) < WINDOW_ENDS;
        if (!guard && !unit && !outside && (!trapped || address - reinterpret_cast<u64>(trapped) >= host_page())) return fuzz_step::none;
        if (guard && ((address & 4095) == 0 || rounds_left-- > 0)) { // the entry's (the run is only beginning), or a round to go
            *c.rax = 0;
            return fuzz_step::go_on;
        }
        const PPC::jit::site *at = PPC::jit::site_at(*running, c.pc);
        // (The MIR tier asks for its units once, at the entry: nothing has run, the registers and the PC are as they came.)
        if (!at && unit) return faulted = unit_faulted = true, ++units_off, fuzz_step::leave;
        if (!at) return sites_missing = true, fuzz_step::none;
        PPC::ci::restore_site(*running_core, *at, c.gprs, c.simd);
        const auto &seg = running->segments[at->segment];
        running_core->regs.pc = guard && !running->region ? running->ea : seg.ea + 4 * at->instruction; // (a back edge's: the block's start)
        if (!running->free_layout) shared().rs->budget = static_cast<i64>(c.gprs[X64 ? 3 : 15]) + (seg.n - at->instruction); // rbx, x15
        else if (counting && !guard) shared().rs->count += seg.n - at->instruction; // (as engine::native_fault; a back edge's block is not entered yet)
        faulted = true;
        if (guard) ++asked;
        if (unit) unit_faulted = true, ++units_off;
        return fuzz_step::leave;
    }
    static inline u64 asked{}, units_off{};
    u64 instructions_real{}; // run by the interpreter, of games' regions
    static inline u8 *unit_page{}, *both_page{}; // (that of code that needs both units goes with either)
    static inline bool unit_faulted{};
    // Its exits each linked to a block that writes its address as the PC, as a block entered by a link does where it leaves, and
    // stops (with room for the prologue a link enters past), or linked and cut again.
#if defined(__x86_64__)
    static void link_exits(PPC::jit::native_block &nb, bool cut, u32 pc_at) {
        static std::vector<std::unique_ptr<PPC::jit::native_block>> stops;
        const u32 pc_from = pc_at - static_cast<u32>(PPC::ci::CPU_BIAS);
        constexpr u32 ROOM = 40;
        g_jit_guards.code_writable = true;
        size_t n = 0;
        for (const auto &l : nb.links) {
            if (n == stops.size()) {
                auto stop = std::make_unique<PPC::jit::native_block>();
                u8 code[ROOM + 32];
                std::memset(code, 0x90, sizeof code);
                const u8 store[] = {0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0x49, 0x89, 0x84, 0x25}, jump[6] = {0xff, 0x25}; // mov rax, ea; mov [r13 + pc], rax; jmp [rip]
                const u64 to = reinterpret_cast<u64>(PPC::jit::ret_stub());
                std::memcpy(code + ROOM, store, sizeof store), std::memcpy(code + ROOM + 14, &pc_from, 4);
                std::memcpy(code + ROOM + 18, jump, 6), std::memcpy(code + ROOM + 24, &to, 8);
                stop->free_layout = stop->guarded = stop->mir = stop->x64 = true;
                if (!PPC::jit::place_code(*stop, code, sizeof code)) return;
                stops.push_back(std::move(stop));
            }
            PPC::jit::native_block &stop = *stops[n++];
            stop.ea = l.ea, stop.keyed = nb.keyed;
            std::memcpy(stop.code + ROOM + 2, &stop.ea, 8);
            linked += PPC::jit::link(nb, l.offset, stop);
            if (cut) PPC::jit::unlink(nb, l.offset);
        }
    }
#else
    static void link_exits(PPC::jit::native_block &nb, bool cut, u32 pc_at) {
        static std::vector<std::unique_ptr<PPC::jit::native_block>> stops;
        constexpr u32 ROOM = 10; // (instructions)
        g_jit_guards.code_writable = true;
        write_mode(true);
        size_t n = 0;
        for (const auto &l : nb.links) {
            if (n == stops.size()) {
                auto stop = std::make_unique<PPC::jit::native_block>();
                const u64 to = reinterpret_cast<u64>(PPC::jit::ret_stub());
                u32 code[ROOM + 8];
                for (u32 k = 0; k < ROOM; ++k) code[k] = 0xd503201fu;
                code[ROOM] = 0x58000000u | 4 << 5 | 16; // ldr x16, ea; str x16, [x20, pc]; ldr x17, to; br x17
                code[ROOM + 1] = 0xf9000000u | (pc_at / 8) << 10 | 20 << 5 | 16;
                code[ROOM + 2] = 0x58000000u | 4 << 5 | 17;
                code[ROOM + 3] = 0xd61f0000u | 17 << 5;
                std::memcpy(code + ROOM + 6, &to, 8);
                stop->free_layout = stop->guarded = true;
                if (!PPC::jit::place_code(*stop, code, sizeof code)) return write_mode(false);
                write_mode(true);
                stops.push_back(std::move(stop));
            }
            PPC::jit::native_block &stop = *stops[n++];
            stop.ea = l.ea, stop.keyed = nb.keyed;
            std::memcpy(stop.code + 4 * (ROOM + 4), &stop.ea, 8);
            linked += PPC::jit::link(nb, l.offset, stop);
            if (cut) PPC::jit::unlink(nb, l.offset);
        }
        write_mode(false);
    }
#endif
    static inline u64 linked{}, misaligned{}, conditionals{}, returns_in{};
    // Whether an instruction is one of a unit's, as the tier's guards have it.
    static bool of_unit(u32 op, u32 unit) {
        const PPC::op_entry *e = PPC::decode(op);
        if (!e || !e->name) return false;
        const std::string_view name = e->name;
        const u32 primary = op >> 26;
        if (unit == PPC::jit::G_VEC) return primary == 4 || primary == 5 || primary == 6 || (primary == 31 && (name.starts_with("lv") || name.starts_with("stv")));
        return primary == 59 || primary == 63 || name.starts_with("lf") || name.starts_with("stf");
    }
    static inline bool counting{};

    // A loop that never ends: a second on, its guard's address made a wild one (the fault is then the program's failure).
    static inline std::atomic<u64> entries{};
    static inline u64 *volatile leave_word{};
    [[noreturn]] static void watch() {
        for (u64 last = 0;; std::this_thread::sleep_for(std::chrono::seconds(1))) {
            const u64 at = entries;
            if (in_native && at == last && leave_word) *leave_word = 1ull << 46;
            last = at;
        }
    }
    // The vector registers a caller expects kept (Windows), from before enter(): where it leaves by a fault, LLVM's landing after
    // __builtin_setjmp puts them back from 128 bytes off their places in its frame.
    struct kept_vectors {
#if defined(_WIN32) && defined(__x86_64__)
        alignas(16) u8 held[160];
        kept_vectors() {
            asm volatile("movaps %%xmm6, 0(%0); movaps %%xmm7, 16(%0); movaps %%xmm8, 32(%0); movaps %%xmm9, 48(%0); movaps %%xmm10, 64(%0);"
                         "movaps %%xmm11, 80(%0); movaps %%xmm12, 96(%0); movaps %%xmm13, 112(%0); movaps %%xmm14, 128(%0); movaps %%xmm15, 144(%0)"
                         :: "r"(held) : "memory");
        }
        void put_back() const {
            asm volatile("movaps 0(%0), %%xmm6; movaps 16(%0), %%xmm7; movaps 32(%0), %%xmm8; movaps 48(%0), %%xmm9; movaps 64(%0), %%xmm10;"
                         "movaps 80(%0), %%xmm11; movaps 96(%0), %%xmm12; movaps 112(%0), %%xmm13; movaps 128(%0), %%xmm14; movaps 144(%0), %%xmm15"
                         :: "r"(held) : "memory", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
        }
#else
        void put_back() const {}
#endif
    };
    // Into native code; false where it left by a fault. (By itself: the landing keeps none of its caller's registers.)
    [[gnu::noinline]] static bool enter(PPC::core &cpu, PPC::jit::native_block &nb) {
#if defined(_WIN32)
        if (__builtin_setjmp(native_jump)) return false;
#else
        if (sigsetjmp(native_jump, 1)) return false;
#endif
        env &e = shared();
        leave_word = reinterpret_cast<u64 *>(reinterpret_cast<u8 *>(&cpu) + e.L.leave);
        ++entries;
        in_native = 1;
        typedef void (*entry_fn)(PPC_CI_ORDER(PPC::ci::cpu_at, const PPC::ci::cell *, PPC::ci::run_state *, u8 *), PPC::ci::handler) PPC_CI_CC;
        reinterpret_cast<entry_fn>(PPC::jit::entry_stub())(PPC_CI_ORDER(&cpu, nullptr, e.rs, e.aperture), reinterpret_cast<PPC::ci::handler>(nb.code));
        in_native = 0;
        return true;
    }

    // Empty where the two runs agree.
    std::string run(program p, bool &nan, u64 *ran = nullptr) {
        env &e = shared();
        nan = false;
        // Some first code made before the machine turned the stores' wake on, and asked for its fault sites after.
        struct wake_option {
            std::atomic<u32> *const mask = PPC::store_wake_mask;
            void set(bool on) const { PPC::store_wake_mask = on ? mask : nullptr; }
            ~wake_option() { set(true); }
        } const option;
        const bool off = first && p.state % 3 == 0;
        option.set(!off);
        test_memory ref_memory;
        PPC::core ref;
        registers(p, ref);
        if (p.real) ref_memory.backdrop = &backdrop;
        fill(p, [&](u32 a, u8 v) { ref_memory.at(a) = v; });
        ref.mem = {&ref_memory, test_memory::read, test_memory::write, test_memory::fetch};
        u64 ref_steps = 0, unit_at = ~0ull; // (the instructions before the first of the unit that is off)
        wakes = wake_mix = 0;
        const auto is_nan = [](u32 w) { return (w & 0x7fffffffu) > 0x7f800000u; };
        for (u32 calls = 0; !ended(p, ref) && ref_steps < 20000;) {
            if (returned(p, ref)) {
                if (++calls > 5000) break;
                continue;
            }
            // (A NaN arithmetic made, not one that was in a register or in memory: the programs' vectors are full of those.)
            const PPC::op_entry *op = nullptr;
            u32 word = 0;
            for (u32 i = 0; i < 4; ++i) word = word << 8 | ref_memory.at(static_cast<u32>(ref.regs.pc) + i);
            if (!nan) op = PPC::decode(word);
            if (p.unit_off && unit_at == ~0ull && of_unit(word, p.unit_off)) unit_at = ref_steps;
            // (A store-conditional across its operand's alignment is nothing a program may do: the chip interrupts there, and
            // AArch64's compare-and-swap faults.)
            if (const u32 extended = word >> 1 & 0x3ff; !X64 && word >> 26 == 31 && (word & 1) && (extended == 150 || extended == 214)) {
                const u32 ra = word >> 16 & 31, rb = word >> 11 & 31;
                if (((ra ? ref.regs.gpr[ra] : 0) + ref.regs.gpr[rb]) & (extended == 214 ? 7 : 3)) return ++misaligned, std::string();
                ++conditionals;
            }
            const std::string_view name = op ? op->name : "";
            const bool arithmetic = name.starts_with("f") || (name.starts_with("v") && name.find("fp") != std::string_view::npos);
            ref_steps += ref.run(1);
            if (!arithmetic) continue;
            const u32 rd = word >> 21 & 31, wide = rd | (word >> 2 & 3) << 5; // (VMX128's register, seven bits)
            if (name[0] == 'f') nan = std::isnan(std::bit_cast<double>(ref.regs.fpr[rd]));
            else
                for (u32 k : {rd, wide})
                    for (u32 w : ref.regs.vr[k].w) nan = nan || is_nan(w);
        }
        const u64 ref_wakes = std::exchange(wakes, 0), ref_mix = std::exchange(wake_mix, 0);
        if (ref.stopped || ref_steps >= 20000 || !ended(p, ref)) return ++given_up, std::string();
        if (p.real) p.ends.push_back(static_cast<u32>(ref.regs.pc)), instructions_real += ref_steps;
        write_mode(true);
        PPC::jit::block_count = p.counted;
        auto nb = compile(p);
        PPC::jit::block_count = false;
        write_mode(false);
        if (!nb) return ++declined, std::string();
        if (ran) *ran += nb->n;
        if (p.free && p.state % 4) link_exits(*nb, p.state % 4 == 1, e.L.pc);

        u8 *window = window_;
        window_memory memory{window};
        PPC::core got;
        registers(p, got);
        // (The pages the interpreter touched; native code that looks at another finds zeros there.)
        for (const auto &[page, bytes] : ref_memory.pages)
            if (p.real) backdrop(window + (static_cast<u64>(page) << 12), page);
        fill(p, [&](u32 a, u8 v) { window[a] = v; });
        got.mem = {&memory, window_memory::read, window_memory::write, window_memory::fetch};
        struct alignas(16) record { const void *cells; const void *entry; u64 p[2]; };
        std::vector<std::unique_ptr<record>> records;
        const auto slot = [&](u32 pc, u64 tag) {
            records.push_back(std::make_unique<record>(record{nullptr, PPC::jit::ret_stub(), {tag, 0}}));
            *reinterpret_cast<u64 *>(e.aperture + (static_cast<u64>(pc) << 1)) = reinterpret_cast<u64>(&records.back()->p);
        };
        for (u32 a : p.ends) slot(a, 0);
        for (u32 a : p.calls) slot(a, 0);
        for (const auto &seg : p.t.segments)
            for (u32 k = 0; k <= seg.words.size(); ++k) {
                const bool gone = p.page_gone && static_cast<u32>(seg.ea) >> 12 == (START_ADDRESS >> 12) + 2;
                slot(static_cast<u32>(seg.ea) + 4 * k, PPC::jit::code_tag(seg.physical + 4 * k + (gone ? 0x10'0000 : 0), p.sf));
            }
        e.rs->window = window, e.rs->aperture = e.aperture;
        enter_window(window);
        e.rs->count = 0, e.rs->budget = p.budget, e.rs->exit = PPC::ci::exit_kind::none;
        trapped = nullptr, faulted = sites_missing = false;
        if (p.trap >= 0) {
            trapped = window + (static_cast<u32>(got.regs.gpr[POINTERS + p.trap]) & ~static_cast<u32>(host_page() - 1));
            page_access(trapped, false);
        }
        unit_faulted = false;
        if (p.unit_off) {
            unit_page = reinterpret_cast<u8 *>(e.rs) + 4096 * (1 + p.unit_off);
            both_page = reinterpret_cast<u8 *>(e.rs) + 4096 * (1 + PPC::jit::G_FP_VEC);
            page_access(unit_page, false), page_access(both_page, false);
        }
        running = nb.get(), running_core = &got, counting = p.counted;
        if (p.rounds >= 0) {
            rounds_left = p.rounds;
            *reinterpret_cast<u64 *>(reinterpret_cast<u8 *>(&got) + e.L.leave) = reinterpret_cast<u64>(leaves) + LEAVES / 2 - reinterpret_cast<u64>(e.rs);
        }
        const host_rounding rounding(0);
#if defined(__x86_64__)
        // (As engine::enter leaves it: native code changes the host's rounding with FPSCR[RN], and its thread's record.)
        auto &thread = PPC::ci::engine::thread_state();
        thread.rounding = 0, thread.fpcr = _mm_getcsr(), e.rs->thread = &thread;
#else
        auto &thread = PPC::ci::engine::thread_state();
        thread.rounding = 0, thread.fpcr = rounding.saved, e.rs->thread = &thread;
#endif
        std::string problem;
        option.set(true);
        const kept_vectors vectors;
        bool came_out = enter(got, *nb);
        // (Back from a call by the region's way in there.)
        while (came_out && returned(p, got)) {
            const auto way = std::ranges::find_if(nb->ways_in, [&](const auto &x) { return x->ea == static_cast<u32>(got.regs.pc); });
            if (way == nb->ways_in.end()) break;
            ++returns_in;
            e.rs->exit = PPC::ci::exit_kind::none;
            came_out = enter(got, **way);
        }
        vectors.put_back();
        option.set(!off);
        if (!came_out && !faulted) {
            char text[160];
            std::snprintf(text, sizeof text, "    native code faulted at +%#llx%s\n",
                          static_cast<unsigned long long>(fault_pc - reinterpret_cast<u64>(nb->code)), sites_missing ? " (no site there)" : "");
            problem = text;
        }
        rounding.restore();
        running = nullptr;
        if (unit_page) page_access(unit_page, true), page_access(both_page, true), unit_page = nullptr;
        if (trapped) page_access(trapped, true), trapped = nullptr;
        if (faulted) ++faults;
        *reinterpret_cast<u64 *>(reinterpret_cast<u8 *>(&got) + e.L.leave) = 0;
        if (!problem.empty()) return munmap(window_ - WINDOW_ENDS, WINDOW_BYTES + 2 * WINDOW_ENDS), make_window(), problem;
        u64 got_steps = static_cast<u64>(p.counted ? -e.rs->count : p.budget - e.rs->budget);
        const u64 native_steps = got_steps;
        for (u32 k = 0; !ended(p, got) && k < 26000; ++k) // (the interpreter's 20,000 and the 5,000 calls it may come back from)
            if (!returned(p, got)) got_steps += got.run(1);
        if ((!nb->free_layout || p.counted) && got_steps != ref_steps) {
            char text[120];
            std::snprintf(text, sizeof text, "    steps  interpreter %llu native %llu%s\n", static_cast<unsigned long long>(ref_steps),
                          static_cast<unsigned long long>(got_steps), faulted ? " (faulted)" : "");
            problem = text;
        }
        if (p.unit_off && !unit_faulted && native_steps > unit_at) {
            char text[140];
            std::snprintf(text, sizeof text, "    a unit that is off used without its guard: fault, instruction %llu of %llu run natively\n", static_cast<unsigned long long>(unit_at),
                          static_cast<unsigned long long>(native_steps));
            problem += text;
        }
        // (Which NaN an operation of two gives is the compiler's choice of operand order: any NaN is as good.)
        for (u32 k = 0; k < 32; ++k)
            if (std::isnan(std::bit_cast<double>(ref.regs.fpr[k])) && std::isnan(std::bit_cast<double>(got.regs.fpr[k]))) got.regs.fpr[k] = ref.regs.fpr[k];
        for (u32 k = 0; k < 128; ++k)
            for (u32 i = 0; i < 4; ++i)
                if (is_nan(ref.regs.vr[k].w[i]) && is_nan(got.regs.vr[k].w[i])) got.regs.vr[k].w[i] = ref.regs.vr[k].w[i];
        if (wakes != ref_wakes || wake_mix != ref_mix) {
            char text[120];
            std::snprintf(text, sizeof text, "    wakes  interpreter %llu native %llu%s\n", static_cast<unsigned long long>(ref_wakes),
                          static_cast<unsigned long long>(wakes), wakes == ref_wakes ? " (another address)" : "");
            problem += text;
        }
        if (ref.regs.pc != got.regs.pc) {
            char text[120];
            std::snprintf(text, sizeof text, "    pc     interpreter %llx native %llx\n", static_cast<unsigned long long>(ref.regs.pc),
                          static_cast<unsigned long long>(got.regs.pc));
            problem += text;
        }
        problem += compare(ref, ref_memory, got, window);
        // The window's pages zero again for the next.
        for (const auto &[page, bytes] : ref_memory.pages) page_zero(window + (static_cast<u64>(page) << 12));
        if (!problem.empty()) {
            munmap(window_ - WINDOW_ENDS, WINDOW_BYTES + 2 * WINDOW_ENDS);
            make_window();
        }
        return problem;
    }
    // The window, with a stretch at either end that no access reaches, as the machine's has: an address below 0 or past 4 GB, which
    // wraps, leaves native code at its site.
    static constexpr u64 WINDOW_ENDS = 1u << 20;
    static inline u8 *window_{};
    static void make_window() {
        window_ = static_cast<u8 *>(map_zeroed(WINDOW_BYTES + 2 * WINDOW_ENDS)) + WINDOW_ENDS;
#if !defined(_WIN32)
        mprotect(window_ - WINDOW_ENDS, WINDOW_ENDS, PROT_NONE), mprotect(window_ + WINDOW_BYTES, WINDOW_ENDS, PROT_NONE);
#endif
    }

    // A page's access off (a trap) and on again; a page's bytes zero again; a region no access reaches.
#if defined(_WIN32)
    static void page_access(void *at, bool on) {
        DWORD old = 0;
        VirtualProtect(at, 4096, on ? PAGE_READWRITE : PAGE_NOACCESS, &old);
    }
    static void page_zero(void *at) { VirtualFree(at, 4096, MEM_DECOMMIT); }
    static u8 *no_access(u64 bytes) { return static_cast<u8 *>(VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS)); }
#else
    static void page_access(void *at, bool on) { mprotect(at, host_page(), on ? PROT_READ | PROT_WRITE : PROT_NONE); }
#if defined(__linux__)
    static void page_zero(void *at) { madvise(reinterpret_cast<void *>(reinterpret_cast<u64>(at) & ~(host_page() - 1)), host_page(), MADV_DONTNEED); }
#else
    static void page_zero(void *at) { // (macOS's MADV_DONTNEED keeps the bytes: the page made anew)
        mmap(reinterpret_cast<void *>(reinterpret_cast<u64>(at) & ~(host_page() - 1)), host_page(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0);
    }
#endif
    static u8 *no_access(u64 bytes) {
        void *p = mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        return p == reinterpret_cast<void *>(-1) ? nullptr : static_cast<u8 *>(p);
    }
#endif

    // The wake a store-conditional that stored calls (PPC::store_wake), here one that leaves nothing in any register a C
    // call may change, and keeps what it was called with.
    static inline std::atomic<u32> parked{1};
    static inline u64 wakes{}, wake_mix{};
    [[gnu::noinline]] static void wake(void *, u64 ea) {
        ++wakes, wake_mix = wake_mix * 31 + ea;
#if defined(__aarch64__)
        __asm__ volatile("mov x0, #0x5555555555555555; mov x1, x0; mov x2, x0; mov x3, x0; mov x4, x0; mov x5, x0; mov x6, x0; mov x7, x0; mov x8, x0; "
                         "mov x9, x0; mov x10, x0; mov x11, x0; mov x12, x0; mov x13, x0; mov x14, x0; mov x15, x0; mov x16, x0; mov x17, x0" ::: "x0", "x1", "x2",
                         "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc");
        __asm__ volatile("movi v0.16b, #0x5a; movi v1.16b, #0x5a; movi v2.16b, #0x5a; movi v3.16b, #0x5a; movi v4.16b, #0x5a; movi v5.16b, #0x5a; "
                         "movi v6.16b, #0x5a; movi v7.16b, #0x5a; movi v16.16b, #0x5a; movi v17.16b, #0x5a; movi v18.16b, #0x5a; movi v19.16b, #0x5a; "
                         "movi v20.16b, #0x5a; movi v21.16b, #0x5a; movi v22.16b, #0x5a; movi v23.16b, #0x5a; movi v24.16b, #0x5a; movi v25.16b, #0x5a; "
                         "movi v26.16b, #0x5a; movi v27.16b, #0x5a; movi v28.16b, #0x5a; movi v29.16b, #0x5a; movi v30.16b, #0x5a; movi v31.16b, #0x5a" ::: "v0",
                         "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28",
                         "v29", "v30", "v31");
#else
        __asm__ volatile("movabs $0x5a5a5a5a5a5a5a5a, %%rax; mov %%rax, %%rcx; mov %%rax, %%rdx; mov %%rax, %%r8; mov %%rax, %%r9; "
                         "mov %%rax, %%r10; mov %%rax, %%r11; movq %%rax, %%xmm0; punpcklqdq %%xmm0, %%xmm0; movaps %%xmm0, %%xmm1; "
                         "movaps %%xmm0, %%xmm2; movaps %%xmm0, %%xmm3; movaps %%xmm0, %%xmm4; movaps %%xmm0, %%xmm5" ::: "rax", "rcx", "rdx", "r8",
                         "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "cc");
#if !defined(_WIN32)
        // And what System V lets a C function change besides (compiled code keeps guest registers there: its entry into C
        // keeps them).
        __asm__ volatile("movabs $0xa5a5a5a5a5a5a5a5, %%rax; mov %%rax, %%rsi; mov %%rax, %%rdi; movq %%rax, %%xmm6; punpcklqdq %%xmm6, %%xmm6; "
                         "movaps %%xmm6, %%xmm7; movaps %%xmm6, %%xmm8; movaps %%xmm6, %%xmm9; movaps %%xmm6, %%xmm10; movaps %%xmm6, %%xmm11; "
                         "movaps %%xmm6, %%xmm12; movaps %%xmm6, %%xmm13; movaps %%xmm6, %%xmm14; movaps %%xmm6, %%xmm15" ::: "rax", "rsi", "rdi",
                         "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "cc");
#endif
#endif
    }

    int go(u64 count, u64 seed) {
        PPC::store_wake_mask = &parked, PPC::store_wake = &wake;
        if (!shared().ready) return std::printf("fuzz: the JIT could not be set up in this process\n"), 1;
        PPC::jit::cycle_tally = false;
        make_window();
        leaves = no_access(LEAVES);
        catch_native_faults();
        make_pool();
        if (X64) std::thread(&watch).detach();
        u32 printed = 0;
        for (u64 i = 0; i < count; ++i) {
            program p = make(seed + i);
            bool nan = false;
            ++programs;
            std::string problem = run(p, nan, &instructions);
            if (problem.empty()) continue;
            if (nan && !nans && problem.find("fault") == std::string::npos) {
                ++by_nan;
                continue;
            }
            ++differ;
            if (printed++ >= 12) continue;
            // Smaller: each instruction (not the branches) out where it still differs without it.
            for (bool less = true; less;) {
                less = false;
                for (auto &seg : p.t.segments)
                    for (u32 &w : seg.words) {
                        const u32 primary = w >> 26;
                        if (w == NOP || primary == 16 || primary == 18 || (primary == 19 && w == 0x4e800020u)) continue;
                        const u32 was = std::exchange(w, NOP);
                        bool ignored = false;
                        if (const std::string still = run(p, ignored); !still.empty() && (!ignored || nans || still.find("fault") != std::string::npos)) problem = still, less = true;
                        else w = was;
                    }
            }
            bool ignored = false;
            run(p, ignored); // (its code the last one XBOX360_JIT_X64_DUMP_AT prints)
            if (p.real) std::printf("(the region at %08llx)\n", static_cast<unsigned long long>(p.t.segments[0].ea));
            std::printf("DIFFERS  --fuzz 1 --seed %llu  (%s, %s%s%s)\n%s", static_cast<unsigned long long>(seed + i), p.sf ? "64-bit" : "32-bit",
                        p.free ? "free running" : "fixed clock", p.t.loops ? ", loops" : "", p.trap >= 0 ? ", a page trapped" : "", problem.c_str());
            for (const auto &seg : p.t.segments)
                for (size_t k = 0; k < seg.words.size(); ++k) {
                    if (seg.words[k] == NOP) continue;
                    char text[96];
                    PPC::disassemble(seg.words[k], seg.ea + 4 * k, text, sizeof text);
                    std::printf("      %08llx  %08x  %s\n", static_cast<unsigned long long>(seg.ea + 4 * k), seg.words[k], text);
                }
            std::fflush(stdout);
        }
        std::printf("fuzz: %llu programs from seed %llu: %llu differ (%llu more where arithmetic made a NaN), %llu faulted (%llu asked to leave), %llu declined, %llu the interpreter stopped at, %llu native instructions\n",
                    static_cast<unsigned long long>(programs), static_cast<unsigned long long>(seed), static_cast<unsigned long long>(differ),
                    static_cast<unsigned long long>(by_nan), static_cast<unsigned long long>(faults), static_cast<unsigned long long>(asked), static_cast<unsigned long long>(declined),
                    static_cast<unsigned long long>(given_up),
                    static_cast<unsigned long long>(instructions));
        if (X64)
            std::printf("fuzz: %llu left at the guard of a unit that is off, %llu exits linked, %llu calls' returns by a region's way in, %llu calls folded in\n",
                        static_cast<unsigned long long>(units_off), static_cast<unsigned long long>(linked), static_cast<unsigned long long>(returns_in), static_cast<unsigned long long>(folds));
        else
            std::printf("fuzz: %llu not compared for a misaligned store-conditional, %llu store-conditionals run, %llu exits linked\n",
                        static_cast<unsigned long long>(misaligned), static_cast<unsigned long long>(conditionals), static_cast<unsigned long long>(linked));
        if (!kept.empty()) std::printf("fuzz: %llu instructions of games' regions run by the interpreter\n", static_cast<unsigned long long>(instructions_real));
        return differ ? 1 : 0;
    }
};
#if defined(_WIN32)
fuzz_step fuzz_fault(EXCEPTION_POINTERS *e, u64 address) {
    CONTEXT &c = *e->ContextRecord;
    return fuzzer::on_fault({&c.Rax, reinterpret_cast<const u64 *>(&c.FltSave.XmmRegisters[0]), c.Rip, &c.Rax}, address);
}
#elif defined(__aarch64__)
fuzz_step fuzz_fault(ucontext_t *uc, u64 address) {
#if defined(__APPLE__)
    const auto &g = uc->uc_mcontext->__ss;
    u64 gprs[31], unused = 0;
    for (u32 k = 0; k < 29; ++k) gprs[k] = g.__x[k];
    gprs[29] = g.__fp, gprs[30] = g.__lr;
    u64 simd[64]; // the low halves, then the high ones (the engine's restore_vectors)
    for (u32 k = 0; k < 32; ++k) simd[k] = static_cast<u64>(uc->uc_mcontext->__ns.__v[k]), simd[32 + k] = static_cast<u64>(uc->uc_mcontext->__ns.__v[k] >> 64);
    return fuzzer::on_fault({gprs, simd, g.__pc, &unused}, address);
#else
    (void)uc, (void)address;
    return fuzz_step::none;
#endif
}
#else
fuzz_step fuzz_fault(ucontext_t *uc, u64 address) {
    greg_t *g = uc->uc_mcontext.gregs;
    const u64 gprs[16] = {static_cast<u64>(g[REG_RAX]), static_cast<u64>(g[REG_RCX]), static_cast<u64>(g[REG_RDX]), static_cast<u64>(g[REG_RBX]),
                          static_cast<u64>(g[REG_RSP]), static_cast<u64>(g[REG_RBP]), static_cast<u64>(g[REG_RSI]), static_cast<u64>(g[REG_RDI]),
                          static_cast<u64>(g[REG_R8]),  static_cast<u64>(g[REG_R9]),  static_cast<u64>(g[REG_R10]), static_cast<u64>(g[REG_R11]),
                          static_cast<u64>(g[REG_R12]), static_cast<u64>(g[REG_R13]), static_cast<u64>(g[REG_R14]), static_cast<u64>(g[REG_R15])};
    return fuzzer::on_fault({gprs, reinterpret_cast<const u64 *>(uc->uc_mcontext.fpregs->_xmm), static_cast<u64>(g[REG_RIP]),
                             reinterpret_cast<u64 *>(&g[REG_RAX])},
                            address);
}
#endif

} // namespace jit_mode
#endif // PPC_TESTS_JIT

} // namespace

int main(int argc, char **argv) {
    std::string dir;
    std::string only;
    bool verbose = false, jit = false, segment = false, first = false, regions = false;
    std::string regions_from;
    u64 fuzz = 0, seed = 1;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!std::strcmp(argv[i], "--verbose")) verbose = true;
        else if (!std::strcmp(argv[i], "--jit")) jit = true;
        else if (!std::strcmp(argv[i], "--segment")) segment = true;
        else if (!std::strcmp(argv[i], "--first")) first = true;
        else if (!std::strcmp(argv[i], "--regions")) regions = true;
        else if (!std::strcmp(argv[i], "--regions-from") && i + 1 < argc) regions = true, regions_from = argv[++i];
        else if (!std::strcmp(argv[i], "--fuzz") && i + 1 < argc) fuzz = std::strtoull(argv[++i], nullptr, 0);
        else if (!std::strcmp(argv[i], "--seed") && i + 1 < argc) seed = std::strtoull(argv[++i], nullptr, 0);
        else dir = argv[i];
    }
#if defined(__x86_64__)
    if (segment) g_window_segment =
#if defined(_WIN32)
        window_segment::fs;
#else
        window_segment::gs;
#endif
#else
    (void)segment;
    first = regions = false; // (first code and regions: the x86-64 tier's)
#endif
#if !defined(PPC_TESTS_JIT)
    if (jit) {
        std::printf("ppc-xenia-tests: --jit needs an AArch64 host or x86-64 Windows or Linux: skipped\n");
        return 77;
    }
#else
    jit_mode::tally tally;
#endif
    if (fuzz) {
#if defined(PPC_TESTS_JIT)
        jit_mode::fuzzer f;
        f.only = only, f.nans = verbose, f.first = first, f.regions = regions;
        if (!regions_from.empty() && regions && !f.read_kept(regions_from.c_str())) return std::printf("ppc-xenia-tests: no regions in %s\n", regions_from.c_str()), 1;
        return f.go(fuzz, seed);
#else
        std::printf("ppc-xenia-tests: --fuzz needs an AArch64 host or x86-64 Windows or Linux: skipped\n");
        return 77;
#endif
    }
    if (dir.empty()) {
        const char *home = std::getenv("HOME");
        dir = std::string(home ? home : ".") + "/dev/ppc_xenia";
    }
    std::vector<std::string> files;
    if (DIR *d = opendir(dir.c_str())) {
        while (dirent *e = readdir(d)) {
            const std::string name = e->d_name;
            if (name.size() > 8 && name.substr(name.size() - 8) == ".ppctest") files.push_back(name);
        }
        closedir(d);
    }
    if (files.empty()) {
        std::printf("ppc-xenia-tests: no .ppctest files in %s (tools/ppc_xenia_tests.py makes them): skipped\n", dir.c_str());
        return 77;
    }
    std::sort(files.begin(), files.end());

    std::map<outcome, u32> counts;
    std::map<std::string, u32> unimplemented_by_file, skipped_by_reason;
    for (const std::string &file : files) {
        const std::string stem = file.substr(0, file.size() - 8);
        for (const test_case &t : load_file(dir + "/" + file, stem)) {
            const std::string full = stem + ":" + t.name;
            if (!only.empty() && full.find(only) == std::string::npos) continue;
#if defined(PPC_TESTS_JIT)
            const result r = jit ? jit_mode::run_jit_test(t, tally) : run_test(t);
#else
            const result r = run_test(t);
#endif
            ++counts[r.kind];
            switch (r.kind) {
                case outcome::pass:
                    if (verbose) std::printf("pass  %s\n", full.c_str());
                    break;
                case outcome::fail:
                    std::printf("FAIL  %s\n%s%s", full.c_str(), r.detail.c_str(), r.detail.ends_with('\n') ? "" : "\n");
                    break;
                case outcome::unimplemented:
                    ++unimplemented_by_file[stem];
                    if (verbose) std::printf("unimp %s: %s\n", full.c_str(), r.detail.c_str());
                    break;
                case outcome::skipped:
                    ++skipped_by_reason[r.detail.substr(0, r.detail.find(':'))];
                    if (verbose) std::printf("skip  %s: %s\n", full.c_str(), r.detail.c_str());
                    break;
            }
        }
    }
    std::printf("\nppc-xenia-tests: %u passed, %u failed, %u unimplemented, %u skipped\n", counts[outcome::pass],
                counts[outcome::fail], counts[outcome::unimplemented], counts[outcome::skipped]);
    if (!unimplemented_by_file.empty()) {
        std::printf("  unimplemented, by file:");
        for (const auto &[f, n] : unimplemented_by_file) std::printf(" %s(%u)", f.c_str(), n);
        std::printf("\n");
    }
    for (const auto &[reason, n] : skipped_by_reason) std::printf("  skipped: %u, %s\n", n, reason.c_str());
#if defined(PPC_TESTS_JIT)
    if (jit) {
        std::printf("  jit: %llu tests compared with the interpreter, %llu differ; %llu ran native code (%llu blocks, %llu instructions), "
                    "%llu instructions interpreted\n",
                    static_cast<unsigned long long>(tally.compared), static_cast<unsigned long long>(tally.differ),
                    static_cast<unsigned long long>(tally.tests_native), static_cast<unsigned long long>(tally.blocks),
                    static_cast<unsigned long long>(tally.native_instructions), static_cast<unsigned long long>(tally.interpreted));
        std::vector<std::pair<std::string, u64>> stops(tally.stopped_before.begin(), tally.stopped_before.end());
        std::sort(stops.begin(), stops.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        std::printf("  jit: native code stopped before:");
        for (size_t i = 0; i < stops.size() && i < 40; ++i) std::printf(" %s %llu", stops[i].first.c_str(), static_cast<unsigned long long>(stops[i].second));
        std::printf("\n");
    }
#endif
    return counts[outcome::fail] ? 1 : 0;
}
