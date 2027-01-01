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

#include "ppc_x64_fuzz.inc" // --fuzz: random programs through the native tier, against the interpreter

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
