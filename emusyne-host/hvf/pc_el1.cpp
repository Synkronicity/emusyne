#include "pc_el1.h"
#include "emusyne_build_config.h"
#include "el1_host.h"
#include "el1_code_memory.h"
#include "el1_heap_memory.h"
#include "el1_identity_memory.h"
#include "pc_window_reservation.h"
#include "x86_resident.h"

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
#include "component/timing/dynamic_host.h"
#include "helpers/work_pool.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

namespace el1 {
namespace {
using x86_resident::alias_bytes;
using x86_resident::alias_capacity;
using x86_resident::file_span;
using x86_resident::alias_span;
using x86_resident::release_aliases;
struct adapter {
    std::vector<file_span> files;
    uint8_t *alias_pool{};
    std::array<alias_span, alias_capacity> aliases{};
    size_t aliases_used{};
    std::array<uint16_t, alias_capacity> free_slots{};
    size_t free_count{};
} state;

struct continuation {
    cpu_fault_handler handler{};
    void *opaque{};
    fault_context pending{};
    uint64_t pending_address{};
    uint64_t pending_syndrome{}; // ESR_EL1: its WnR is the fault's direction
} faults;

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

bool backing(void *opaque, int fd, uint64_t offset, void *address, size_t bytes) {
    auto &s = *static_cast<adapter *>(opaque);
    if (!add_resident_memory_backing(address, bytes)) {
        std::fprintf(stderr, "[el1-pc] cannot register backing %p + %zu (fd=%d offset=%llu)\n",
                     address, bytes, fd, static_cast<unsigned long long>(offset));
        return false;
    }
    s.files.push_back({fd, offset, static_cast<uint8_t *>(address), bytes});
    return true;
}

bool window(void *, void *address, size_t bytes) {
    if (add_resident_memory_window(address, bytes)) return true;
    std::fprintf(stderr, "[el1-pc] cannot register window %p + %zu\n", address, bytes);
    return false;
}

int unmap(void *opaque, void *pointer, size_t bytes) {
    auto &s = *static_cast<adapter *>(opaque);
    const auto address = reinterpret_cast<uint64_t>(pointer);
    if (!unmap_resident_memory(address, bytes)) return -1;
    release_aliases(s, address, bytes);
    return 0;
}

int protect(void *, void *address, size_t bytes, int prot) {
    return protect_resident_memory(reinterpret_cast<uint64_t>(address), bytes,
                                    prot & PROT_READ, prot & PROT_WRITE) ? 0 : -1;
}

void *map(void *opaque, void *pointer, size_t bytes, int prot, int flags,
           int fd, uint64_t offset) {
    auto &s = *static_cast<adapter *>(opaque);
    const auto address = reinterpret_cast<uint64_t>(pointer);
    if (!(flags & MAP_FIXED)) {
        if (pointer || fd >= 0 || prot != PROT_NONE) return MAP_FAILED;
        void *reserved = reserve_window(bytes);
        if (reserved == MAP_FAILED) return reserved;
        if (!add_resident_memory_window(reserved, bytes) &&
            !unmap_resident_memory(reinterpret_cast<uint64_t>(reserved), bytes)) {
            std::fprintf(stderr, "[el1-pc] unsupported context VA reservation %p + %zu\n",
                         reserved, bytes);
            std::abort();
        }
        return reserved;
    }
    if (prot == PROT_NONE) return unmap(opaque, pointer, bytes) ? MAP_FAILED : pointer;
    if (fd >= 0) {
        for (const auto &f : s.files) {
            if (f.fd != fd || offset < f.offset || offset - f.offset >= f.bytes ||
                bytes > f.bytes - (offset - f.offset)) continue;
            if (!map_resident_memory(address, f.host + (offset - f.offset), bytes,
                                      prot & PROT_WRITE)) return MAP_FAILED;
            release_aliases(s, address, bytes);
            return pointer;
        }
        return MAP_FAILED;
    }
    if (!(flags & MAP_ANON) || bytes != alias_bytes || prot != (PROT_READ | PROT_WRITE))
        return MAP_FAILED;
    if (unmap(opaque, pointer, bytes) || !s.free_count) return MAP_FAILED;
    const auto slot = s.free_slots[--s.free_count];
    if (!map_resident_memory(address, s.alias_pool + slot * alias_bytes, bytes, true)) {
        s.free_slots[s.free_count++] = slot;
        return MAP_FAILED;
    }
    auto where = std::lower_bound(s.aliases.begin(), s.aliases.begin() + s.aliases_used,
        address, [](const alias_span &a, uint64_t va) { return a.address < va; });
    const size_t index = static_cast<size_t>(where - s.aliases.begin());
    std::memmove(s.aliases.data() + index + 1, s.aliases.data() + index,
                 (s.aliases_used - index) * sizeof(alias_span));
    s.aliases[index] = {address, slot, 0xff};
    s.aliases_used++;
    return pointer;
}

[[noreturn]] void fault_continuation(continuation *s) {
    fault_context saved = s->pending;
    const uint64_t address = s->pending_address;
    if (!s->handler(s->opaque, address, saved)) {
        std::fprintf(stderr, "[el1-pc] unowned fault address=%llx pc=%llx%s\n",
                     static_cast<unsigned long long>(address), static_cast<unsigned long long>(saved.pc),
                     code_memory::contains(saved.pc, 4) ? " (generated code)" : "");
        if (!code_memory::contains(saved.pc, 4)) {
            Dl_info di{};
            dladdr(reinterpret_cast<void *>(saved.pc), &di);
            std::fprintf(stderr, "[el1-pc]   pc is %s+%#llx in %s\n", di.dli_sname ? di.dli_sname : "?",
                         static_cast<unsigned long long>(saved.pc - reinterpret_cast<uint64_t>(di.dli_saddr)),
                         di.dli_fname && std::strrchr(di.dli_fname, '/') ? std::strrchr(di.dli_fname, '/') + 1 : "?");
        }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        for (size_t n = 0; n < saved.gpr.size(); ++n)
            std::fprintf(stderr, "[el1-pc] x%zu=%016llx\n", n,
                         static_cast<unsigned long long>(saved.gpr[n]));
        std::fprintf(stderr, "[el1-pc] sp=%016llx pstate=%016llx\n",
                     static_cast<unsigned long long>(saved.sp),
                     static_cast<unsigned long long>(saved.pstate));
        if ((saved.pc & 3u) == 0 && saved.pc >= 64 &&
            code_memory::contains(saved.pc - 64, 128)) {
            for (size_t n = 0; n < 32; ++n) {
                const uintptr_t at = saved.pc - 64 + n * sizeof(uint32_t);
                uint32_t word{};
                std::memcpy(&word, reinterpret_cast<const void *>(at), sizeof(word));
                std::fprintf(stderr, "[el1-pc] code %016llx: %08x%s\n",
                             static_cast<unsigned long long>(at), word,
                             at == saved.pc ? " <- pc" : "");
            }
        }
        const uint64_t carrier = saved.gpr[24];
        if ((carrier & 3u) == 0 && carrier >= 16 &&
            code_memory::contains(carrier - 16, 32)) {
            for (size_t n = 0; n < 8; ++n) {
                const uintptr_t at = carrier - 16 + n * sizeof(uint32_t);
                uint32_t word{};
                std::memcpy(&word, reinterpret_cast<const void *>(at), sizeof(word));
                std::fprintf(stderr, "[el1-pc] x24-code %016llx: %08x%s\n",
                             static_cast<unsigned long long>(at), word,
                             at == carrier ? " <- x24" : "");
            }
        }
#endif
        std::abort();
    }
    el1_resume_fault_context(&saved);
}

bool fault(void *opaque, uint64_t address, uint64_t syndrome, fault_context &context) {
    auto &s = *static_cast<continuation *>(opaque);
    s.pending = context;
    s.pending_address = address;
    s.pending_syndrome = syndrome;
    context.gpr[0] = reinterpret_cast<uint64_t>(&s);
    context.pc = reinterpret_cast<uint64_t>(&fault_continuation);
    // A normal C prologue must not overwrite the interrupted leaf's red zone.
    context.sp -= 128;
    return true;
}

bool pc_fault(void *, uint64_t address, fault_context &saved) {
    return X86::host_mmu::handle_resident_fault(address, saved.gpr.data(), saved.pc,
                                              saved.simd_low.data(), &saved.pc, &saved.pstate, nullptr,
                                              ((faults.pending_syndrome >> 6) & 1) << 1);
}
}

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

bool install_cpu_faults(cpu_fault_handler handler, void *opaque) {
    if (!handler) return false;
    faults.handler = handler;
    faults.opaque = opaque;
    const resident_memory_backend memory{&faults, &fault};
    return set_resident_memory_backend(&memory);
}

bool prepare_pc_memory() {
    return prepare_cpu_memory() && X86::host_mmu::prepare_resident_layout(&reserve_window);
}

bool install_pc_memory() {
    g_work_pool.start_default();
    if (!g_work_pool.prepare_workers(&heap_memory::register_current_allocations)) return false;
    g_work_pool.seal_size();
    state.files.reserve(8);
    state.alias_pool = static_cast<uint8_t *>(::mmap(nullptr, alias_bytes * alias_capacity,
        PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0));
    if (state.alias_pool == MAP_FAILED ||
        !add_resident_memory_backing(state.alias_pool, alias_bytes * alias_capacity)) return false;
    for (size_t n = 0; n < alias_capacity; n++) state.free_slots[n] = static_cast<uint16_t>(n);
    state.free_count = alias_capacity;
    if (!install_cpu_faults(&pc_fault, nullptr)) return false;
    const X86::host_mmu::mapping_backend mappings{
        &state, &backing, &window, &map, &protect, &unmap};
    return X86::host_mmu::install_mapping_backend(mappings);
}

namespace {
void dynamic_wait_until(uint64_t counter) {
    schedule_service_timer(counter);
    while (guest_counter() < counter) asm volatile("wfi" ::: "memory");
}
#if EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox)
DYNAMIC::host_timer el1_host_timer(uint64_t hz) {
    DYNAMIC::host_timer host;
    host.counter = &guest_counter;
    host.thread_counter = &host_thread_counter;
    host.counter_hz = hz;
    host.arm = &schedule_service_timer;
    host.disarm = &unschedule_service_timer;
    host.wait_until = &dynamic_wait_until;
    host.unprotect_checkpoint = &unprotect_checkpoint;
    host.watchdog_ticks = std::max<uint64_t>(1, hz / 50'000);
    // M4: a sleep wakes 5-10 us late, rarely 50: WFI, the host thread's real-time wait.
    host.hold_spin_ticks = hz * 50 / 1'000'000;
    return host;
}

template<class Cpu>
bool take_checkpoint(Cpu &cpu, const u8 *page, uint64_t address, fault_context &context, u64 &hits) {
    const auto offset = static_cast<u32>(address - reinterpret_cast<uint64_t>(page));
    hits++;
    if (offset == X86::dynamic_exit_checkpoint_offset) {
        const uint64_t exit = cpu.native_checkpoint_exit(context.pc);
        if (!exit) return false;
        context.pc = exit;
    } else cpu.dynamic_checkpoint(offset, context.pc, context.gpr.data());
    unprotect_checkpoint();
    return true;
}
#endif
#if EMUSYNE_HAS_CORE(pc)
uint64_t dynamic_timer(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    auto *core = static_cast<PC::core *>(opaque);
    return core->dynamic_timer_interrupt(pc, counter, code_memory::contains(pc, 4), registers);
}

bool dynamic_checkpoint(void *opaque, uint64_t address, fault_context &context) {
    auto *core = static_cast<PC::core *>(opaque);
    const u8 *const page = core->cpu.checkpoint_page();
    return core->cpu.visit(
        [&](auto &cpu) { return take_checkpoint(cpu, page, address, context, core->dynamic_service.checkpoints); });
}
#endif
}

#if EMUSYNE_HAS_CORE(pc)
bool install_pc_dynamic(PC::core *pc) {
    if (!pc) return false;
    const uint64_t hz = guest_counter_frequency();
    if (!hz) return false;
    u8 *const page = pc->cpu.checkpoint_page();
    if (!page || !set_checkpoint_page(page, &dynamic_checkpoint, pc)) return false;
    pc->clock.host = el1_host_timer(hz);
    set_timer_handler(&dynamic_timer, pc);
    pc->dynamic_host_ready = true;
    return true;
}
#endif

#if EMUSYNE_HAS_CORE(xbox)
namespace {
uint64_t xbox_dynamic_timer(void *opaque, uint64_t pc, uint64_t counter, const timer_registers &registers) {
    auto *xbox = static_cast<XBOX::core *>(opaque);
    const bool generated = code_memory::contains(pc, 4);
    if (generated && xbox->dynamic_in_place_wanted() && xbox->cpu.native_guest_code(pc) &&
        registers.enter_in_place())
        return 0;
    return xbox->dynamic_timer_interrupt(pc, counter, generated, registers);
}

void xbox_in_place(void *opaque, const fault_context &context) {
    struct { bool protect_checkpoint() const { return false; } } registers;
    if (const uint64_t next = static_cast<XBOX::core *>(opaque)->dynamic_in_place(context.pc, registers))
        schedule_service_timer(next);
}

bool xbox_dynamic_checkpoint(void *opaque, uint64_t address, fault_context &context) {
    auto *xbox = static_cast<XBOX::core *>(opaque);
    return take_checkpoint(xbox->cpu, xbox->checkpoint_page(), address, context, xbox->dynamic.checkpoints);
}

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
    if (!heap_memory::register_current_allocations())
        std::fprintf(stderr, "[el1] the APU thread's heap could not be registered with the VM\n");
}
}

static int xbox_host_call(int (*fn)(void *), void *context) {
    host_call_request request{fn, context};
    return call_host_service(host_service::host_call, &request);
}

bool install_xbox_dynamic(XBOX::core *xbox) {
    if (!xbox) return false;
    const uint64_t hz = guest_counter_frequency();
    if (!hz) return false;
    u8 *const page = xbox->checkpoint_page();
    if (!page || !set_checkpoint_page(page, &xbox_dynamic_checkpoint, xbox)) return false;
    xbox->dynamic.host = el1_host_timer(hz);
    set_in_place_service(&xbox_in_place, xbox);
    set_timer_handler(&xbox_dynamic_timer, xbox);
    xbox->set_apu_thread_host(&apu_thread_wait, &apu_thread_setup, nullptr, &dsp_sleep, &dsp_wake);
    xbox->host_call = &xbox_host_call;
    xbox->dynamic_host_ready = true;
    xbox->start_apu_thread();
    return true;
}
#endif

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
bool register_xbox_media(XBOX::core &) { return true; }
#endif

void remove_pc_memory() {
    set_timer_handler(nullptr, nullptr);
    set_in_place_service(nullptr, nullptr);
    set_checkpoint_page(nullptr, nullptr, nullptr);
    X86::host_mmu::remove_mapping_backend();
    const auto stats = get_resident_memory_stats();
    std::fprintf(stderr, "[el1-pc] resident faults=%llu mapped-pages=%llu tables=%llu "
                         "private-aperture-pages=%zu\n",
        static_cast<unsigned long long>(stats.faults),
        static_cast<unsigned long long>(stats.mappings),
        static_cast<unsigned long long>(stats.table_bytes), state.aliases_used);
    if (restartable()) {
        if (state.alias_pool) ::munmap(state.alias_pool, alias_bytes * alias_capacity);
        state = adapter{};
        faults = continuation{};
    }
}
} // namespace el1
#endif
