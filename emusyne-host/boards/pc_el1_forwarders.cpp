#include "pc_el1.h"
#include "emusyne_build_config.h"
#include "el1_host.h"

#if defined(EMUSYNE_HAS_WHP)
#include "pc_whp.h"
#include "whp_heap_memory.h"
#if EMUSYNE_HAS_CORE(xbox)
#include "system/xbox/xbox_bus.h"
#endif
namespace el1 {
bool prepare_pc_memory() { return whp::heap_memory::initialize() && whp::prepare_pc_memory(); }
bool install_pc_memory() { return whp::install_pc_memory(); }
void remove_pc_memory() { whp::remove_pc_memory(); }
#if EMUSYNE_HAS_CORE(pc)
bool install_pc_dynamic(PC::core *pc) { return whp::install_pc_dynamic(pc); }
bool register_pc_media(PC::core &pc) { return whp::register_pc_media(pc); }
#endif
#if EMUSYNE_HAS_CORE(xbox)
static int xbox_host_call(int (*fn)(void *), void *context) {
    host_call_request request{fn, context};
    return call_host_service(host_service::host_call, &request);
}

bool install_xbox_dynamic(XBOX::core *xbox) {
    if (!whp::install_xbox_dynamic(xbox)) return false;
    xbox->host_call = &xbox_host_call;
    return true;
}

bool register_xbox_media(XBOX::core &xbox) { return whp::register_xbox_media(xbox); }
#endif
bool prepare_cpu_memory() { return whp::heap_memory::initialize() && whp::prepare_cpu_memory(); }
void *reserve_resident_window(size_t bytes) { return whp::reserve_resident_window(bytes); }
bool install_cpu_faults(cpu_fault_handler handler, void *opaque) { return whp::install_cpu_faults(handler, opaque); }
}
#elif defined(EMUSYNE_HAS_KVM)
#include "pc_kvm.h"
#if EMUSYNE_HAS_CORE(xbox)
#include "system/xbox/xbox_bus.h"
#endif
namespace el1 {
bool prepare_pc_memory() { return kvm::prepare_pc_memory(); }
bool install_pc_memory() { return kvm::install_pc_memory(); }
void remove_pc_memory() { kvm::remove_pc_memory(); }
#if EMUSYNE_HAS_CORE(pc)
bool install_pc_dynamic(PC::core *pc) { return kvm::install_pc_dynamic(pc); }
bool register_pc_media(PC::core &pc) { return kvm::register_pc_media(pc); }
#endif
#if EMUSYNE_HAS_CORE(xbox)
static int xbox_host_call(int (*fn)(void *), void *context) {
    host_call_request request{fn, context};
    return call_host_service(host_service::host_call, &request);
}

bool install_xbox_dynamic(XBOX::core *xbox) {
    if (!kvm::install_xbox_dynamic(xbox)) return false;
    xbox->host_call = &xbox_host_call;
    return true;
}

bool register_xbox_media(XBOX::core &xbox) { return kvm::register_xbox_media(xbox); }
#endif
bool prepare_cpu_memory() { return false; }
void *reserve_resident_window(size_t) { return nullptr; }
bool install_cpu_faults(cpu_fault_handler, void *) { return false; }
}
#else
namespace el1 {
bool prepare_pc_memory() { return false; }
bool install_pc_memory() { return false; }
void remove_pc_memory() {}
#if EMUSYNE_HAS_CORE(pc)
bool install_pc_dynamic(PC::core *) { return false; }
bool register_pc_media(PC::core &) { return false; }
#endif
#if EMUSYNE_HAS_CORE(xbox)
bool install_xbox_dynamic(XBOX::core *) { return false; }
bool register_xbox_media(XBOX::core &) { return false; }
#endif
bool prepare_cpu_memory() { return false; }
void *reserve_resident_window(size_t) { return nullptr; }
bool install_cpu_faults(cpu_fault_handler, void *) { return false; }
}
#endif
