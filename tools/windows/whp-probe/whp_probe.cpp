#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <WinHvPlatform.h>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>
#include <intrin.h>

static void check(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s (Win32=%lu)\n", what, GetLastError()); std::exit(1); }
}

static void hr(HRESULT result, const char* what) {
    if (FAILED(result)) { std::fprintf(stderr, "FAIL: %s HRESULT=0x%08lx\n", what, (unsigned long)result); std::exit(1); }
}

static uint64_t ticks() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static double frequency;

struct Header {
    uint64_t magic, entry, fault, fatal, faultBench, remapBench, cr3Bench, exitBench, emptyBench;
};
struct Results {
    uint64_t status, faults, unexpected, lastAddress, lastError, failure, reserved, edges, fpBits;
};
struct Vm {
    WHV_PARTITION_HANDLE partition = nullptr;
    unsigned char* ram = nullptr;
    bool vp = false;
    ~Vm() {
        if (vp) WHvDeleteVirtualProcessor(partition, 0);
        if (partition) WHvDeletePartition(partition);
        if (ram) VirtualFree(ram, 0, MEM_RELEASE);
    }

    void scalar(WHV_REGISTER_NAME name, uint64_t v) {
        WHV_REGISTER_VALUE value{}; value.Reg64 = v;
        hr(WHvSetVirtualProcessorRegisters(partition, 0, &name, 1, &value), "set scalar register");
    }

    void segment(WHV_REGISTER_NAME name, uint64_t base, uint32_t limit, uint16_t sel, uint16_t attr) {
        WHV_REGISTER_VALUE v{};
        v.Segment.Base = base; v.Segment.Limit = limit;
        v.Segment.Selector = sel; v.Segment.Attributes = attr;
        hr(WHvSetVirtualProcessorRegisters(partition, 0, &name, 1, &v), "set segment register");
    }

    void table(WHV_REGISTER_NAME name, uint64_t base, uint16_t limit) {
        WHV_REGISTER_VALUE v{}; v.Table.Base = base; v.Table.Limit = limit;
        hr(WHvSetVirtualProcessorRegisters(partition, 0, &name, 1, &v), "set descriptor table");
    }

    void enterAt(uint64_t rip, uint64_t count = 1) {
        WHV_REGISTER_NAME names[] = {WHvX64RegisterRip, WHvX64RegisterRcx, WHvX64RegisterRsp, WHvX64RegisterRflags};
        WHV_REGISTER_VALUE values[4]{};
        values[0].Reg64 = rip; values[1].Reg64 = count;
        values[2].Reg64 = 0x80000; values[3].Reg64 = 2;
        hr(WHvSetVirtualProcessorRegisters(partition, 0, names, 4, values), "set entry registers");
    }

    void run() {
        WHV_RUN_VP_EXIT_CONTEXT out{};
        hr(WHvRunVirtualProcessor(partition, 0, &out, sizeof(out)), "run VP");
        auto* r = reinterpret_cast<Results*>(ram + 0x5000);
        if (out.ExitReason != WHvRunVpExitReasonX64Halt || r->status == 0xbad || r->status == 0xdead) {
            std::fprintf(stderr, "Exit=0x%x RIP=0x%llx status=0x%llx failure=%llu faults=%llu unexpected=%llu CR2=0x%llx error=0x%llx\n",
                unsigned(out.ExitReason), out.VpContext.Rip, r->status, r->failure,
                r->faults, r->unexpected, r->lastAddress, r->lastError);
            std::exit(1);
        }
    }
};

// A hung resident program is cancellable without killing or elevating the process.
struct Watchdog {
    Vm& vm;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> deadline{0};
    std::thread worker;
    explicit Watchdog(Vm& v): vm(v), worker([this] {
        while (!stop.load()) {
            const auto d = deadline.load();
            if (d && GetTickCount64() > d) {
                WHvCancelRunVirtualProcessor(vm.partition, 0, 0);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }) {}
    void arm() { deadline.store(GetTickCount64() + 10000); }
    void disarm() { deadline.store(0); }
    ~Watchdog() { stop.store(true); worker.join(); }
};

#pragma pack(push, 1)
struct Gate { uint16_t lo, selector; uint8_t ist, attr; uint16_t mid; uint32_t hi, zero; };
#pragma pack(pop)
static void gate(unsigned char* ram, unsigned vector, uint64_t address) {
    Gate g{uint16_t(address), 8, 1, 0x8e, uint16_t(address >> 16), uint32_t(address >> 32), 0};
    std::memcpy(ram + 0x6000 + vector * 16, &g, sizeof(g));
}

template<class F>
static double measure(const char* name, unsigned count, F body) {
    std::vector<double> samples;
    for (unsigned repeat = 0; repeat != 7; ++repeat) {
        const auto start = ticks(); body();
        const double ns = (ticks() - start) * 1e9 / frequency / count;
        samples.push_back(ns);
    }
    std::sort(samples.begin(), samples.end());
    std::printf("TIMING %-32s median=%10.1f ns/op min=%10.1f max=%10.1f samples=7 ops/sample=%u\n",
        name, samples[3], samples[0], samples[6], count);
    return samples[3];
}

static void* faultPage = nullptr;
static volatile LONG hostFaults = 0;
static LONG CALLBACK hostFaultHandler(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        e->ExceptionRecord->NumberParameters < 2 ||
        e->ExceptionRecord->ExceptionInformation[0] != 0 ||
        e->ExceptionRecord->ExceptionInformation[1] != reinterpret_cast<ULONG_PTR>(faultPage))
        return EXCEPTION_CONTINUE_SEARCH;
    DWORD old;
    if (!VirtualProtect(faultPage, 4096, PAGE_READWRITE, &old)) return EXCEPTION_CONTINUE_SEARCH;
    ++hostFaults;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void hostBenchmarks() {
    // PAGE_NOACCESS fault-and-restart comparison includes disabling the page,
    // Windows exception delivery, VEH, VirtualProtect, and the restarted load.
    faultPage = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    check(faultPage != nullptr, "allocate process fault page");
    *static_cast<uint32_t*>(faultPage) = 0xabcdef01;
    void* veh = AddVectoredExceptionHandler(1, hostFaultHandler);
    check(veh != nullptr, "install process fault handler");
    measure("process_fault_protect_restart", 10000, [] {
        for (unsigned i = 0; i != 10000; ++i) {
            DWORD old;
            check(VirtualProtect(faultPage, 4096, PAGE_NOACCESS, &old) != 0, "arm process fault");
            check(*static_cast<volatile uint32_t*>(faultPage) == 0xabcdef01, "process restarted load");
        }
    });
    check(hostFaults == 70000, "exact process fault count");
    check(RemoveVectoredExceptionHandler(veh) != 0, "remove process handler");
    VirtualFree(faultPage, 0, MEM_RELEASE); faultPage = nullptr;
    std::printf("PASS process local comparison: %ld recovered faults\n", hostFaults);

    // Modern Windows supports 4 KiB aliases via placeholder replacement despite
    // the default 64 KiB allocation granularity. Exercise non-64KiB VA and offset.
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 8192, nullptr);
    check(section != nullptr, "create process alias backing");
    auto* init = static_cast<uint32_t*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 8192));
    check(init != nullptr, "initialize alias backing");
    init[0] = 0xabcdef01; init[1024] = 0xface1234;
    UnmapViewOfFile(init);
    auto* reserved = static_cast<unsigned char*>(VirtualAlloc2(GetCurrentProcess(), nullptr, 65536,
        MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    check(reserved != nullptr, "reserve placeholders");
    check(VirtualFree(reserved, 4096, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != 0, "split first placeholder");
    check(VirtualFree(reserved + 4096, 4096, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != 0, "split second placeholder");
    void* alias = MapViewOfFile3(section, GetCurrentProcess(), reserved + 4096, 4096, 4096,
        MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
    check(alias == reserved + 4096, "non-64KiB alias at non-64KiB offset");
    check(*static_cast<volatile uint32_t*>(alias) == 0xface1234, "non-64KiB alias contents");

    measure("process_4k_placeholder_remap", 20000, [&] {
        for (unsigned i = 0; i != 10000; ++i) {
            for (unsigned page = 0; page != 2; ++page) {
                void* view = MapViewOfFile3(section, GetCurrentProcess(), reserved, page * 4096, 4096,
                    MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
                check(view == reserved, "replace placeholder");
                check(*static_cast<volatile uint32_t*>(view) == (page ? 0xface1234u : 0xabcdef01u), "remapped data");
                check(UnmapViewOfFile2(GetCurrentProcess(), view, MEM_PRESERVE_PLACEHOLDER) != 0, "preserve placeholder");
            }
        }
    });
    // Verify shared writes, not only matching initial contents.
    auto* view = static_cast<volatile uint32_t*>(MapViewOfFile3(section, GetCurrentProcess(), reserved, 4096, 4096,
        MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0));
    check(view != nullptr, "map shared alias");
    *view = 0x76543210;
    check(*static_cast<volatile uint32_t*>(alias) == 0x76543210, "process aliases share storage");
    check(UnmapViewOfFile2(GetCurrentProcess(), reserved, MEM_PRESERVE_PLACEHOLDER) != 0, "release first alias");
    check(UnmapViewOfFile2(GetCurrentProcess(), alias, MEM_PRESERVE_PLACEHOLDER) != 0, "release second alias");
    check(VirtualFree(reserved, 0, MEM_RELEASE) != 0, "free first placeholder");
    check(VirtualFree(reserved + 4096, 0, MEM_RELEASE) != 0, "free second placeholder");
    check(VirtualFree(reserved + 8192, 0, MEM_RELEASE) != 0, "free remaining placeholder");
    CloseHandle(section);
    std::puts("PASS process 4 KiB aliases and remapping");
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    check(argc == 2, "usage: whp-probe.exe resident.bin");
    HANDLE token;
    check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) != 0, "query process token");
    TOKEN_ELEVATION elevation{}; DWORD got;
    check(GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &got) != 0, "query elevation");
    CloseHandle(token);
    std::printf("Process elevated: %s\n", elevation.TokenIsElevated ? "YES" : "NO");
    check(!elevation.TokenIsElevated, "experiment must run unelevated");
    int cpu[4]; char brand[49]{};
    __cpuid(cpu, 0x80000000);
    if (unsigned(cpu[0]) >= 0x80000004u) {
        for (unsigned i = 0; i != 3; ++i) {
            __cpuid(cpu, 0x80000002u + i);
            std::memcpy(brand + i * 16, cpu, 16);
        }
    }
    std::printf("CPU: %s\n", brand);
    SYSTEM_INFO sys; GetNativeSystemInfo(&sys);
    std::printf("Host page size=%lu allocation granularity=%lu processors=%lu\n",
        sys.dwPageSize, sys.dwAllocationGranularity, sys.dwNumberOfProcessors);
    check(sys.dwPageSize == 4096, "4 KiB host pages");
    LARGE_INTEGER freq; QueryPerformanceFrequency(&freq); frequency = double(freq.QuadPart);
    BOOL present = FALSE;
    hr(WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &present, sizeof(present), nullptr), "WHP capability");
    check(present != FALSE, "hypervisor already active (probe never enables it)");

    Vm vm;
    hr(WHvCreatePartition(&vm.partition), "create partition unelevated");
    UINT32 count = 1;
    hr(WHvSetPartitionProperty(vm.partition, WHvPartitionPropertyCodeProcessorCount, &count, sizeof(count)), "one VP");
    // Do not intercept #PF: the resident IDT handles it. Host run must return only
    // at the explicit HLT, proving no user-mode host intervention on these faults.
    WHV_EXTENDED_VM_EXITS exits{};
    hr(WHvSetPartitionProperty(vm.partition, WHvPartitionPropertyCodeExtendedVmExits, &exits, sizeof(exits)), "local exceptions");
    hr(WHvSetupPartition(vm.partition), "setup partition");
    hr(WHvCreateVirtualProcessor(vm.partition, 0, 0), "create VP"); vm.vp = true;
    constexpr size_t ramSize = 8 * 1024 * 1024;
    vm.ram = static_cast<unsigned char*>(VirtualAlloc(nullptr, ramSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    check(vm.ram != nullptr, "allocate resident backing");
    hr(WHvMapGpaRange(vm.partition, vm.ram, 0, ramSize,
        WHV_MAP_GPA_RANGE_FLAGS(WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute)), "map resident backing");

    FILE* f = nullptr;
    check(fopen_s(&f, argv[1], "rb") == 0 && f, "open resident binary");
    const size_t bytes = fread(vm.ram + 0x10000, 1, 0x10000, f);
    check(bytes >= sizeof(Header) && bytes < 0x10000 && !ferror(f) && feof(f), "read bounded resident binary");
    fclose(f);
    Header h; std::memcpy(&h, vm.ram + 0x10000, sizeof(h));
    check(h.magic == 0x45594e5355504857ull, "resident header magic");
    const uint64_t entries[] = {h.entry,h.fault,h.fatal,h.faultBench,h.remapBench,h.cr3Bench,h.exitBench,h.emptyBench};
    for (auto entry : entries) check(entry >= 0x10000 + sizeof(h) && entry < 0x10000 + bytes, "resident entry bounds");

    auto q = [&](size_t address) -> uint64_t& { return *reinterpret_cast<uint64_t*>(vm.ram + address); };
    q(0x1000) = 0x2003; q(0x2000) = 0x3003; q(0x3000) = 0x4003;
    for (unsigned i = 0; i != 512; ++i) q(0x4000 + i * 8) = uint64_t(i) * 4096 | 3;
    q(0x4000 + 256*8) = 0x180003;
    q(0x4000 + 257*8) = 0x180003;
    q(0x4000 + 258*8) = 0;
    q(0x4000 + 259*8) = 0x182001;
    q(0x2000 + 3*8) = 0xb003;
    q(0xb000 + 511*8) = 0xc003;
    q(0xc000 + 511*8) = 0x183003;
    *reinterpret_cast<uint32_t*>(vm.ram + 0x180000) = 0x12345678;
    *reinterpret_cast<uint32_t*>(vm.ram + 0x181000) = 0xabcdef01;
    q(0x7008) = 0x00af9b000000ffffull;
    q(0x7010) = 0x00cf93000000ffffull;
    // TSS descriptor: base 0x8000, limit 103, available 64-bit TSS. Cached TR busy.
    q(0x7018) = 0x0000890080000067ull;
    q(0x7020) = 0;
    q(0x8000 + 36) = 0x90000; // TSS.IST1; intentionally unaligned field.
    for (unsigned i = 0; i != 256; ++i) gate(vm.ram, i, h.fatal);
    gate(vm.ram, 14, h.fault);

    vm.scalar(WHvX64RegisterCr0, 0x80010033);
    vm.scalar(WHvX64RegisterCr3, 0x1000);
    vm.scalar(WHvX64RegisterCr4, 0x620);
    vm.scalar(WHvX64RegisterEfer, 0xd00);
    vm.segment(WHvX64RegisterCs, 0, 0xffffffff, 8, 0xa09b);
    for (auto name : {WHvX64RegisterDs, WHvX64RegisterEs, WHvX64RegisterSs, WHvX64RegisterFs, WHvX64RegisterGs})
        vm.segment(name, 0, 0xffffffff, 16, 0xc093);
    vm.segment(WHvX64RegisterTr, 0x8000, 103, 24, 0x8b);
    vm.table(WHvX64RegisterGdtr, 0x7000, 39);
    vm.table(WHvX64RegisterIdtr, 0x6000, 4095);

    Watchdog watchdog(vm);
    vm.enterAt(h.entry);
    watchdog.arm(); vm.run(); watchdog.disarm();
    auto* result = reinterpret_cast<Results*>(vm.ram + 0x5000);
    check(result->status == 0x600d && result->faults == 6 && !result->unexpected &&
        result->edges == 2 && result->fpBits == 0x3ff0000000000000ull, "resident correctness");
    std::puts("PASS unelevated long-mode runtime; 4 KiB alias; local fill/write/4GiB-edge faults;");
    std::puts("PASS cross-page load/RMW restart and 4 GiB split-store non-commit");
    std::puts("PASS pinned GPRs, carry, x87, XMM, separate runtime/guest stacks; one host HLT exit");

    constexpr unsigned iterations = 100000;
    auto bench = [&](const char* name, uint64_t entry, unsigned operations) {
        watchdog.arm();
        double ns = measure(name, operations, [&] { vm.enterAt(entry, iterations); vm.run(); });
        watchdog.disarm();
        return ns;
    };
    bench("resident_empty_loop", h.emptyBench, iterations);
    const auto before = result->faults;
    bench("resident_fault_invlpg_restart", h.faultBench, iterations);
    check(result->faults - before == 7ull * iterations && !result->unexpected, "exact resident benchmark fault count");
    bench("resident_4k_pte_invlpg_remap", h.remapBench, iterations*2);
    bench("resident_cr3_reload", h.cr3Bench, iterations);
    watchdog.arm();
    measure("host_setregs_run_hlt_roundtrip", 10000, [&] {
        for (unsigned i = 0; i != 10000; ++i) { vm.enterAt(h.exitBench); vm.run(); }
    });
    watchdog.disarm();
    hostBenchmarks();
    std::printf("PASS all feasibility checks; resident recovered faults=%llu; no PC guest boot tested\n", result->faults);
    return 0;
}
