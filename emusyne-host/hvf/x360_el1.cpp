// The Xbox 360 at EL1 (2026-12-01). First step: the interpreter runs resident unchanged. Its memory
// is ordinary heap (the identity-mapped arena), so nothing is mapped here yet; the cached
// interpreter's windows and dispatch aperture will be reserved in prepare and backed in install.
// A fault nobody owns stops with where it happened.
#include "x360_el1.h"
#include "el1_host.h"
#include "el1_code_memory.h"
#include "el1_heap_memory.h"
#include "el1_identity_memory.h"

#if defined(__APPLE__) && defined(__aarch64__)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>

namespace el1 {
namespace {
struct adapter {
    fault_context pending{};
    uint64_t pending_address{};
    uint64_t pending_syndrome{};
    jsm_system *machine{};
} state;

bool common_ready = false;
bool ensure_common() {
    if (common_ready) return true;
    if (!identity_memory::capture_startup() || !heap_memory::initialize() || !code_memory::initialize()) return false;
    common_ready = true;
    return true;
}

[[noreturn]] void fault_continuation(adapter *adapter_state) {
    const fault_context &saved = adapter_state->pending;
    Dl_info symbol_info{};
    dladdr(reinterpret_cast<void *>(saved.pc), &symbol_info);
    const char *file = symbol_info.dli_fname && std::strrchr(symbol_info.dli_fname, '/')
        ? std::strrchr(symbol_info.dli_fname, '/') + 1 : "?";
    std::fprintf(stderr, "[el1-x360] unowned fault address=%llx syndrome=%llx pc=%llx (%s+%#llx in %s)\n",
                 static_cast<unsigned long long>(adapter_state->pending_address),
                 static_cast<unsigned long long>(adapter_state->pending_syndrome),
                 static_cast<unsigned long long>(saved.pc),
                 symbol_info.dli_sname ? symbol_info.dli_sname : "?",
                 static_cast<unsigned long long>(saved.pc - reinterpret_cast<uint64_t>(symbol_info.dli_saddr)),
                 file);
    std::abort();
}

bool fault(void *opaque, uint64_t address, uint64_t syndrome, fault_context &context) {
    auto &adapter_state = *static_cast<adapter *>(opaque);
    adapter_state.pending = context;
    adapter_state.pending_address = address;
    adapter_state.pending_syndrome = syndrome;
    resume_in_c(context, &adapter_state, &fault_continuation);
    return true;
}
} // namespace

bool prepare_x360_memory() {
    return ensure_common();
}

bool install_x360_memory(jsm_system &machine) {
    state.machine = &machine;
    const resident_memory_backend memory{&state, &fault};
    if (!set_resident_memory_backend(&memory)) return false;
    std::fprintf(stderr, "[el1-x360] resident backend installed\n");
    return true;
}

void remove_x360_memory() {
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
bool prepare_x360_memory() { return false; }
bool install_x360_memory(jsm_system &) { return false; }
void remove_x360_memory() {}
}
#endif
