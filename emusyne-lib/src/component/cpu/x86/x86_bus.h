#pragma once
#include <utility>
#include "helpers/int.h"
#include "x86_dispatch_sources.h"

namespace X86 {

typedef u8 (*x86_read8_t)(void *ptr, u32 addr);
typedef u16 (*x86_read16_t)(void *ptr, u32 addr);
typedef u32 (*x86_read32_t)(void *ptr, u32 addr);
typedef void (*x86_write8_t)(void *ptr, u32 addr, u8 val);
typedef void (*x86_write16_t)(void *ptr, u32 addr, u16 val);
typedef void (*x86_write32_t)(void *ptr, u32 addr, u32 val);
typedef u8 (*x86_in8_t)(void *ptr, u16 port);
typedef void (*x86_out8_t)(void *ptr, u16 port, u8 val);
typedef u16 (*x86_in16_t)(void *ptr, u16 port);
typedef void (*x86_out16_t)(void *ptr, u16 port, u16 val);
typedef u32 (*x86_in32_t)(void *ptr, u16 port);
typedef void (*x86_out32_t)(void *ptr, u16 port, u32 val);
struct x86_bus_access {
    x86_read8_t read8{};
    x86_read16_t read16{};
    x86_read32_t read32{};
    x86_write8_t write8{};
    x86_write16_t write16{};
    x86_write32_t write32{};
    x86_in8_t in8{};
    x86_in16_t in16{};
    x86_in32_t in32{};
    x86_out8_t out8{};
    x86_out16_t out16{};
    x86_out32_t out32{};
};
typedef u8 (*x86_intr_ack_t)(void *ptr);
typedef void (*x86_block_boundary_t)(void *ptr);
typedef void (*x86_host_mmu_flush_t)(void *ptr);
typedef void (*x86_host_mmu_invalidate_t)(void *ptr, u32 linear);
typedef void (*x86_host_mmu_internal_write_t)(void *ptr, u32 physical, bool before);
typedef void (*x86_host_mmu_code_page_t)(void *ptr, u32 physical_page);
typedef bool (*x86_host_mmu_track_page_table_t)(
    void *ptr, u32 structure_physical, u32 code_physical_page);
typedef bool (*x86_host_mmu_map_t)(void *ptr, u32 linear, u32 physical, bool write);
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    static constexpr u8 NATIVE_HOST_DISPATCH_BANK_CAPACITY = 4;
#if   defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    static constexpr u8 NATIVE_HOST_DISPATCH_BANKS = 4;
    static constexpr u8 NATIVE_HOST_DISPATCH_SEGMENTED_BANK = NATIVE_HOST_DISPATCH_BANKS - 1;
    static constexpr u64 NATIVE_HOST_DISPATCH_SEGMENTED_KEY = ~1ull;
#else
    static constexpr u8 NATIVE_HOST_DISPATCH_BANKS = 4;
#endif
    static_assert(NATIVE_HOST_DISPATCH_BANKS <= NATIVE_HOST_DISPATCH_BANK_CAPACITY);
    static constexpr u64 NATIVE_HOST_DISPATCH_BANK_BYTES = 1ull << 35;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    static constexpr u8 NATIVE_HOST_DISPATCH_HOT_BANK = 0;
    static constexpr u8 NATIVE_HOST_DISPATCH_SLOW_BANK = NATIVE_HOST_DISPATCH_BANKS;
#endif
enum : u8 {
    HOST_DISPATCH_CODE_WRITE_COMMIT,
    HOST_DISPATCH_CODE_WRITE_BEGIN,
    HOST_DISPATCH_CODE_WRITE_CANCEL,
    HOST_DISPATCH_CODE_WRITE_REARM,
};
struct host_dispatch_validation_chain;
struct host_dispatch_validation_state {
    host_dispatch_validation_state *next{};
    host_dispatch_validation_chain *chain{};
    void **slot{};
    void *entry{};
    void *context{};
    u32 linear{};
    u8 bank{};
    u8 primary_invalid{}, suffix_invalid{}, rearm{};
    host_dispatch_validation_state() = default;
    host_dispatch_validation_state(const host_dispatch_validation_state &) = delete;
    host_dispatch_validation_state &operator=(const host_dispatch_validation_state &) = delete;
    void detach();
    void attach(host_dispatch_validation_chain *owner);
    ~host_dispatch_validation_state() { detach(); }
};
struct host_dispatch_validation_chain {
    host_dispatch_validation_state *first{};
    host_dispatch_validation_chain() = default;
    host_dispatch_validation_chain(const host_dispatch_validation_chain &) = delete;
    host_dispatch_validation_chain &operator=(const host_dispatch_validation_chain &) = delete;
    host_dispatch_validation_chain(host_dispatch_validation_chain &&other) noexcept {
        *this = std::move(other);
    }

    host_dispatch_validation_chain &operator=(host_dispatch_validation_chain &&other) noexcept {
        if (this == &other) return *this;
        clear();
        first = other.first;
        other.first = nullptr;
        for (auto *p = first; p; p = p->next) p->chain = this;
        return *this;
    }

    void clear() { while (first) first->detach(); }
    ~host_dispatch_validation_chain() { clear(); }
};
inline void host_dispatch_validation_state::detach() {
    if (!chain) return;
    auto **link = &chain->first;
    while (*link != this) link = &(*link)->next;
    *link = next;
    chain = nullptr;
    next = nullptr;
}

inline void host_dispatch_validation_state::attach(host_dispatch_validation_chain *owner) {
    if (chain == owner) return;
    detach();
    if (!owner) return;
    chain = owner;
    next = owner->first;
    owner->first = this;
}

typedef void *(*x86_host_dispatch_publish_t)(void *ptr, u8 bank, u32 linear, u32 physical,
                                              void *entry, void *fallback,
                                              void *validation, u32 byte_span,
                                              u32 *owner_version, u8 *owner_rearm,
                                              const host_dispatch_source_span *sources,
                                              u32 source_count,
                                              host_dispatch_validation_chain *validations);
typedef void (*x86_host_dispatch_invalidate_t)(void *ptr, u32 physical_page);
typedef void (*x86_host_dispatch_code_write_t)(void *ptr, u32 physical, u32 size,
                                                u32 version, u8 phase);
typedef bool (*x86_host_dispatch_invalidate_bank_t)(void *ptr, u8 bank);
typedef void (*x86_host_dispatch_invalidate_all_t)(void *ptr);
typedef void (*x86_host_dispatch_reset_t)(void *ptr);
#endif
// FERR# output. Driven when an unmasked FPU exception is reported and the CPU is not configured to
// take it internally as #MF: CR0.NE=0, or any pre-486 part, which has no NE bit. On a PC the
// chipset latches this into IRQ 13; a write to port 0xF0 clears the latch.
typedef void (*x86_ferr_t)(void *ptr, bool asserted);

} // namespace X86
