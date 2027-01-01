// The Xbox 360 at EL1 (2026-12-01). The machine's CPU thread runs inside the vCPU. The PowerPC
// binding of the host memory layer (component/cpu/ppc/host_mmu) keeps its windows and dispatch
// aperture here: prepare gives it a window reserver bounded by stage 1's address bits, install gives
// it the mapping verbs (x86_resident's, over this host's), and a fault in a window goes to it. A
// fault nobody owns stops with where it happened.
#include "x360_el1.h"
#include "el1_host.h"
#include "pc_window_reservation.h"
#include "x86_resident.h"
#include "../thread_placement.h"

#if defined(__APPLE__) && defined(__aarch64__)
#define X360_EL1_BOARD 1
#include "el1_code_memory.h"
#include "el1_heap_memory.h"
#include "el1_identity_memory.h"
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#include <mach/mach_vm.h>
#include <pthread/qos.h>
#elif defined(EMUSYNE_HAS_WHP)
#define X360_EL1_BOARD 1
#include "../whp/whp_code_memory.h"
#include "../whp/whp_heap_memory.h"
#include "../whp/whp_runtime.h"
#include "helpers/host_memory/win32.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// The linker's symbol at this image's start (its DOS header).
extern "C" const IMAGE_DOS_HEADER __ImageBase;
#elif defined(EMUSYNE_HAS_KVM)
#define X360_EL1_BOARD 1
#include "../kvm/kvm_code_memory.h"
#include "../kvm/kvm_runtime.h"
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
// The linker's symbols at this image's start and end.
extern "C" const char __executable_start, _end;
#endif

#if defined(X360_EL1_BOARD)
#include "helpers/test_env.h"
#include "helpers/window_segment.h"
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <algorithm>
#include <chrono>
#include <string>
#include <thread>
#include <span>
#include <vector>
#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "component/timing/dynamic_host.h"
#include "system/xbox360/xbox360.h"
#include "system/xbox360/xbox360_bus.h"
#include "helpers/cpu_workers.h"
#include "helpers/host_debug.h"
#include "helpers/mir_code_allocator.h"
#include "helpers/jit_guards.h"
#include <atomic>
#include <chrono>
#include <thread>

namespace el1 {
#if defined(EMUSYNE_HAS_WHP) && !defined(__APPLE__)
// WHP's heap arena and code pool, under the names this board uses; WHP maps the process's own
// modules at its first entry (el1::enter), so there is no start-up capture here.
namespace heap_memory {
inline bool initialize() { return whp::heap_memory::initialize(); }
inline bool register_current_allocations() { return whp::register_allocations_while_running(); }
}
namespace code_memory {
// The partition first: the pool is mapped into it (el1_host.cpp's prepare_runtime, in this order).
inline bool initialize() { return whp::initialize() && whp::code_memory::initialize(); }
inline MIR_code_alloc *allocator() { return whp::code_memory::allocator(); }
inline bool contains(uintptr_t address, size_t bytes) { return whp::code_memory::contains(address, bytes); }
}
namespace identity_memory {
inline bool capture_startup() { return true; }
inline void audit(const char *) {}
}
#elif defined(EMUSYNE_HAS_KVM)
// KVM's VM has the process's memory at its own addresses, each page filled as the VM first touches it: nothing to register.
namespace heap_memory {
inline bool initialize() { return kvm::initialize(); }
inline bool register_current_allocations() { return true; }
}
namespace code_memory {
inline bool initialize() { return kvm::initialize() && kvm::code_memory::initialize(); }
inline MIR_code_alloc *allocator() { return kvm::code_memory::allocator(); }
inline bool contains(uintptr_t address, size_t bytes) { return kvm::code_memory::contains(address, bytes); }
}
namespace identity_memory {
inline bool capture_startup() { return true; }
inline void audit(const char *) {}
}
#endif
namespace {
// The host's per-thread and diagnostic pieces: macOS's, Linux's, else Windows'.
#if defined(__APPLE__)
const char *symbol_name(uint64_t pc) {
    Dl_info info{};
    return dladdr(reinterpret_cast<void *>(pc), &info) && info.dli_sname ? info.dli_sname : nullptr;
}
void name_this_thread(const char *name) { pthread_setname_np(name); }
void guest_thread_class(bool efficiency) {
    pthread_set_qos_class_self_np(efficiency ? QOS_CLASS_UTILITY : QOS_CLASS_USER_INTERACTIVE, 0);
}
// A worker's sleep until a wake or its timer: WFI, which the runtime takes as a sleep.
inline void idle_until_woken() { __asm__ volatile("wfi" ::: "memory"); }
#elif defined(EMUSYNE_HAS_KVM)
const char *symbol_name(uint64_t pc) {
    Dl_info info{};
    return dladdr(reinterpret_cast<void *>(pc), &info) && info.dli_sname ? info.dli_sname : nullptr;
}
void name_this_thread(const char *name) {
    char kept[16]; // (with its end: all Linux takes)
    std::snprintf(kept, sizeof kept, "%s", name);
    pthread_setname_np(pthread_self(), kept);
}
void guest_thread_class(bool) {} // (Linux gives an ordinary process none to ask for)
inline void idle_until_woken() { wait_for_wake(); }
#else
// Windows keeps no symbol table for a process's own code at run time: a module's name and the offset in it
// (llvm-symbolizer names an offset in this image: --adjust-vma or the image base 0x140000000 added). Called from a
// host thread only (the profile's printer).
const char *symbol_name(uint64_t pc) {
    static thread_local char name[96];
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(pc), &module))
        return nullptr;
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(module, path, MAX_PATH);
    const wchar_t *base = std::wcsrchr(path, L'\\') ? std::wcsrchr(path, L'\\') + 1 : path;
    char narrow[48]{};
    for (size_t i = 0; i + 1 < sizeof narrow && base[i]; ++i) narrow[i] = static_cast<char>(base[i]);
    std::snprintf(name, sizeof name, "%s+%llx", narrow,
                  static_cast<unsigned long long>(pc - reinterpret_cast<uint64_t>(module)));
    return name;
}
void name_this_thread(const char *name) {
    wchar_t wide[64]{};
    for (size_t i = 0; i + 1 < std::size(wide) && name[i]; ++i) wide[i] = static_cast<unsigned char>(name[i]);
    SetThreadDescription(GetCurrentThread(), wide);
}
void guest_thread_class(bool) { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL); }
// A host wait until a wake or the vCPU's deadline (the WHP runtime has no sleep instruction it takes as one).
inline void idle_until_woken() { wait_for_wake(); }
#endif
// A fault being handled, one per vCPU: the fault arrives on the faulting vCPU's own thread, and
// several may be handled at once (the 360's threads on vCPUs of their own).
struct pending_fault {
    fault_context context{};
    uint64_t address{};
    uint64_t syndrome{};
};
constexpr unsigned MAX_VCPUS = 16;
struct adapter {
    std::array<pending_fault, MAX_VCPUS> pending{};
    jsm_system *machine{};
    pending_fault &mine() {
        const unsigned v = current_vcpu();
        return pending[v < MAX_VCPUS ? v : 0];
    }
} state;

// The layer's mapping verbs: x86_resident's generic ones over this host's, except the aperture's
// private slot pages. Those are 8 KB here (a slot per 4-byte instruction), where x86_resident's
// alias pool holds 32 KB ones, so this adapter keeps a pool of its own for them.
using el1::x86_resident::file_span;
using el1::x86_resident::alias_span;
constexpr size_t slot_page_bytes = 8192;
constexpr size_t slot_page_capacity = 4096;
struct mapping_state {
    std::vector<file_span> files;
    bool add_file(const file_span &f) {
        files.push_back(f);
        return true;
    }
    std::span<const file_span> file_list() const { return files; }
    // x86_resident's own 32 KB alias pool: never used by this binding, so it is empty.
    uint8_t *alias_pool{};
    std::array<alias_span, x86_resident::alias_capacity> aliases{};
    size_t aliases_used{};
    std::array<uint16_t, x86_resident::alias_capacity> free_slots{};
    size_t free_count{};
    // The 8 KB slot pages: address -> slot.
    uint8_t *slot_pool{};
    std::map<uint64_t, uint16_t> slot_pages;
    std::vector<uint16_t> free_slot_pages;
} mapping;

#if defined(EMUSYNE_HAS_KVM)
// Wherever Linux puts it, which is inside the VM's 47 bits: names only, the VM's own page tables map the window.
void *reserve_window_here(size_t bytes) {
    void *const at = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (at == MAP_FAILED) std::fprintf(stderr, "[el1-x360] cannot reserve a %zu-byte window (%s)\n", bytes, std::strerror(errno));
    return at;
}
#else
void *reserve_window_here(size_t bytes) {
    // As hvf/pc_el1.cpp reserves: inside stage 1's addresses, above the system's 64-448 GB region,
    // never over anything.
    const unsigned va_bits = stage1_va_bits();
    if (!va_bits) return MAP_FAILED;
    const uint64_t ceiling = 1ull << va_bits;
    constexpr uint64_t floor = 16ull << 30;
    static uint64_t cursor = floor;
    uint64_t chosen{};
#if defined(__APPLE__)
    kern_return_t map_error = KERN_SUCCESS;
    const auto query_region = [](uint64_t address) -> window_reservation::region {
        mach_vm_address_t next = address;
        mach_vm_size_t size{};
        uint32_t depth = 0;
        vm_region_submap_short_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        kern_return_t query;
        do {
            next = address;
            count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
            query = mach_vm_region_recurse(mach_task_self(), &next, &size, &depth,
                reinterpret_cast<vm_region_recurse_info_t>(&info), &count);
            if (query == KERN_SUCCESS && info.is_submap) ++depth;
            else break;
        } while (true);
        if (query == KERN_INVALID_ADDRESS) return {window_reservation::query_state::no_more_regions};
        if (query != KERN_SUCCESS) return {window_reservation::query_state::failed};
        return {window_reservation::query_state::occupied, next, size};
    };
    // Mach FIXED without OVERWRITE.
    const auto reserve_at = [&](uint64_t candidate, uint64_t length) {
        mach_vm_address_t address = candidate;
        map_error = mach_vm_map(mach_task_self(), &address, length, 0, VM_FLAGS_FIXED,
            MEMORY_OBJECT_NULL, 0, false, VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
        return map_error == KERN_SUCCESS;
    };
    const uint64_t granule = static_cast<uint64_t>(::getpagesize());
#else
    // The first region in use at or after an address (VirtualQuery names free ones too).
    const auto query_region = [](uint64_t address) -> window_reservation::region {
        MEMORY_BASIC_INFORMATION info{};
        for (uint64_t at = address;;) {
            if (!VirtualQuery(reinterpret_cast<void *>(at), &info, sizeof info))
                return {window_reservation::query_state::no_more_regions};
            const auto base = reinterpret_cast<uint64_t>(info.BaseAddress);
            if (info.State != MEM_FREE) return {window_reservation::query_state::occupied, base, info.RegionSize};
            if (base + info.RegionSize <= at) return {window_reservation::query_state::failed};
            at = base + info.RegionSize;
        }
    };
    // A reservation only: the VM's own page tables map the window, the host never does.
    const auto reserve_at = [](uint64_t candidate, uint64_t length) {
        return VirtualAlloc(reinterpret_cast<void *>(candidate), length, MEM_RESERVE, PAGE_NOACCESS) ==
               reinterpret_cast<void *>(candidate);
    };
    constexpr uint64_t granule = 64 << 10; // VirtualAlloc's allocation granularity
#endif
    const auto result = window_reservation::next_fit(floor, ceiling, granule, bytes, cursor, chosen, query_region, reserve_at);
    if (result == window_reservation::result::reserved) return reinterpret_cast<void *>(chosen);
    std::fprintf(stderr, "[el1-x360] cannot reserve a %zu-byte window inside %u-bit addresses (%d)\n", bytes,
                 va_bits, static_cast<int>(result));
    return MAP_FAILED;
}
#endif

// The layer reserves a new context's windows from inside the VM too: on WHP that is the host's work (Windows cannot
// be called from the VM), through a host service; HVF and KVM forward the system calls themselves.
void *reserve_window(size_t bytes) {
#if defined(__APPLE__) || defined(EMUSYNE_HAS_KVM)
    return reserve_window_here(bytes);
#else
    struct request {
        size_t bytes;
        void *result;
    } r{bytes, MAP_FAILED};
    if (whp::run_on_host(+[](void *p) {
            auto &q = *static_cast<request *>(p);
            q.result = reserve_window_here(q.bytes);
            return 0;
        }, &r) < 0)
        return MAP_FAILED;
    return r.result;
#endif
}

struct hvf_verbs {
    static constexpr const char *tag = "[el1-x360]";
    static bool register_backing(void *address, size_t bytes) { return add_resident_memory_backing(address, bytes); }
    static bool register_window(void *address, size_t bytes) { return add_resident_memory_window(address, bytes); }
    static bool register_reserved(void *address, size_t bytes) {
        return add_resident_memory_window(address, bytes) ||
               unmap_resident_memory(reinterpret_cast<uint64_t>(address), bytes);
    }
    static void *reserve(size_t bytes) { return reserve_window(bytes); }
    static bool map(uint64_t va, const void *host, size_t bytes, bool writable) {
        return map_resident_memory(va, host, bytes, writable);
    }
    static bool protect(uint64_t va, size_t bytes, bool readable, bool writable) {
        return protect_resident_memory(va, bytes, readable, writable);
    }
    static bool unmap(uint64_t va, size_t bytes) { return unmap_resident_memory(va, bytes); }
};
using mapper = x86_resident::mappings<hvf_verbs, mapping_state>;

// The slot pages a range covers go back to the pool.
void release_slot_pages(uint64_t address, size_t bytes) {
    auto it = mapping.slot_pages.lower_bound(address >= slot_page_bytes ? address - slot_page_bytes + 1 : 0);
    while (it != mapping.slot_pages.end() && it->first < address + bytes) {
        if (it->first + slot_page_bytes > address) {
            mapping.free_slot_pages.push_back(it->second);
            it = mapping.slot_pages.erase(it);
        } else ++it;
    }
}

int unmap_verb(void *opaque, void *pointer, size_t bytes) {
    release_slot_pages(reinterpret_cast<uint64_t>(pointer), bytes);
    return mapper::unmap(opaque, pointer, bytes);
}

void *map_verb(void *opaque, void *pointer, size_t bytes, int prot, int flags, int fd, uint64_t offset) {
    const auto address = reinterpret_cast<uint64_t>(pointer);
    if ((flags & MAP_FIXED) && (flags & MAP_ANON) && fd < 0 && prot == (PROT_READ | PROT_WRITE) &&
        bytes == slot_page_bytes) {
        if (unmap_verb(opaque, pointer, bytes) || mapping.free_slot_pages.empty()) return MAP_FAILED;
        const uint16_t slot = mapping.free_slot_pages.back();
        if (!hvf_verbs::map(address, mapping.slot_pool + size_t{slot} * slot_page_bytes, bytes, true))
            return MAP_FAILED;
        mapping.free_slot_pages.pop_back();
        mapping.slot_pages[address] = slot;
        return pointer;
    }
    if (flags & MAP_FIXED) release_slot_pages(address, bytes);
    return mapper::map(opaque, pointer, bytes, prot, flags, fd, offset);
}

bool common_ready = false;
bool ensure_common() {
    if (common_ready) return true;
    if (!identity_memory::capture_startup() || !heap_memory::initialize() || !code_memory::initialize()) return false;
    common_ready = true;
    return true;
}

[[noreturn]] void fault_continuation(adapter *adapter_state) {
    const pending_fault &fault = adapter_state->mine();
    fault_context saved = fault.context;
#if defined(__aarch64__)
    // A fault in the layer's windows or aperture: its direction is the syndrome's WnR.
    const uint64_t direction = ((fault.syndrome >> 6) & 1) << 1;
    const uint64_t *simd = saved.simd_low.data();
#else
    // x86: the syndrome is #PF's error code, whose bit 1 is the write; XMM0 is FXSAVE's at 160.
    const uint64_t direction = fault.syndrome & 2;
    const auto *simd = reinterpret_cast<const uint64_t *>(saved.fxsave.data() + 160);
#endif
    // EL1_X360_FAULT_TRACE=1: each fault, and where the layer resumes it.
    static const bool trace = test_env("EL1_X360_FAULT_TRACE") != nullptr;
    const uint64_t faulted_pc = saved.pc;
    if (PPC::host_mmu::active() &&
        PPC::host_mmu::handle_resident_fault(fault.address, saved.gpr.data(), saved.pc, &saved.pc, direction, simd)) {
        if (trace)
            std::fprintf(stderr, "[el1-x360] fault vCPU %u %llx (syndrome %llx) at pc %llx: resumed at %llx\n", current_vcpu(),
                         static_cast<unsigned long long>(fault.address), static_cast<unsigned long long>(fault.syndrome),
                         static_cast<unsigned long long>(faulted_pc), static_cast<unsigned long long>(saved.pc));
        el1_resume_fault_context(&saved);
    }
#if defined(_WIN32)
    // Host memory the process committed after the VM started (a later heap segment, a thread's new data, ntdll's):
    // its pages mapped from the host's own (a #PF for a page not present only).
    if (fault.syndrome < 0x10000 && !(fault.syndrome & 1) && whp::fill_memory(fault.address)) el1_resume_fault_context(&saved);
#elif defined(EMUSYNE_HAS_KVM)
    // Memory of the process the VM touches for the first time (a page not present only).
    if (!(fault.syndrome & 1) && kvm::fill_memory(fault.address)) el1_resume_fault_context(&saved);
#endif
#if defined(__APPLE__)
    Dl_info symbol_info{};
    dladdr(reinterpret_cast<void *>(saved.pc), &symbol_info);
    const char *file = symbol_info.dli_fname && std::strrchr(symbol_info.dli_fname, '/')
        ? std::strrchr(symbol_info.dli_fname, '/') + 1 : "?";
    std::fprintf(stderr, "[el1-x360] unowned fault on vCPU %u: address=%llx syndrome=%llx pc=%llx (%s+%#llx in %s)\n",
                 current_vcpu(),
                 static_cast<unsigned long long>(fault.address),
                 static_cast<unsigned long long>(fault.syndrome),
                 static_cast<unsigned long long>(saved.pc),
                 symbol_info.dli_sname ? symbol_info.dli_sname : "?",
                 static_cast<unsigned long long>(saved.pc - reinterpret_cast<uint64_t>(symbol_info.dli_saddr)),
                 file);
#else
    std::fprintf(stderr, "[el1-x360] unowned fault on vCPU %u: address=%llx error=%llx pc=%llx\n", current_vcpu(),
                 static_cast<unsigned long long>(fault.address), static_cast<unsigned long long>(fault.syndrome),
                 static_cast<unsigned long long>(saved.pc));
    // No symbols at run time: the stack's words that fall in this image, as image offsets (llvm-symbolizer names them).
    {
#if defined(EMUSYNE_HAS_KVM)
        const auto base = reinterpret_cast<uint64_t>(&__executable_start), end = reinterpret_cast<uint64_t>(&_end);
#else
        const auto base = reinterpret_cast<uint64_t>(&__ImageBase);
        const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + __ImageBase.e_lfanew);
        const uint64_t end = base + nt->OptionalHeader.SizeOfImage;
#endif
        const auto *stack = reinterpret_cast<const uint64_t *>(saved.gpr[host_memory::rsp]);
        std::fprintf(stderr, "[el1-x360]   return addresses in the image (base %llx):", static_cast<unsigned long long>(base));
        for (unsigned i = 0, shown = 0; i < 512 && shown < 16; ++i)
            if (stack[i] > base && stack[i] < end) {
                std::fprintf(stderr, " +%llx", static_cast<unsigned long long>(stack[i] - base));
                ++shown;
            }
        std::fprintf(stderr, "\n[el1-x360]   stack:");
        for (unsigned i = 0; i < 24; ++i) std::fprintf(stderr, " %llx", static_cast<unsigned long long>(stack[i]));
        std::fprintf(stderr, "\n[el1-x360]   gprs:");
        for (unsigned i = 0; i < 16; ++i) std::fprintf(stderr, " %llx", static_cast<unsigned long long>(saved.gpr[i]));
        std::fprintf(stderr, "\n[el1-x360]   code at pc:");
        for (unsigned i = 0; i < 24; ++i) std::fprintf(stderr, " %02x", reinterpret_cast<const uint8_t *>(saved.pc)[i]);
        std::fprintf(stderr, "\n");
    }
#endif
    if (PPC::host_mmu::active()) PPC::host_mmu::describe_unowned(fault.address);
    std::abort();
}

bool fault(void *opaque, uint64_t address, uint64_t syndrome, fault_context &context) {
    auto &adapter_state = *static_cast<adapter *>(opaque);
    pending_fault &mine = adapter_state.mine();
    mine.context = context;
    mine.address = address;
    mine.syndrome = syndrome;
    resume_in_c(context, &adapter_state, &fault_continuation);
    return true;
}
} // namespace

namespace {
// The machine's CPU workers (helpers/cpu_workers.h): XBOX360_THREADED asks for them. The VM gets a
// vCPU for each of the 360's threads, one for the machine's device thread, one for its helper
// (the shared jobs), one for its GPU and one for the JIT's compiles, before it exists, and nine host threads wait outside
// it until the machine, from inside, starts them; each then enters on its own vCPU and runs its worker (1-5 the guest's
// threads, 6 the device thread, 7 the helper, 8 the GPU, 9 the compiles; one the machine does not use returns at once). A
// worker sleeps in WFI and is woken by el1::wake.
constexpr unsigned WORKERS = 9;
struct worker_hosts {
    std::array<std::thread, WORKERS> threads;
    std::atomic<bool> go{}, abandon{}, started{};
    int (*worker)(void *, unsigned){};
    void *arg{};
    std::array<std::atomic<unsigned>, WORKERS + 1> vcpu_of{};
    // Workers whose worker function has returned (each then leaves the VM).
    std::atomic<unsigned> left{};
    // WHP: workers set up for the VM (VP, thread, heap) before any VP runs; a failed one counts too.
    std::atomic<unsigned> prepared{}, prepare_failed{};
} workers;

bool start_workers(void *, unsigned count, int (*worker)(void *, unsigned), void *arg) {
    // Fewer than the host has (the machine without its device thread): the others enter too, and
    // their worker, past the machine's count, returns at once.
    if (count > WORKERS || count == 0 || workers.go.load()) return false;
    workers.worker = worker;
    workers.arg = arg;
    std::fprintf(stderr, "[el1-x360] the machine starts %u CPU workers\n", count);
    workers.go.store(true, std::memory_order_release);
    // Each has entered and named its vCPU before any is woken. A bounded spin: reading a clock
    // here would leave the VM.
    for (unsigned k = 1; k <= WORKERS; ++k)
        for (uint64_t n = 0; !workers.vcpu_of[k].load(std::memory_order_acquire); ++n)
            if (n == (1ull << 36)) return false;
    return true;
}

void sleep_worker(void *) {
    idle_until_woken();
    woke();
}

void wake_worker(void *, unsigned index) {
    if (index <= WORKERS) wake(workers.vcpu_of[index].load(std::memory_order_acquire));
}

// A host thread the machine runs outside the VM (the command processor's): set up as a worker's is before it enters
// (its allocator heap registered with the VM, so the vCPUs can read what it allocates, and the exception path), in the
// performance cores' class.
void host_thread_setup() {
    guest_thread_class(false);
#if defined(__APPLE__)
    // XBOX360_GPU_IMPORTANCE=n (a test switch, 0 by default): this thread's precedence raised by n within its class, over the
    // Xenon cores' threads. Red Dead's town: the command processor, every picture's bottleneck, ran 56% of its time on the
    // efficiency cores, at the cores' priority (31: processes started from a shell are held to the default class).
    if (const char *e = test_env("XBOX360_GPU_IMPORTANCE")) {
        thread_precedence_policy_data_t precedence{static_cast<integer_t>(std::strtol(e, nullptr, 10))};
        const thread_act_t self = mach_thread_self();
        const kern_return_t rc = thread_policy_set(self, THREAD_PRECEDENCE_POLICY, reinterpret_cast<thread_policy_t>(&precedence),
                                                   THREAD_PRECEDENCE_POLICY_COUNT);
        mach_port_deallocate(mach_task_self(), self);
        std::fprintf(stderr, "[el1-x360] the command processor's thread: precedence %d (%s)\n", precedence.importance,
                     rc == KERN_SUCCESS ? "set" : "refused");
    }
#endif
    std::free(std::malloc(16));
    try {
        throw 0;
    } catch (int) {
    }
    if (!heap_memory::register_current_allocations()) std::fprintf(stderr, "[el1-x360] a host thread's heap could not be registered with the VM\n");
}

void kick_worker(void *, unsigned index) {
    if (index <= WORKERS) kick(workers.vcpu_of[index].load(std::memory_order_acquire));
}

// Each vCPU's thread's name (cpu_workers::name), for the sampler's labels: a vCPU's number is the order the threads
// entered the VM in, nothing about what it runs.
std::array<std::array<char, 64>, 16> vcpu_names{};
void name_worker(void *, const char *name) {
    if (const unsigned v = current_vcpu(); v < vcpu_names.size()) {
        std::snprintf(vcpu_names[v].data(), vcpu_names[v].size(), "%s", name);
        std::atomic_thread_fence(std::memory_order_release);
    }
    // The thread's own name for macOS's tools: set on the host, on this thread (the service runs on the vCPU's thread).
    host_call_request request{+[](void *n) {
                                  name_this_thread(static_cast<const char *>(n));
                                  return 0;
                              },
                              const_cast<char *>(name)};
    call_host_service(host_service::host_call, &request);
}

#if !defined(__APPLE__)
void place_worker(void *, int index, unsigned count) {
    struct request_args {
        int index;
        unsigned count;
    };
    static thread_local request_args args;
    args = {index, count};
    host_call_request request{+[](void *p) {
                                  const auto &a = *static_cast<const request_args *>(p);
                                  thread_placement::place(a.index, a.count);
                                  return 0;
                              },
                              &args};
    call_host_service(host_service::host_call, &request);
}
#endif

// The machine's clock (the device thread, where the GPU has a thread of its own): some tens of microseconds of work each
// millisecond, and every guest thread's time behind it when it is late. Under macOS's ordinary priorities it woke up to 76
// ms late where the guest and the renderer kept every core busy. XBOX360_CLOCK_RT=0: as the others.
constexpr unsigned CLOCK_WORKER = 6;
void clock_priority() {
    const char *const asked = test_env("XBOX360_CLOCK_RT"), *const gpu = test_env("XBOX360_GPU_THREAD");
    if ((asked && asked[0] == '0') || (gpu && gpu[0] == '0')) return;
#if defined(EMUSYNE_HAS_KVM)
    // Not real time on Linux, even where the system lets this process have it (RLIMIT_RTPRIO, or RealtimeKit): the thread
    // waits inside its step for what threads of ordinary priority hold, and a real-time thread keeps the core the holder
    // needs while every other core is busy. A Steam Deck, Red Dead Redemption, the thread made SCHED_RR through RealtimeKit:
    // 12 to 17 vertical blanks a run over 1 ms late and 7 to 14 over 5 ms, the latest 61 to 119 ms (it woke on time, had the
    // machine's lock at once and stood 40 to 60 ms in its step); in the fair class 1 to 4 over 1 ms, none over 5 ms.
    // The shortest slice asked of the fair scheduler instead (EEVDF's request, Linux 6.12 on; an error before, ignored),
    // which gives a thread that has slept the earliest deadline among those that run and lets it take a core from one of
    // them as it wakes. Without it, in a game that keeps every core busy (Red Dead Redemption) one wake in a hundred came
    // 1 to 3 ms late, and the vertical blanks with them. (A nice value of -8 on top of it changes nothing there.)
    struct {
        uint32_t size, policy;
        uint64_t flags;
        int32_t nice;
        uint32_t priority;
        uint64_t runtime, deadline, period;
        uint32_t util_min, util_max;
    } attr{};
    attr.size = sizeof attr, attr.policy = SCHED_OTHER, attr.runtime = 100'000; // (ns: the least it takes)
    (void)syscall(SYS_sched_setattr, 0, &attr, 0);
#elif !defined(__APPLE__)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
#else
    mach_timebase_info_data_t base{};
    if (mach_timebase_info(&base) != KERN_SUCCESS || !base.numer) return;
    const auto us = [&](uint64_t n) { return static_cast<uint32_t>(n * 1000 * base.denom / base.numer); };
    thread_time_constraint_policy_data_t policy{us(1000), us(150), us(500), 1};
    if (const kern_return_t rc = thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, reinterpret_cast<thread_policy_t>(&policy),
                                                   THREAD_TIME_CONSTRAINT_POLICY_COUNT))
        std::fprintf(stderr, "[el1-x360] the clock's thread is not real time (thread_policy_set %d): it may wake late\n", rc);
#endif
}

void prepare_workers() {
    // For the threads free running (real time, the default), the fixed clock's threaded mode, and
    // the JIT's async compiles (the workers take its queue): unless XBOX360_THREADED=0 with no
    // async compiles.
    const bool jit_async = !test_env("XBOX360_NO_JIT") && !test_env("XBOX360_NO_CI") && !test_env("XBOX360_JIT_SYNC");
    const char *threaded = test_env("XBOX360_THREADED");
    const bool threads_off = threaded && !std::strcmp(threaded, "0");
    if ((threads_off && !jit_async) || !set_vcpu_count(WORKERS + 1)) return;
    // A machine before this one (the GUI runs one after another) left its workers' state behind.
    workers.go.store(false);
    workers.abandon.store(false);
    workers.started.store(false);
    workers.left.store(0);
    workers.prepared.store(0);
    workers.prepare_failed.store(0);
    for (auto &v : workers.vcpu_of) v.store(0);
    for (unsigned k = 1; k <= WORKERS; ++k)
        workers.threads[k - 1] = std::thread([k] {
#if !defined(__APPLE__)
            // WHP registers memory with the VM only while no VP runs, and the machine starts the workers from
            // inside one: each worker's VP, thread and heap set up now, before the first VP enters.
            {
                std::free(std::malloc(16));
                try {
                    throw 0;
                } catch (int) {
                }
                const bool ready = prepare_vcpu_thread() && heap_memory::register_current_allocations();
                if (!ready) workers.prepare_failed.fetch_add(1, std::memory_order_release);
                workers.prepared.fetch_add(1, std::memory_order_release);
                if (!ready) return;
            }
#endif
            // Outside the VM until the machine starts the workers from inside it.
            while (!workers.go.load(std::memory_order_acquire)) {
                if (workers.abandon.load(std::memory_order_acquire)) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            // Set up outside the VM what the worker would otherwise first set up inside it: this
            // thread's TLS block (index), its allocator heap and the exception path (the interpreter
            // raises guest interrupts as C++ exceptions). The heap is the thread's own mimalloc heap
            // and TLD, from the OS outside the VM's arena: registered with the VM, as the first
            // thread's are by heap_memory::initialize and the other machines' worker threads'.
            static thread_local unsigned index;
            index = k;
            // The guest's threads run here free running, as the machine's own thread does: the
            // performance cores' class (a default-class thread may be put on an efficiency core).
            // XBOX360_EFFICIENCY_THREADS=1,3,5 (a test switch, with XBOX360_HOST_CORES=6): those workers (a hardware
            // thread each there) in the utility class, which macOS keeps on the efficiency cores: a Xenon core's second
            // thread on a core of its own without taking a performance core.
            bool efficiency = false;
            if (const char *list = test_env("XBOX360_EFFICIENCY_THREADS"))
                for (const char *c = list; *c; ++c) efficiency |= *c >= '0' && *c <= '9' && static_cast<unsigned>(*c - '0') == k;
            guest_thread_class(efficiency);
            std::free(std::malloc(16));
            try {
                throw 0;
            } catch (int) {
            }
#if defined(__APPLE__)
            if (!heap_memory::register_current_allocations()) {
                std::fprintf(stderr, "[el1-x360] worker %u: its heap could not be registered with the VM\n", k);
                return;
            }
#endif
            if (k == CLOCK_WORKER) clock_priority();
            const int entered = enter([](void *) -> int {
                workers.vcpu_of[index].store(current_vcpu(), std::memory_order_release);
                workers.started.store(true, std::memory_order_release);
                if (test_env("WHP_TRACE_VPS")) std::fprintf(stderr, "[el1-x360] worker %u runs on vCPU %u\n", index, current_vcpu());
                const int rc = workers.worker(workers.arg, index);
                workers.left.fetch_add(1, std::memory_order_release);
                return rc;
            }, nullptr);
            thread_placement::place(-1, 0);
            if (entered < 0 && !abandoned_reason()) std::fprintf(stderr, "[el1-x360] worker %u could not enter the VM\n", k);
        });
#if !defined(__APPLE__)
    // Every worker set up before the machine's VP first runs (see above).
    for (unsigned n = 0; workers.prepared.load(std::memory_order_acquire) < WORKERS; ++n) {
        if (n == 10000) {
            std::fprintf(stderr, "[el1-x360] the CPU workers were not set up for the VM in time\n");
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (const unsigned failed = workers.prepare_failed.load()) {
        std::fprintf(stderr, "[el1-x360] %u CPU workers could not be set up for the VM: the threads run on one vCPU\n", failed);
        workers.abandon.store(true, std::memory_order_release);
        for (auto &t : workers.threads)
            if (t.joinable()) t.join();
        return;
    }
#endif
#if defined(_WIN32) || defined(EMUSYNE_HAS_KVM)
    // The guest's window as a segment's base (helpers/window_segment.h; XBOX360_WINDOW_SEGMENT=0, a test switch: by its register):
    // FS in WHP's VM, GS in KVM's (FS is the C library's thread there; CR4.FSGSBASE is on, and a VP's GS base stays its own over
    // an exit).
    if (const char *v = test_env("XBOX360_WINDOW_SEGMENT"); !(v && v[0] == '0')) {
#if defined(_WIN32)
        if (whp::fsgsbase()) g_window_segment = window_segment::fs;
#else
        g_window_segment = window_segment::gs;
#endif
    }
#endif
    g_cpu_workers.host = &workers;
    g_cpu_workers.available = WORKERS;
    g_cpu_workers.start = &start_workers;
    g_cpu_workers.sleep = &sleep_worker;
    g_cpu_workers.wake = &wake_worker;
    g_cpu_workers.kick = &kick_worker;
    g_cpu_workers.name = &name_worker;
#if !defined(__APPLE__)
    g_cpu_workers.place = &place_worker; // (macOS takes no placement)
    g_cpu_workers.thread_each = thread_placement::thread_each();
#endif
    g_cpu_workers.lax_sleep = [](void *, bool lax) { set_lax_sleep(lax); };
#if defined(__APPLE__)
    g_cpu_workers.host_thread_setup = &host_thread_setup;
#else
    // WHP: the command processor stays on its vCPU (XBOX360_GPU_HOST's other way). On a host thread of its own the
    // boot's EDRAM training read its resolves stale (E74): the CPU's traps on kept resolves released nothing into RAM.
    // EL1_X360_GPU_HOST=1 (a test switch): on a host thread, to work on that.
    if (test_env("EL1_X360_GPU_HOST")) g_cpu_workers.host_thread_setup = &host_thread_setup;
#endif
    g_guest_abandoned = &abandoned_reason;
    // The host CPU's watchpoints, for the machine's debugging switches (helpers/host_debug.h).
    g_host_debug.watchpoints = &watchpoint_count;
    g_host_debug.set_watchpoint = &set_watchpoint;
    g_host_debug.clear_watchpoint = &clear_watchpoint;
    g_host_debug.set_watch_handler = &set_watch_handler;
    g_host_debug.set_watch_vcpus = &set_watch_vcpus;
    g_host_debug.current_vcpu = &current_vcpu;
    std::fprintf(stderr, "[el1-x360] %u vCPUs: the 360's threads may run on vCPUs of their own\n", WORKERS + 1);
}
} // namespace

// From inside the VM, on the machine's own vCPU, before it leaves: the workers asked out and waited
// for, so every vCPU has left before the VM closes.
void leave_x360_workers() {
    if (!g_cpu_workers.start || !workers.go.load() || !g_cpu_workers.stop) return;
    g_cpu_workers.stop(g_cpu_workers.stop_arg);
    for (uint64_t n = 0; workers.left.load(std::memory_order_acquire) < WORKERS; ++n)
        if (n == (1ull << 36)) {
            std::fprintf(stderr, "[el1-x360] the CPU workers did not leave the VM\n");
            return;
        }
}

void stop_x360_workers() {
    if (!g_cpu_workers.start) return;
    workers.abandon.store(true, std::memory_order_release);
    for (auto &t : workers.threads)
        if (t.joinable()) t.join();
    g_cpu_workers = {};
}

// The PowerPC JIT's guard pages: each vCPU's four, set from that vCPU (inside the VM), its handler
// the lib's, given the fault context to redirect.
struct guard_owner {
    jit_guards::handler on_fault{};
    void *opaque{};
};
std::array<guard_owner, MAX_VCPUS> guard_owners{};
bool guard_fault(void *opaque, uint64_t address, fault_context &context) {
    const auto *owner = static_cast<const guard_owner *>(opaque);
    return owner->on_fault && owner->on_fault(owner->opaque, address, context);
}
// Each vCPU's guard pages' addresses, by index (a kick arms the one its context's run state has).
std::array<std::array<uint64_t, guard_pages>, MAX_VCPUS> guard_addresses{};

bool attach_guards(void *const *pages, unsigned count, jit_guards::handler on_fault, void *opaque) {
    const unsigned v = current_vcpu();
    if (v >= MAX_VCPUS || count > guard_pages) return false;
    guard_owners[v] = {on_fault, opaque};
    for (unsigned i = 0; i < count; ++i) guard_addresses[v][i] = reinterpret_cast<uint64_t>(pages[i]);
    for (unsigned i = 0; i < count; ++i)
        if (!set_guard_page(v, i, pages[i], &guard_fault, &guard_owners[v])) return false;
    return true;
}

bool prepare_x360_layout() {
    static bool prepared = false;
    if (prepared) return true;
    if (!ensure_common() || !PPC::host_mmu::prepare_resident_layout(&reserve_window)) return false;
    prepared = true;
    return true;
}

bool prepare_x360_machine() {
    if (!prepare_x360_layout()) return false;
#if !defined(__APPLE__)
    // The machine's VM: the last machine's ended with it (the GUI runs one game after another), and the code pool goes into each
    // new one. What prepare_x360_layout did is the process's and stays. (HVF makes its VM as the machine first enters it.)
    if (!code_memory::initialize()) return false;
#endif
    // The PowerPC JIT's code: the pool executable at EL1 (an ordinary RW pool, no MAP_JIT); on WHP the runtime's code
    // pool, executable inside the VM. On x86-64 only the MIR tier makes code (XBOX360_JIT_MIR=only).
    jsm::mir_code::select_allocator(code_memory::allocator());
    g_jit_guards.attach = &attach_guards;
    g_jit_guards.protect = [](unsigned index) { return protect_guard(index); };
    g_jit_guards.unprotect = [](unsigned index) { unprotect_guard(index); };
    g_jit_guards.code_writable = true;
    g_cpu_workers.resident = true;
    prepare_workers();
    return true;
}

bool prepare_x360_memory() { return prepare_x360_layout() && prepare_x360_machine(); }

namespace {
void x360_wait_until(uint64_t counter) {
    schedule_service_timer(counter);
    while (guest_counter() < counter) idle_until_woken();
    unschedule_service_timer();
}
// The service timer's handler: the 360 arms the timer only in its waits (above, and the free
// running machine's), so an expiry while code runs disarms it. With a handler the runtime takes WFI
// as a sleep until the armed deadline (without one a WFI is an exit it does not expect). An expiry
// between a wait's last look at the clock and its WFI would leave that WFI with no deadline: the
// handler also wakes its own vCPU, so that WFI ends at once and the wait looks again.
// EMUSYNE_PC_SAMPLE_US=n: a profile of the guest's EL1 (which the host's sampler cannot see into):
// a thread kicks every vCPU each n microseconds and the kick handler keeps the pc it stopped at, in
// a ring per vCPU; every 10 s the rings' pcs by symbol (dladdr; the JIT's pool as one).
// With each pc its link register: the caller where the pc is in a leaf function (a clock read, a lock), else the
// function's own last call's return (printed as "callers", which only a leaf's are).
struct pc_ring {
    std::array<uint64_t, 1 << 16> pc{}, lr{};
    std::atomic<uint32_t> next{};
};
std::array<pc_ring, WORKERS + 1> pc_rings;
std::atomic<bool> pc_sampling{};
void note_pc(uint64_t pc, uint64_t lr) {
    if (!pc_sampling.load(std::memory_order_relaxed)) return;
    const unsigned v = current_vcpu();
    if (v > WORKERS) return;
    pc_ring &r = pc_rings[v];
    const uint32_t at = r.next.fetch_add(1, std::memory_order_relaxed) & (r.pc.size() - 1);
    r.pc[at] = pc, r.lr[at] = lr;
}
// A code address's name: the JIT's pool as one, else its symbol.
std::string code_name(uint64_t pc) {
    if (code_memory::contains(pc, 4)) return "[JIT code]";
    const char *name = symbol_name(pc);
    return name ? name : "[unknown]";
}
void print_pc_profile_of(unsigned only);
void print_pc_profile() {
    print_pc_profile_of(~0u);
    print_pc_profile_of(0);
    // EMUSYNE_PC_SAMPLE_VCPU=n: that vCPU's too; =each: every vCPU's past the first, one by one.
    static const char *also = test_env("EMUSYNE_PC_SAMPLE_VCPU");
    if (also && !std::strcmp(also, "each"))
        for (unsigned v = 1; v <= WORKERS; ++v) print_pc_profile_of(v);
    else if (also && std::strtoul(also, nullptr, 10) != 0) print_pc_profile_of(static_cast<unsigned>(std::strtoul(also, nullptr, 10)));
}
void print_pc_profile_of(unsigned only) {
    std::map<std::string, uint64_t> by;
    uint64_t total = 0;
    for (unsigned v = 0; v <= WORKERS; ++v) {
        if (only != ~0u && v != only) continue;
        const pc_ring &r = pc_rings[v];
        const uint32_t n = std::min<uint32_t>(r.next.load(), static_cast<uint32_t>(r.pc.size()));
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t pc = r.pc[i];
            std::string name;
            if (code_memory::contains(pc, 4)) name = "[JIT code]";
            else {
                const char *found = symbol_name(pc);
                name = found ? found : "[unknown]";
            }
            ++by[name];
            ++total;
        }
    }
    std::vector<std::pair<uint64_t, std::string>> top;
    for (auto &[k, n] : by) top.push_back({n, k});
    std::sort(top.rbegin(), top.rend());
    if (only == ~0u) std::fprintf(stderr, "[pc-sample] %llu samples:\n", static_cast<unsigned long long>(total));
    else if (only < vcpu_names.size() && vcpu_names[only][0])
        std::fprintf(stderr, "[pc-sample] %llu samples (vCPU %u, %s):\n", static_cast<unsigned long long>(total), only, vcpu_names[only].data());
    else std::fprintf(stderr, "[pc-sample] %llu samples (vCPU %u):\n", static_cast<unsigned long long>(total), only);
    for (size_t i = 0; i < top.size() && i < 30; ++i)
        std::fprintf(stderr, "[pc-sample] %5.1f%% %s\n", 100.0 * static_cast<double>(top[i].first) / static_cast<double>(total ? total : 1),
                     top[i].second.substr(0, 150).c_str());
    // One vCPU's: the top three's callers by the link register (exact for a leaf function).
    for (size_t i = 0; only != ~0u && i < top.size() && i < 3; ++i) {
        if (top[i].second == "[JIT code]") continue;
        std::map<std::string, uint64_t> callers;
        const pc_ring &r = pc_rings[only];
        const uint32_t n = std::min<uint32_t>(r.next.load(), static_cast<uint32_t>(r.pc.size()));
        uint64_t of = 0;
        for (uint32_t k = 0; k < n; ++k) {
            const char *found = code_memory::contains(r.pc[k], 4) ? nullptr : symbol_name(r.pc[k]);
            const bool here = found && top[i].second == found;
            if (!here) continue;
            ++of;
            ++callers[code_name(r.lr[k])];
        }
        std::vector<std::pair<uint64_t, std::string>> by;
        for (auto &[k, c] : callers) by.push_back({c, k});
        std::sort(by.rbegin(), by.rend());
        std::fprintf(stderr, "[pc-sample]   %s's callers:", top[i].second.substr(0, 40).c_str());
        for (size_t k = 0; k < by.size() && k < 5; ++k)
            std::fprintf(stderr, " %s %.0f%%;", by[k].second.substr(0, 70).c_str(), 100.0 * static_cast<double>(by[k].first) / static_cast<double>(of ? of : 1));
        std::fprintf(stderr, "\n");
    }
    // The hottest offsets in the top four symbols (the image's own addresses, for a disassembler).
    for (size_t i = 0; only == ~0u && i < top.size() && i < 4; ++i) {
        std::map<uint64_t, uint64_t> at;
        for (unsigned v = 0; v <= WORKERS; ++v) {
            const pc_ring &r = pc_rings[v];
            const uint32_t n = std::min<uint32_t>(r.next.load(), static_cast<uint32_t>(r.pc.size()));
            for (uint32_t k = 0; k < n; ++k) {
#if defined(__APPLE__)
                Dl_info info{};
                if (!code_memory::contains(r.pc[k], 4) && dladdr(reinterpret_cast<void *>(r.pc[k]), &info) && info.dli_sname &&
                    top[i].second == info.dli_sname)
                    ++at[r.pc[k] - reinterpret_cast<uint64_t>(info.dli_fbase) + 0x100000000ull];
#endif
            }
        }
        std::vector<std::pair<uint64_t, uint64_t>> hot;
        for (auto &[pc, n] : at) hot.push_back({n, pc});
        std::sort(hot.rbegin(), hot.rend());
        std::fprintf(stderr, "[pc-sample]   in %s:", top[i].second.substr(0, 40).c_str());
        for (size_t k = 0; k < hot.size() && k < 8; ++k) std::fprintf(stderr, " %llx(%llu)", static_cast<unsigned long long>(hot[k].second), static_cast<unsigned long long>(hot[k].first));
        std::fprintf(stderr, "\n");
    }
}
// EMUSYNE_STALL_WATCH=1: a vCPU whose turns (free running) have not moved for a second is kicked
// once, its kick printing where it was (stall_probe).
std::atomic<int> stall_probe[MAX_VCPUS]{};
void start_stall_watch() {
    if (!test_env("EMUSYNE_STALL_WATCH")) return;
    g_jit_guards.count_turns = true;
    std::thread([] {
        uint64_t last[MAX_VCPUS]{};
        unsigned still[MAX_VCPUS]{};
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            for (unsigned v = 0; v <= WORKERS && v < 8; ++v) {
                const uint64_t now = __atomic_load_n(&g_jit_guards.turns[v], __ATOMIC_RELAXED);
                if (now != last[v] || !now) {
                    last[v] = now, still[v] = 0;
                    continue;
                }
                if (++still[v] == 10) {
                    std::fprintf(stderr, "[stall] vCPU %u: no turn for 1 s; kicked\n", v);
                    stall_probe[v] = 1;
                    kick(v);
                }
            }
        }
    }).detach();
}

void start_pc_sampler() {
    start_stall_watch();
    // EMUSYNE_IDENTITY_AUDIT_MS=n (a test switch): every n ms, the ranges the VM counts as its own checked against the host's
    // mappings (identity_memory::audit), so a range the host has taken back is named before anything faults on it.
    if (const char *ms = test_env("EMUSYNE_IDENTITY_AUDIT_MS")) {
        static std::atomic<bool> auditing{};
        if (!auditing.exchange(true)) {
            const long period = std::max(100l, std::strtol(ms, nullptr, 10));
            std::thread([period] {
                for (;;) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(period));
                    identity_memory::audit("mid-run");
                }
            }).detach();
        }
    }
    const char *us = test_env("EMUSYNE_PC_SAMPLE_US");
    if (!us || pc_sampling.exchange(true)) return;
    const unsigned period = static_cast<unsigned>(std::max(50l, std::strtol(us, nullptr, 10)));
    std::thread([period] {
        auto last = std::chrono::steady_clock::now();
        for (;;) {
            std::this_thread::sleep_for(std::chrono::microseconds(period));
            for (unsigned v = 0; v <= WORKERS; ++v) kick(v);
            if (std::chrono::steady_clock::now() - last > std::chrono::seconds(10)) {
                last = std::chrono::steady_clock::now();
                print_pc_profile();
            }
        }
    }).detach();
}

// A kick's work through the machine (jit_guards::kick_budget): the chain's budget taken. The exact
// layout: x15 set to 0 where the vCPU stopped in native code (the JIT's pool), so the chain leaves
// at its next charge, no page table edited. Free running's: the chain's context's event pages
// armed (those in its four slots), so it leaves at its next guard store. False where the hook is
// not set, or an arm was refused (the caller tries again).
bool kick_by_budget(uint64_t pc, const timer_registers &registers) {
    if (!g_jit_guards.kick_budget) return false;
#if defined(__aarch64__)
    const bool native = code_memory::contains(pc, 4);
    // x15 holds the budget past a block's entry, not at the load that fills it (ldr x15, [x22, #n]):
    // there the run state's is the live one.
    const bool live = native && (*reinterpret_cast<const uint32_t *>(pc) & 0xFFC003FFu) != (0xF9400000u | 22u << 5 | 15u);
    const uint64_t context = g_jit_guards.kick_budget(live ? registers.get(15) : 0, live, native ? registers.get(22) : 0);
#else
    // x86-64 (the MIR tier's pins): rbx the budget, r14 the run state; the budget live in rbx anywhere in native code.
    const bool native = code_memory::contains(pc, 1);
    const uint64_t context = g_jit_guards.kick_budget(native ? registers.get(3) : 0, native, native ? registers.get(14) : 0);
#endif
    if (const unsigned v = current_vcpu(); v < MAX_VCPUS && stall_probe[v].exchange(0)) {
        std::fprintf(stderr, "[stall] vCPU %u at pc %#llx%s, x22 %#llx, context %#llx\n", v, static_cast<unsigned long long>(pc),
                     native ? " [JIT code]" : "", static_cast<unsigned long long>(registers.get(22)),
                     static_cast<unsigned long long>(context));
        uint64_t ctl{}, cval{}, counter{};
        bool masked{};
        registers.timer_state(ctl, cval, counter, masked);
        std::fprintf(stderr, "[stall]   its timer: CTL %llx, CVAL %lld us from now, hypervisor mask %d\n",
                     static_cast<unsigned long long>(ctl), static_cast<long long>((static_cast<int64_t>(cval - counter)) * 1'000'000 /
                                                                                   static_cast<int64_t>(guest_counter_frequency())),
                     masked);
        if (g_jit_guards.describe) g_jit_guards.describe(pc);
    }
    if (!context) {
#if defined(__aarch64__)
        if (native) registers.set(15, 0);
#endif
        return true;
    }
    // Native code to the exit context: its next guard store leaves, no page edited.
    if (context & 1) {
#if defined(__aarch64__)
        registers.set(22, context & ~uint64_t{1});
#else
        registers.set(14, context & ~uint64_t{1});
#endif
        return true;
    }
    const unsigned v = current_vcpu();
    if (v >= MAX_VCPUS) return false;
    for (unsigned i = 0; i < g_jit_guards.event_count; ++i) {
        const unsigned index = g_jit_guards.event_first + i;
        if (guard_addresses[v][index] - (context + 4096) < 4 * 4096 && !registers.protect_guard(index)) return false;
    }
    return true;
}
uint64_t x360_timer(void *, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    wake(current_vcpu());
    // Free running, the timer is also the thread's decrementer (rule 5): taken as a kick is (through
    // the machine, else its event pages armed), so native code leaves for the chunk loop to take
    // it. Where an arm is refused (the vCPU stopped inside the runtime's lock or a stub), the timer
    // comes again in 5 us.
    if (!g_jit_guards.timer_events) return 0;
    const uint64_t again = counter + guest_counter_frequency() / 200000;
    if (g_jit_guards.kick_budget) return kick_by_budget(pc, registers) ? 0 : again;
    for (unsigned i = 0; i < g_jit_guards.event_count; ++i)
        if (!registers.protect_guard(g_jit_guards.event_first + i)) return again;
    return 0;
}
// A kick (free running: an interrupt for the thread this vCPU runs), on its own thread: through the
// machine (kick_by_budget), which ends the chain at its next charge or, free running's layout, at
// its next guard store (its context's pages armed). Without that hook, the JIT event page armed:
// native code's context is in x22 (its run state; the event page 4 KB after it), only that page,
// one page's invalidation; stopped anywhere else, all of them (the next chain's context is not
// known).
void x360_kick(void *, uint64_t pc, const timer_registers &registers) {
#if defined(__aarch64__)
    note_pc(pc, pc_sampling.load(std::memory_order_relaxed) ? registers.get(30) : 0); // (a register read only while sampling)
#else
    note_pc(pc, 0);
#endif
    // Through the machine (an arm refused here is not: the kick waited out the runtime's lock and
    // its stubs before this handler).
    if (g_jit_guards.kick_budget) {
        kick_by_budget(pc, registers);
        return;
    }
    const unsigned v = current_vcpu();
#if defined(__aarch64__)
    const uint64_t page = registers.get(22) + 4096;
#else
    const uint64_t page = registers.get(14) + 4096;
#endif
    if (v < MAX_VCPUS)
        for (unsigned i = 0; i < g_jit_guards.event_count; ++i)
            if (guard_addresses[v][g_jit_guards.event_first + i] == page) {
                registers.protect_guard(g_jit_guards.event_first + i);
                return;
            }
    for (unsigned i = 0; i < g_jit_guards.event_count; ++i) registers.protect_guard(g_jit_guards.event_first + i);
}
} // namespace

bool install_x360_memory(jsm_system &machine) {
    state.machine = &machine;
    // This machine's own mappings: what the last machine in this process registered went with its VM
    // (a game switch in the GUI). Its RAM file's spans were kept, and the next machine's RAM file
    // opens on the same descriptor: the lookup (x86_resident.h mappings::map) took the old span,
    // whose host memory the new VM does not hold, so the first dispatch fault in the aperture mapped
    // nothing and aborted as unowned (2026-12-11, every second game). Its slot pages' pool freed too.
    mapping.files.clear();
    mapping.slot_pages.clear();
    mapping.aliases_used = 0;
    if (mapping.slot_pool) {
#if defined(__APPLE__) || defined(EMUSYNE_HAS_KVM)
        ::munmap(mapping.slot_pool, slot_page_bytes * slot_page_capacity);
#else
        VirtualFree(mapping.slot_pool, 0, MEM_RELEASE);
#endif
        mapping.slot_pool = nullptr;
    }
    if (PPC::host_mmu::active()) {
#if defined(__APPLE__) || defined(EMUSYNE_HAS_KVM)
        void *pool = ::mmap(nullptr, slot_page_bytes * slot_page_capacity, PROT_READ | PROT_WRITE,
                            MAP_ANON | MAP_PRIVATE, -1, 0);
#else
        void *pool = VirtualAlloc(nullptr, slot_page_bytes * slot_page_capacity, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!pool) pool = MAP_FAILED;
#endif
        if (pool == MAP_FAILED || !add_resident_memory_backing(pool, slot_page_bytes * slot_page_capacity)) {
            std::fprintf(stderr, "[el1-x360] cannot back the aperture's slot pages\n");
            return false;
        }
        mapping.slot_pool = static_cast<uint8_t *>(pool);
        mapping.free_slot_pages.clear();
        for (size_t n = slot_page_capacity; n-- > 0;) mapping.free_slot_pages.push_back(static_cast<uint16_t>(n));
#if defined(__APPLE__) || defined(EMUSYNE_HAS_KVM)
        constexpr auto commit_verb = nullptr; // the backing is a file mapping, committed as touched
#else
        // The dispatch backing's pages are committed as they are first used, from inside the VM: on the host (Windows
        // cannot be called from the VM), as WHP's PC board commits its own.
        const auto commit_verb = +[](void *, void *address, size_t bytes) -> int32_t {
            struct request {
                void *address;
                size_t bytes;
                int32_t error;
            } r{address, bytes, 0};
            if (whp::run_on_host(+[](void *p) {
                    auto &q = *static_cast<request *>(p);
                    q.error = host_memory::win32::commit(q.address, q.bytes);
                    return 0;
                }, &r) < 0)
                return -1;
            return r.error;
        };
#endif
#if defined(EMUSYNE_HAS_KVM)
        const auto hold_verb = +[](void *, bool on) { kvm::hold_edits(on); };
        const auto used_verb = +[](void *, void *window, size_t bytes, uint32_t users, uint32_t me) { kvm::window_used(window, bytes, users, me); };
#elif defined(EMUSYNE_HAS_WHP)
        const auto hold_verb = +[](void *, bool on) { whp::hold_edits(on); };
        const auto used_verb = +[](void *, void *window, size_t bytes, uint32_t users, uint32_t me) { whp::window_used(window, bytes, users, me); };
#else
        constexpr void (*hold_verb)(void *, bool) = nullptr;
        constexpr void (*used_verb)(void *, void *, size_t, uint32_t, uint32_t) = nullptr;
#endif
        const host_memory::mapping_backend verbs{&mapping, &mapper::backing, &mapper::window, &map_verb,
                                                 &mapper::protect, &unmap_verb, commit_verb,
                                                 [](void *) { settle_resident_edits(); }, hold_verb, used_verb};
        if (!PPC::host_mmu::install_mapping_backend(verbs)) {
            std::fprintf(stderr, "[el1-x360] the host memory layer refused the mapping verbs\n");
            return false;
        }
    } else {
        std::fprintf(stderr, "[el1-x360] the host memory layer does not hold RAM: interpreter only\n");
    }
    const resident_memory_backend memory{&state, &fault};
    if (!set_resident_memory_backend(&memory)) return false;
    // Real-time timing's clock and wait (as the Xbox board's el1_host_timer): the VM's counter, and a
    // wait that arms the service timer and sleeps in WFI until the counter passes.
    // EL1_X360_PROCESS_CLOCK=1 (a test switch): the machine's process clock (the host's steady clock) in place of the VM's.
    static const bool process_clock = test_env("EL1_X360_PROCESS_CLOCK") != nullptr;
    if (const uint64_t hz = process_clock ? 0 : guest_counter_frequency()) {
        DYNAMIC::host_timer timer;
        timer.counter = &guest_counter;
#if defined(__aarch64__)
        timer.counter_is_cntvct = true; // el1_host_hvf.cpp: isb; mrs cntvct_el0
#endif
        timer.thread_counter = &host_thread_counter;
        timer.counter_hz = hz;
        timer.arm = &schedule_service_timer;
        timer.disarm = &unschedule_service_timer;
        timer.wait_until = &x360_wait_until;
        // M4: a sleep wakes 5-10 us late, rarely 50 (the Xbox board's figure).
        timer.hold_spin_ticks = hz * 50 / 1'000'000;
        set_timer_handler(&x360_timer, nullptr);
        set_kick_handler(&x360_kick, nullptr);
        start_pc_sampler();
        xbox360_set_host_timer(&machine, timer);
    }
    // EL1_X360_PC_WATCH=ms (a test switch): from a host thread, each PowerPC thread's pc and the machine's cycles every
    // ms, read straight from the machine (the VM shares this process's memory), for a vCPU that never leaves its loop.
    if (const char *ms = test_env("EL1_X360_PC_WATCH")) {
        const long period = std::max(100l, std::strtol(ms, nullptr, 10));
        std::thread([period, m = static_cast<XBOX360::core *>(&machine)] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(period));
                std::fprintf(stderr, "[el1-x360] watch: cycles %llu;", static_cast<unsigned long long>(m->machine_cycles));
                for (unsigned t = 0; t < XBOX360::core::THREADS; ++t)
                    std::fprintf(stderr, " t%u %llx/%llx c%llu", t, static_cast<unsigned long long>(m->threads[t].regs.pc),
                                 static_cast<unsigned long long>(m->threads[t].cia),
                                 static_cast<unsigned long long>(m->threads[t].cycles));
                const auto &k = m->ci.stats;
                std::fprintf(stderr, "\n[el1-x360] watch: ci built %llu misses %llu budget_exits %llu interp_exits %llu chain %llu "
                             "interpreted %llu contexts %llu event_exits %llu",
                             static_cast<unsigned long long>(k.blocks_built), static_cast<unsigned long long>(k.misses),
                             static_cast<unsigned long long>(k.budget_exits), static_cast<unsigned long long>(k.interp_exits),
                             static_cast<unsigned long long>(k.chain_instructions), static_cast<unsigned long long>(k.interpreted),
                             static_cast<unsigned long long>(k.contexts), static_cast<unsigned long long>(k.event_exits));
                const auto &r = m->threads[0].regs;
                std::fprintf(stderr, "\n[el1-x360] watch: t0 lr %llx ctr %llx msr %llx r3 %llx r4 %llx r5 %llx; words at pc&1fffffff:",
                             static_cast<unsigned long long>(r.lr), static_cast<unsigned long long>(r.ctr),
                             static_cast<unsigned long long>(r.msr), static_cast<unsigned long long>(r.gpr[3]),
                             static_cast<unsigned long long>(r.gpr[4]), static_cast<unsigned long long>(r.gpr[5]));
                if (m->ram)
                    for (int k = -4; k < 8; ++k) {
                        const uint64_t at = ((r.pc & 0x1fffffffull) & ~3ull) + static_cast<uint64_t>(k * 4);
                        const uint8_t *w = m->ram + at;
                        std::fprintf(stderr, " %08x", static_cast<unsigned>(w[0] << 24 | w[1] << 16 | w[2] << 8 | w[3]));
                    }
                std::fprintf(stderr, "\n");
            }
        }).detach();
    }
    std::fprintf(stderr, "[el1-x360] resident backend installed\n");
    return true;
}

void remove_x360_memory() {
    g_cpu_workers.resident = false;
    set_timer_handler(nullptr, nullptr);
    set_kick_handler(nullptr, nullptr);
    if (PPC::host_mmu::active()) {
        PPC::host_mmu::print_counters();
        PPC::host_mmu::remove_mapping_backend();
    }
    const auto stats = get_resident_memory_stats();
    std::fprintf(stderr, "[el1-x360] resident faults=%llu mapped-pages=%llu tables=%llu\n",
                 static_cast<unsigned long long>(stats.faults),
                 static_cast<unsigned long long>(stats.mappings),
                 static_cast<unsigned long long>(stats.table_bytes));
    if (restartable()) state.machine = nullptr;
}
} // namespace el1
#else
namespace el1 {
void stop_x360_workers() {}
void leave_x360_workers() {}
bool prepare_x360_memory() { return false; }
bool prepare_x360_layout() { return false; }
bool prepare_x360_machine() { return false; }
bool install_x360_memory(jsm_system &) { return false; }
void remove_x360_memory() {}
}
#endif
