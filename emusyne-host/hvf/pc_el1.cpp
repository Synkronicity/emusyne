#include "pc_el1.h"
#include "emusyne_build_config.h"
#include "el1_host.h"
#include "el1_code_memory.h"
#include "el1_heap_memory.h"
#include "el1_identity_memory.h"
#include "pc_window_reservation.h"
#include "x86_resident.h"
#include "resident_verbs.h"

#if defined(__APPLE__) && defined(__aarch64__)
#include "component/cpu/x86/host_mmu/backend.h"
#if EMUSYNE_HAS_CORE(pc)
#include "system/pc/pc_bus.h"
#endif
#if EMUSYNE_HAS_CORE(xbox)
#include "system/xbox/xbox_bus.h"
#include "helpers/mir_code_allocator.h"
#include <pthread.h>
#include <sys/qos.h>
#include <time.h>
#endif
#include "component/cpu/x86/native/common/code_allocator.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include "component/timing/dynamic_host.h"
#include "helpers/console_diagnostics.h"
#include "helpers/ram_write_log.h"
#include "helpers/test_env.h"
#include "helpers/work_pool.h"
#include <algorithm>
#include <array>
#include <span>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

// The x86 board is x86_board.inc (its AArch64 section); this file is HVF's own part of it.
namespace el1 {
namespace {
void *reserve_window(size_t bytes) {
    // Mach FIXED without OVERWRITE rejects an occupied address, unlike POSIX MAP_FIXED.
    const unsigned va_bits = stage1_va_bits();
    if (!va_bits) return MAP_FAILED;
    const uint64_t ceiling = 1ull << va_bits;
    // Do not overwrite the system's 64..448GiB reservation.
    constexpr uint64_t floor = 16ull << 30;
    static uint64_t cursor = floor;
    uint64_t chosen{};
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
        if (query == KERN_INVALID_ADDRESS)
            return {window_reservation::query_state::no_more_regions};
        if (query != KERN_SUCCESS)
            return {window_reservation::query_state::failed};
        return {window_reservation::query_state::occupied, next, size};
    };
    const auto reserve_at = [&](uint64_t candidate, uint64_t length) {
        mach_vm_address_t address = candidate;
        map_error = mach_vm_map(mach_task_self(), &address, length, 0, VM_FLAGS_FIXED,
            MEMORY_OBJECT_NULL, 0, false, VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE,
            VM_INHERIT_NONE);
        return map_error == KERN_SUCCESS;
    };
    const auto result = window_reservation::next_fit(floor, ceiling,
        static_cast<uint64_t>(::getpagesize()), bytes, cursor, chosen,
        query_region, reserve_at);
    if (result == window_reservation::result::reserved) {
        if (std::getenv("EL1_TRACE_MAPPINGS"))
            std::fprintf(stderr, "[el1-pc] bounded window %#llx + %#zx\n", chosen, bytes);
        return reinterpret_cast<void *>(chosen);
    }
    if (result == window_reservation::result::map_failed)
        std::fprintf(stderr, "[el1-pc] non-overwriting bounded reservation failed: %#x\n", map_error);
    else if (result == window_reservation::result::exhausted)
        std::fprintf(stderr, "[el1-pc] cannot reserve %zu bytes inside %u-bit VA range\n", bytes, va_bits);
    return MAP_FAILED;
}

constexpr auto register_thread_memory = &heap_memory::register_current_allocations;
#if EMUSYNE_HAS_CORE(xbox)
// A store to the word clears this core's exclusive monitor, which ends the WFE; the bound
// covers a wake lost between the load and the WFE's event register.
void apu_thread_wait(const volatile u64 *word, u64 seen, u32 us) {
    const u64 deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + static_cast<u64>(us) * 1000;
    for (;;) {
        u64 value;
        __asm__ __volatile__("ldaxr %0, [%1]" : "=r"(value) : "r"(word) : "memory");
        if (value != seen) break;
        __asm__ __volatile__("wfe" ::: "memory");
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline) break;
    }
    __asm__ __volatile__("clrex" ::: "memory");
}

// An SVC inside the VM is replayed on the host.
extern "C" int __ulock_wait(uint32_t operation, void *address, uint64_t value, uint32_t timeout_us);
extern "C" int __ulock_wake(uint32_t operation, void *address, uint64_t wake_value);
// UL_COMPARE_AND_WAIT64 | ULF_NO_ERRNO
constexpr uint32_t ulock_compare_and_wait64 = 5 | 0x01000000;

void dsp_sleep(const volatile u64 *word, u64 seen, u32 us) {
    __ulock_wait(ulock_compare_and_wait64, const_cast<u64 *>(word), seen, us);
}

void dsp_wake(const volatile u64 *word) { __ulock_wake(ulock_compare_and_wait64, const_cast<u64 *>(word), 0); }

// Kept on the performance cores.
void apu_thread_setup() {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    jsm::mir_code::host_thread = true;
    allow_host_thread_edits();
    if (!heap_memory::register_current_allocations())
        std::fprintf(stderr, "[el1] the APU thread's heap could not be registered with the VM\n");
}
#endif
}

#include "x86_board.inc"

bool prepare_cpu_memory() {
    if (!identity_memory::capture_startup() || !heap_memory::initialize() || !code_memory::initialize() ||
        !X86::native_code::select_allocator(code_memory::allocator())) return false;
    jsm::mir_code::prepare_compiler_thread = &heap_memory::register_current_allocations;
    return true;
}

void *reserve_resident_window(size_t bytes) {
    void *window = reserve_window(bytes);
    if (window == MAP_FAILED || !add_resident_memory_window(window, bytes)) return nullptr;
    return window;
}

bool prepare_pc_memory() {
    return prepare_cpu_memory() && X86::host_mmu::prepare_resident_layout(&reserve_window);
}

#if EMUSYNE_HAS_CORE(pc)
bool register_pc_media(PC::core &pc) {
    for (const auto *buffer : {&pc.hdd_mapping, &pc.cdrom.disc.data}) {
        if (!buffer->ptr || !buffer->sz) continue;
        if (!identity_memory::add(buffer->ptr, buffer->sz)) return false;
    }
    return true;
}
#endif
#if EMUSYNE_HAS_CORE(xbox)
// The RAM write log (helpers/ram_write_log.h), as WHP's and KVM's boards attach it: pages the renderer read its
// textures from are armed read-only in the VM's tables, so that a later hand-over knows unchanged memory without
// hashing it again. The machine and its compiled code run inside the VM, where a store to an armed page faults into
// the memory layer; a thread outside it faults on nothing, so the APU's, a disc read's and every device's stores are
// noted (ram_write_log::note_host_store). EMUSYNE_RAM_WRITE_LOG=0: off.
bool register_xbox_media(XBOX::core &xbox) {
    if (ram_write_log_attached) return true;
    const char *setting = test_env("EMUSYNE_RAM_WRITE_LOG");
    if (setting && std::atoi(setting) == 0) return true;
    // Only where the machine's RAM is the memory layer's own, backed by the VM.
    const u8 *const ram = xbox.ram_data();
    if (std::none_of(state.files.begin(), state.files.end(), [&](const file_span &f) { return f.host == ram; })) return true;
    jsm::g_ram_write_log.attach(ram, XBOX::core::ram_size,
        {nullptr,
         [](void *, uint64_t *bits, size_t pages, bool *) { return X86::host_mmu::write_log_fetch(bits, pages); },
         // Armed by the CPU's own thread inside the VM (one page's translation dropped), not from here, the host's side of
         // the hand-over's service or the pull job's thread (every translation dropped): the marks say when.
         [](void *, const uint64_t *bits, size_t pages) { return X86::host_mmu::write_log_rearm_later(bits, pages); },
         true, true, // stores made outside the VM are not caught: the devices' are noted
         [](void *, uint64_t *bits, size_t pages) { return X86::host_mmu::write_log_armed_since(bits, pages); }});
    ram_write_log_attached = true;
    if (console_diagnostics) std::fprintf(stderr, "[el1] RAM write log on: %u MB\n", XBOX::core::ram_size >> 20);
    return true;
}
#endif
} // namespace el1
#endif
