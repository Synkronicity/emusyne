// Xenia's PowerPC instruction tests, run on emusyne's PPC core.
//
// usage: ppc-xenia-tests [DIR] [--only TEXT] [--verbose]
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
#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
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
#include <vector>

#include "component/cpu/ppc/ppc.h"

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
    u8 &at(u32 address) {
        auto &page = pages[address >> 12];
        if (!page) page = std::make_unique<std::array<u8, 4096>>();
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

result run_test(const test_case &t) {
    if (!t.skip.empty()) return {outcome::skipped, t.skip};
    test_memory memory;
    for (size_t i = 0; i < t.code->size(); ++i) memory.at(START_ADDRESS + static_cast<u32>(i)) = (*t.code)[i];
    for (const auto &[address, bytes] : t.mem_in)
        for (size_t i = 0; i < bytes.size(); ++i) memory.at(address + static_cast<u32>(i)) = bytes[i];
    PPC::core cpu;
    cpu.reset();
    cpu.regs.msr &= ~PPC::MSR_SF;
    cpu.regs.msr |= PPC::MSR_FP | PPC::MSR_VEC;
    cpu.mem = {&memory, test_memory::read, test_memory::write, test_memory::fetch};
    // Xenia's thread: a stack below the code, the processor control region below that.
    cpu.regs.gpr[1] = START_ADDRESS - 0x100;
    cpu.regs.gpr[13] = START_ADDRESS - 0x10000 - 0x1000;
    for (const auto &[reg, value] : t.in) {
        u64 v{};
        u32 n{};
        if (is_fpr(reg, n)) {
            if (!parse_fpr(value, v)) return {outcome::fail, "cannot read REGISTER_IN " + reg + " " + value};
            cpu.regs.fpr[n] = v;
            continue;
        }
        if (is_vr(reg, n)) {
            if (!parse_vr(value, cpu.regs.vr[n])) return {outcome::fail, "cannot read REGISTER_IN " + reg + " " + value};
            continue;
        }
        if (!parse_value(value, v)) return {outcome::fail, "cannot read REGISTER_IN " + reg + " " + value};
        if (is_gpr(reg, n)) cpu.regs.gpr[n] = v;
        else if (reg == "cr") cpu.regs.set_cr_value(static_cast<u32>(v));
        else return {outcome::fail, "REGISTER_IN names " + reg + ", which the runner does not set"};
    }
    cpu.regs.lr = RETURN_ADDRESS;
    cpu.regs.pc = START_ADDRESS + t.entry;
    u64 steps = 0;
    while (static_cast<u32>(cpu.regs.pc) != RETURN_ADDRESS && !cpu.stopped && steps < STEP_LIMIT) steps += cpu.run(1);
    if (cpu.stopped) {
        const bool unknown = !std::strncmp(cpu.stop_reason, "unknown instruction", 19);
        return {unknown ? outcome::unimplemented : outcome::fail, cpu.stop_reason};
    }
    if (steps >= STEP_LIMIT) return {outcome::fail, "did not return within a million instructions"};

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
            const u8 got = memory.at(address + static_cast<u32>(i));
            if (got != bytes[i]) {
                char line[96];
                std::snprintf(line, sizeof line, "    mem %08x want %02x got %02x\n", address + static_cast<u32>(i), bytes[i], got);
                wrong += line;
            }
        }
    if (!wrong.empty()) return {outcome::fail, wrong + disassembly(t)};
    return {outcome::pass, {}};
}

} // namespace

int main(int argc, char **argv) {
    std::string dir;
    std::string only;
    bool verbose = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!std::strcmp(argv[i], "--verbose")) verbose = true;
        else dir = argv[i];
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
            const result r = run_test(t);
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
    return counts[outcome::fail] ? 1 : 0;
}
