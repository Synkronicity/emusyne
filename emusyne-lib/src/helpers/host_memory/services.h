#pragma once
// The services a host gives the guests' memory, declared once; each host implements them in its
// own directory under emusyne-host. Host runtimes include this, so it stands alone.
#include <cstddef>
#include <cstdint>

namespace host_memory {
enum class instruction_set : uint8_t { aarch64, x86_64 };
// A remap is an edit of the host's own page tables, or a call into the kernel.
enum class remap_cost : uint8_t { page_table_edit, system_call };
enum class memory_ordering : uint8_t { tso_inherent, tso_selectable, absent };

struct capabilities {
    // Guest code runs inside a VM the emulator owns (HVF, WHP, KVM), not as host process code.
    bool resident{};
    instruction_set isa{};
    remap_cost remap{};
    memory_ordering ordering{};
    uint32_t host_page_bytes{};
    uint32_t granule_bytes{};
    // Zero when the host does not say.
    uint8_t address_bits{};
    uint8_t vcpus{};
    // The in-process mapping backend is built for this operating system.
    bool process_mapping{};
    bool in_place_service{};
    bool wake{};
    bool dirty_log{};
    bool exception_reflection{};
};

// mmap-shaped: a backing is a file (fd, offset) whose pages a window maps.
struct mapping_backend {
    void *opaque{};
    bool (*backing)(void *, int32_t fd, uint64_t offset, void *address, size_t bytes){};
    bool (*window)(void *, void *address, size_t bytes){};
    void *(*map)(void *, void *address, size_t bytes, int32_t protection, int32_t flags,
                 int32_t fd, uint64_t offset){};
    int32_t (*protect)(void *, void *address, size_t bytes, int32_t protection){};
    int32_t (*unmap)(void *, void *address, size_t bytes){};
    int32_t (*commit)(void *, void *address, size_t bytes){};
};

// Host memory mapped writable into a reserved window by address.
struct window_backend {
    bool (*resident)(){};
    void *(*reserve)(size_t bytes, void *at){};
    bool (*map)(uint64_t va, const void *backing, size_t bytes){};
    bool (*unmap)(uint64_t va, size_t bytes){};
};
} // namespace host_memory
