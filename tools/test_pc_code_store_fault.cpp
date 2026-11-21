// Standalone: c++ -std=c++20 -O1 -Iemusyne-lib/src \
//   tools/test_pc_code_store_fault.cpp -o /tmp/test_pc_code_store_fault
// The x86 header's retained-owner fields are selected by this production mode.
#ifndef PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER
#define PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER 1
#endif
#include "../emusyne-lib/src/component/cpu/x86/host_mmu/cpu.h"
#include "../emusyne-lib/src/component/cpu/x86/host_mmu/runs.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

using X86::host_fault::access;

namespace {
int failures;
void expect(bool good, const char *name) {
    if (!good) {
        std::fprintf(stderr, "FAIL pc-code-store-fault: %s\n", name);
        ++failures;
    }
}

struct interrupted : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct fake_cpu {
    std::array<u8, 0x10000> ram{};
    std::array<u32, 16> physical_page{};
    std::array<bool, 16> code_page{};
    std::array<bool, 16> watched_page{};
    std::array<bool, 16> active_page{};
    std::array<u32, 16> source_begin{};
    std::array<u32, 16> source_end{};
    std::vector<std::string> calls;
    access described{};
    bool metadata_available{true};
    bool native_executing{};
    bool second_read_only{};
    u64 committed_exit{};
    bool source_invalidated{};
    u32 write_window_base{0x40000000u};

    fake_cpu() {
        for (u32 n = 0; n < physical_page.size(); ++n) physical_page[n] = n << 12;
        physical_page[0] = 0x2000;
        physical_page[1] = 0x5000; // deliberately noncontiguous across a linear page edge
        physical_page[8] = 0x2000; // second linear alias of the same physical page
        physical_page[9] = 0x5000;
        code_page[2] = true;
        code_page[5] = true;
    }

    void host_mmu_fault_publish_pins(const u64 *, u64, u32, bool, const u64 *) {
        calls.emplace_back("publish-pins");
    }

    bool host_mmu_validation_fault_redirect(u64, u32, bool, u64 &) { return false; }
    void host_mmu_fault_resume_pins() { calls.emplace_back("resume-pins"); }
    bool host_mmu_fault_needs_segment_check(u32) { calls.emplace_back("segment"); return false; }
    bool host_mmu_translate(u32 linear, bool write, u32 &physical) {
        calls.emplace_back("translate:" + std::to_string(linear) + (write ? ":w" : ":r"));
        if (second_read_only && (linear >> 12) == 1) throw interrupted("read-only second page");
        physical = physical_page[linear >> 12] + (linear & 0xfffu);
        return true;
    }

    bool host_mmu_physical_is_code(u32 physical) {
        calls.emplace_back("is-code:" + std::to_string(physical >> 12));
        return code_page[physical >> 12];
    }

    bool host_mmu_fault_memory_access(u64, const u64 *, const u64 *, access &out) {
        calls.emplace_back("metadata");
        if (!metadata_available) return false;
        out = described;
        return true;
    }

    bool host_mmu_write_access_linear(const access &a, u32 fault_linear, u32 &first) {
        calls.emplace_back("linear");
        if (a.address < write_window_base || a.address - write_window_base > 0xffffffffull)
            return false;
        first = static_cast<u32>(a.address - write_window_base);
        return static_cast<u64>(fault_linear) >= first &&
               static_cast<u64>(fault_linear) < static_cast<u64>(first) + a.size;
    }

    const u8 *host_mmu_fault_ram(u32 physical, u32 size) {
        calls.emplace_back("backing:" + std::to_string(physical));
        return static_cast<u64>(physical) + size <= ram.size() ? ram.data() + physical : nullptr;
    }

    bool host_mmu_fault_is_native() const { return native_executing; }
    bool host_mmu_active_source_page(u32 physical) {
        calls.emplace_back("active:" + std::to_string(physical >> 12));
        return active_page[physical >> 12];
    }

    bool host_mmu_active_source_overlap(u32 physical, u32 size) {
        calls.emplace_back("overlap:" + std::to_string(physical));
        const u32 page = physical >> 12;
        return active_page[page] && physical < source_end[page] &&
               static_cast<u64>(physical) + size > source_begin[page];
    }

    void host_mmu_commit_offsource_store(u32 physical, const u8 *bytes, u32 size) {
        calls.emplace_back("commit:" + std::to_string(physical) + ":" +
                           std::to_string(size));
        if (static_cast<u64>(physical) + size > ram.size()) throw interrupted("bad backing");
        std::copy_n(bytes, size, ram.data() + physical);
    }

    bool host_mmu_fault_source_store_resume(u64, const u64 *, u64 &resume) {
        calls.emplace_back("source-continuation");
        resume = committed_exit;
        return committed_exit != 0;
    }

    void host_mmu_commit_source_store(u32 physical, const u8 *bytes, u32 size) {
        calls.emplace_back("source-commit:" + std::to_string(physical));
        host_mmu_commit_offsource_store(physical, bytes, size);
        source_invalidated = true;
    }

    void host_mmu_fault_source_store_committed(u64, const u64 *) {
        calls.emplace_back("source-successor");
    }

    bool host_mmu_release_inactive_code_page(u32 physical) {
        calls.emplace_back("release:" + std::to_string(physical >> 12));
        const u32 page = physical >> 12;
        if (!code_page[page] || active_page[page]) return false;
        code_page[page] = false;
        return true;
    }

    bool host_mmu_cached_translate(u32, bool, u32 &) { return false; }
    bool host_mmu_translation_table(u32, u32 &) { return false; }
    bool host_mmu_begin_code_write(u32 physical) {
        calls.emplace_back("begin:" + std::to_string(physical >> 12));
        code_page[physical >> 12] = false;
        return true;
    }

    void host_mmu_cancel_code_write(u32) { calls.emplace_back("cancel"); }
    [[noreturn]] void host_mmu_bail(bool demote = true) {
        calls.emplace_back(demote ? "bail:checked" : "bail:retry");
        throw interrupted("bail");
    }
};

fake_cpu *current{};

bool has(const fake_cpu &cpu, const std::string &name) {
    for (const auto &call : cpu.calls) if (call == name) return true;
    return false;
}

std::size_t index(const fake_cpu &cpu, const std::string &name) {
    for (std::size_t n = 0; n < cpu.calls.size(); ++n)
        if (cpu.calls[n] == name) return n;
    return cpu.calls.size();
}

void describe(fake_cpu &cpu, u32 linear, u8 size, bool store, bool changed = false) {
    cpu.described = {};
    cpu.described.address = cpu.write_window_base + linear;
    cpu.described.size = size;
    cpu.described.store = store;
    for (u8 n = 0; n < size; ++n) {
        cpu.described.bytes[n] = static_cast<u8>(0x30 + n);
        const u32 at = linear + n;
        const u32 physical = cpu.physical_page[at >> 12] + (at & 0xfffu);
        cpu.ram[physical] = cpu.described.bytes[n];
    }
    if (changed) ++cpu.described.bytes[size - 1];
}

bool run(fake_cpu &cpu, u32 fault_linear, u64 &resume, bool write = true) {
    current = &cpu;
    constexpr u64 host_pc = 0x80001234ull;
    resume = host_pc;
    const X86::host_mmu::memory_layout layout{0x10000u, 0, 0, false, false};
    return X86::host_mmu::repair_fault(cpu, layout, fault_linear, write, nullptr,
                                      host_pc, nullptr, &resume, false);
}
} // namespace

namespace X86::host_mmu {
bool page_table_write_fault(u32 physical) {
    current->calls.emplace_back("page-table");
    current->calls.emplace_back("watch:" + std::to_string(physical >> 12));
    return false;
}

bool context_cache_active() { return false; }
bool track_page_table(u32) { return true; }

bool write_alias_requires_fault(u32 physical) {
    current->calls.emplace_back("is-watched:" + std::to_string(physical >> 12));
    return current->watched_page[physical >> 12];
}

bool map_write_probe_page(u32 linear, u32 physical) {
    current->calls.emplace_back("map-probe:" + std::to_string(linear) + ":" +
                                std::to_string(physical));
    return true;
}

bool map_page(u32 linear, u32 physical, bool write) {
    current->calls.emplace_back("map:" + std::to_string(linear) + ":" +
                                std::to_string(physical) + (write ? ":w" : ":r"));
    return true;
}

bool map_pages(u32 linear, u32 physical, u32 count, bool write) {
    current->calls.emplace_back("map-pages:" + std::to_string(linear) + ":" +
                                std::to_string(physical) + ":" + std::to_string(count) +
                                (write ? ":w" : ":r"));
    return true;
}

void note_bail(bail_kind kind) {
    current->calls.emplace_back("note-bail:" + std::to_string(static_cast<u32>(kind)));
}
} // namespace X86::host_mmu

int main() {
    constexpr u64 next_pc = 0x80001238ull;
    constexpr u64 same_pc = 0x80001234ull;
    {
        const std::array<std::uint32_t, 2> pages{2, 3};
        std::array<std::uint8_t, 4> flags{};
        flags[2] = flags[3] = 4; // read-only projection in the write aperture
        std::vector<std::array<std::uint64_t, 3>> revoked;
        X86::host_mmu::detail::protection_runs(pages.data(), pages.size(), flags.data(),
            [&](std::uint64_t first, std::uint64_t count, std::uint8_t bits) {
                revoked.push_back({first, count, bits});
            });
        expect(revoked.size() == 1 && revoked[0][0] == 2 &&
                   revoked[0][1] == 2 && revoked[0][2] == 4,
               "context revocation includes the read-only write-probe flag");
    }
    for (bool native : {false, true})
    for (bool active : {false, true})
    for (u8 width : {u8{1}, u8{2}, u8{4}, u8{8}}) {
        fake_cpu cpu;
        cpu.native_executing = native;
        cpu.active_page[2] = active;
        cpu.source_begin[2] = 0x2ff0;
        cpu.source_end[2] = 0x3000;
        describe(cpu, 0xff0, width, true);
        u64 resume{};
        expect(run(cpu, 0xff0, resume) && resume == next_pc,
               "unchanged scalar store skips exact host instruction");
        expect(!has(cpu, "page-table") && !has(cpu, "release:2") &&
                   !has(cpu, "begin:2") && !has(cpu, "bail:retry") &&
                   !has(cpu, "active:2") && !has(cpu, "source-continuation"),
               "unchanged active or inactive store keeps protection without classification or handoff");
        expect(index(cpu, "translate:4080:w") < index(cpu, "backing:12272"),
               "write translation precedes backing comparison");
    }
    {
        fake_cpu cpu;
        describe(cpu, 0xffd, 8, true);
        u64 resume{};
        expect(run(cpu, 0xffd, resume) && resume == next_pc,
               "unchanged store crosses discontiguous physical pages");
        expect(index(cpu, "translate:4096:w") < index(cpu, "resume-pins") &&
                   index(cpu, "backing:20480") < index(cpu, "resume-pins"),
               "both pages validated before successful store skip");
        expect(has(cpu, "backing:12285") && has(cpu, "backing:20480"),
               "comparison uses both physical targets");
    }
    {
        fake_cpu cpu;
        describe(cpu, 0xffd, 8, true, true);
        cpu.active_page[2] = cpu.active_page[5] = true;
        cpu.source_begin[2] = 0x2ff0; cpu.source_end[2] = 0x3000;
        cpu.source_begin[5] = 0x5010; cpu.source_end[5] = 0x5020;
        cpu.second_read_only = true;
        cpu.committed_exit = 0x80002000;
        const auto original_ram = cpu.ram;
        u64 resume{};
        bool threw = false;
        try { (void)run(cpu, 0xffd, resume); }
        catch (const interrupted &error) { threw = std::string(error.what()) == "read-only second page"; }
        expect(threw && resume == same_pc, "read-only second page faults before skip");
        expect(has(cpu, "translate:4096:w") && !has(cpu, "release:2") &&
                   !has(cpu, "page-table") && !has(cpu, "commit:12285:3") &&
                   cpu.ram == original_ram, "second-page fault precedes mutation");
    }
    {
        fake_cpu cpu;
        describe(cpu, 0x8ffdu, 8, true);
        u64 resume{};
        expect(run(cpu, 0x8ffdu, resume) && resume == next_pc &&
                   has(cpu, "backing:12285") && has(cpu, "backing:20480"),
               "second virtual alias resolves identical physical bytes");
    }
    {
        fake_cpu cpu;
        describe(cpu, 0xff0, 4, true, true);
        cpu.native_executing = true;
        u64 resume{};
        expect(run(cpu, 0xff0, resume) && resume == same_pc,
               "changed inactive-code-page store retries same host instruction");
        expect(index(cpu, "release:2") < index(cpu, "map-pages:0:8192:1:w") &&
                   !has(cpu, "begin:2") && !has(cpu, "bail:retry"),
               "inactive code retired before writable mapping without native handoff");
    }
    {
        fake_cpu cpu;
        describe(cpu, 0xff0, 4, true, true);
        cpu.native_executing = true;
        cpu.active_page[2] = true;
        cpu.source_begin[2] = 0x2000;
        cpu.source_end[2] = 0x2010;
        u64 resume{};
        expect(run(cpu, 0xff0, resume) && resume == next_pc &&
                   cpu.ram[0x2ff3] == cpu.described.bytes[3] && cpu.code_page[2],
               "changed active-page off-source store commits and skips host instruction");
        expect(has(cpu, "watch:2") && has(cpu, "commit:12272:4") &&
                   index(cpu, "watch:2") < index(cpu, "commit:12272:4") &&
                   !has(cpu, "begin:2") && !has(cpu, "release:2") &&
                   !has(cpu, "bail:retry"),
               "off-source store retains code protection and releases watcher first");
    }
    {
        fake_cpu cpu;
        describe(cpu, 0xffd, 8, true, true);
        cpu.described.bytes[0]++;
        cpu.active_page[2] = cpu.active_page[5] = true;
        cpu.source_begin[2] = 0x2000; cpu.source_end[2] = 0x2010;
        cpu.source_begin[5] = 0x5010; cpu.source_end[5] = 0x5020;
        u64 resume{};
        expect(run(cpu, 0xffd, resume) && resume == next_pc &&
                   cpu.ram[0x2ffd] == cpu.described.bytes[0] &&
                   cpu.ram[0x5004] == cpu.described.bytes[7] &&
                   cpu.code_page[2] && cpu.code_page[5],
               "changed discontiguous cross-page off-source store commits both parts");
        expect(index(cpu, "watch:2") < index(cpu, "commit:12285:3") &&
                   index(cpu, "watch:5") < index(cpu, "commit:12285:3") &&
                   index(cpu, "watch:2") < index(cpu, "commit:20480:5") &&
                   index(cpu, "watch:5") < index(cpu, "commit:20480:5") &&
                   !has(cpu, "begin:2") && !has(cpu, "begin:5"),
               "both table/fetch watchers retire before either backing write");
    }
    {
        fake_cpu cpu;
        describe(cpu, 0xff0, 4, true, true);
        cpu.active_page[2] = true;
        cpu.source_begin[2] = 0x2ff0;
        cpu.source_end[2] = 0x2ff4;
        const auto original_ram = cpu.ram;
        u64 resume{};
        bool threw = false;
        bool repaired = false;
        try { repaired = run(cpu, 0xff0, resume); }
        catch (const interrupted &) { threw = true; }
#if defined(__aarch64__)
        expect(!threw && !repaired && resume == same_pc && cpu.ram == original_ram &&
                   cpu.code_page[2] && !has(cpu, "page-table") && !has(cpu, "begin:2"),
               "missing committed continuation never mutates or replays source write");
#else
        expect(threw && resume == same_pc && !has(cpu, "release:2") &&
                   has(cpu, "begin:2") && has(cpu, "bail:retry") &&
                   !has(cpu, "commit:12272:4") && cpu.ram == original_ram,
               "changed active-source store keeps exact CI retry fallback");
#endif
    }
#if defined(__aarch64__)
    for (bool continuation_available : {false, true}) {
        fake_cpu cpu;
        describe(cpu, 0xff0, 4, true, true);
        cpu.native_executing = true;
        cpu.active_page[2] = true;
        cpu.source_begin[2] = 0x2ff0;
        cpu.source_end[2] = 0x2ff4;
        if (continuation_available) cpu.committed_exit = 0x80002000;
        const auto original_ram = cpu.ram;
        u64 resume{};
        bool handed_off = false;
        try { (void)run(cpu, 0xff0, resume); }
        catch (const interrupted &error) { handed_off = std::string(error.what()) == "bail"; }
        expect(handed_off && resume == same_pc && cpu.ram == original_ram &&
                   cpu.code_page[2] && !cpu.source_invalidated &&
                   has(cpu, "bail:retry") && !has(cpu, "source-continuation") &&
                   !has(cpu, "page-table") && !has(cpu, "source-commit:12272"),
               "native active-source store hands off before commit regardless of CI continuation availability");
    }
#endif
    {
        fake_cpu cpu;
        describe(cpu, 0xffd, 8, false);
        cpu.active_page[2] = true;
        cpu.source_begin[2] = 0x2ff0; cpu.source_end[2] = 0x3000;
        u64 resume{};
        expect(run(cpu, 0xffd, resume) && resume == same_pc,
               "write-intent load resumes at exact host load");
        expect(index(cpu, "translate:4096:w") < index(cpu, "map-probe:0:8192") &&
                   has(cpu, "map-probe:0:8192") && has(cpu, "map-probe:4096:20480") &&
                   !has(cpu, "page-table") && !has(cpu, "begin:2") &&
                   cpu.code_page[2] && cpu.code_page[5],
               "discontiguous protected pages map read-only after complete write proof");
        cpu.calls.clear();
        cpu.described.store = true;
        cpu.described.bytes[0]++;
        cpu.committed_exit = 0x80002000;
        expect(run(cpu, 0xffd, resume) && resume == cpu.committed_exit &&
                   has(cpu, "source-commit:12285") && !has(cpu, "map-probe:0:8192"),
               "subsequent protected store takes exact committed continuation");
    }
    {
        fake_cpu cpu;
        describe(cpu, 0xffd, 8, false);
        cpu.second_read_only = true;
        const auto original_ram = cpu.ram;
        u64 resume{};
        bool threw = false;
        try { (void)run(cpu, 0xffd, resume); }
        catch (const interrupted &error) { threw = std::string(error.what()) == "read-only second page"; }
        expect(threw && resume == same_pc && cpu.ram == original_ram &&
                   !has(cpu, "map-probe:0:8192") && !has(cpu, "map:0:8192:w") &&
                   !has(cpu, "page-table") && !has(cpu, "begin:2"),
               "denied second write page mutates no data or host aliases");
    }
    {
        fake_cpu cpu;
        describe(cpu, 0xff0, 4, false);
        cpu.watched_page[2] = true;
        cpu.code_page[2] = false;
        u64 resume{};
        expect(run(cpu, 0xff0, resume) && resume == same_pc &&
                   has(cpu, "map-probe:0:8192") && !has(cpu, "page-table"),
               "write-intent read retains table/fetch watch until actual store");
    }
    {
        fake_cpu cpu;
        describe(cpu, 0xff0, 4, true);
        cpu.metadata_available = false;
        u64 resume{};
        bool threw = false;
        bool repaired = false;
        try { repaired = run(cpu, 0xff0, resume); }
        catch (const interrupted &) { threw = true; }
#if defined(__aarch64__)
        expect(!threw && !repaired && resume == same_pc && cpu.code_page[2] &&
                   !has(cpu, "release:2") && !has(cpu, "begin:2") &&
                   !has(cpu, "page-table"),
               "missing metadata leaves code protected and rejects repair");
#else
        expect(threw && resume == same_pc && !has(cpu, "release:2") &&
                   has(cpu, "begin:2"), "unsupported metadata cannot skip host store");
#endif
    }

    for (u64 continuation : {next_pc, u64{0x80002000}}) {
        fake_cpu cpu;
        describe(cpu, 0xffd, 8, true, true);
        cpu.described.bytes[0]++;
        cpu.active_page[2] = true;
        cpu.source_begin[2] = 0x2ff0; cpu.source_end[2] = 0x3000;
        cpu.committed_exit = continuation;
        u64 resume{};
        expect(run(cpu, 0xffd, resume) && resume == continuation &&
                   cpu.ram[0x2ffd] == cpu.described.bytes[0] &&
                   cpu.ram[0x5004] == cpu.described.bytes[7] &&
                   cpu.source_invalidated && cpu.code_page[2] && cpu.code_page[5],
               "active-source store commits once and selects described continuation");
        expect(has(cpu, "source-successor") &&
                   index(cpu, "source-continuation") < index(cpu, "watch:2") &&
                   index(cpu, "watch:5") < index(cpu, "source-commit:12285") &&
                   index(cpu, "source-commit:20480") < index(cpu, "source-successor") &&
                   !has(cpu, "begin:2") && !has(cpu, "bail:retry"),
               "source continuation proved before watched pages mutate");
    }

    if (!failures) std::puts("pc-code-store-fault: PASS");
    return failures ? 1 : 0;
}
