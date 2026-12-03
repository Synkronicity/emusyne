#include "dc_fastmem.h"

#if !((defined(__aarch64__) || (defined(__x86_64__) && defined(__linux__))) && (defined(__APPLE__) || defined(__linux__))) && !(defined(_WIN32) && defined(__x86_64__))
namespace dc_fastmem {
u8 *setup(SH4::core *, void *, u8 **ram_out) {
    *ram_out = nullptr;
    return nullptr;
}

void teardown(u8 *) {}

u8 *setup_mmu(SH4::core *, void *, u8 **ram_out, u8 **win_out) {
    *ram_out = nullptr;
    *win_out = nullptr;
    return nullptr;
}

void teardown_mmu() {}
void *mmu_set_asid(u32) { return nullptr; }
void mmu_map_page(u32, u32, u8, u32) {}
void mmu_unmap_page(u32, u32) {}
void mmu_flush() {}
void set_ti_lazy(bool) {}
void hostmmu_stats(hm_stats &out) { out = hm_stats{}; }
void set_codeprot(bool) {}
u8 codeprot_protect(u32, u32) { return 0; }
bool codeprot_write(u32) { return false; }
bool codeprot_take_flush() { return false; }
}
#endif

#if !((defined(__aarch64__) || (defined(__x86_64__) && defined(__linux__))) && (defined(__APPLE__) || defined(__linux__)))
namespace dc_fastmem {
void set_el1_window(void *) {}
bool install_mapping_backend(const host_memory::mapping_backend &) { return false; }
i32 el1_ram_fd() { return -1; }
bool el1_active() { return false; }
void *el1_ram_base() { return nullptr; }
host_memory::fault_result window_fault(void *, u64, host_memory::fault_access, host_memory::host_fault_context &) {
    return host_memory::fault_result::not_ours;
}
void *resident_entry() { return nullptr; }
void set_el1_mmu_backend(void *, el1_mmu_asid_fn, el1_mmu_map_fn,
                         el1_mmu_unmap_fn, el1_mmu_flush_fn) {}

u8 *relayout_el1(u8 **win, u8 **ram) {
    *win = nullptr;
    *ram = nullptr;
    return nullptr;
}
}
#endif
