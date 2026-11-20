#pragma once
#include <array>
#include <atomic>
#include <csetjmp>
#include <string>
#include "helpers/int.h"

namespace X86 {

#if defined(PC_CODE_WRITE_CENSUS)
inline u64 *census_resolver_hist{};
inline u32 *census_resolver_tag{};
#endif


const char *core_build_compiler();
const char *core_build_configuration();
inline constexpr u32 dynamic_exit_checkpoint_offset = 4096 - 40;
struct native_policy_snapshot {
    u32 schema{2};
    std::string text;
};
#if defined(PC_CI_RUNTIME_PROFILES)
struct block_onehit_guest_snapshot {
    u64 block_visits{}, block_cycles{}, singleton_identities{}, singleton_cycles{};
    u64 idle_cycles{}, clock_regressions{};
    u64 elapsed_guest_cycles{}, other_guest_cycles{};
    bool profile_enabled{}, native_coverage_complete{}, open_block{}, accounting_valid{};
};
#endif

struct native_hypercall_header {
    u64 calls{};
    u32 image_base{}, image_size{};
    u8 last_call{};
    bool registered{};
    u8 reserved[2]{};
    u32 driver_word{};
};
static_assert(sizeof(native_hypercall_header) == 24);

struct alignas(16) native_hypercall_area {
    static constexpr size_t capacity = 256;
    std::array<u8, capacity> bytes{};
};
static_assert(sizeof(native_hypercall_area) == native_hypercall_area::capacity);

enum class native_hypercall_store_kind : u8 { u32_value, bool_value, u8_value };
struct native_hypercall_store {
    u16 area_offset{};
    u8 argument{};
    native_hypercall_store_kind kind{};
};
struct native_hypercall_lookup {
    const u32 *values{};
    u16 area_offset{};
    u8 argument{};
    u8 fields{};
    u8 rows{};
    u8 valid_rows{};
    u8 default_row{};
};
struct native_hypercall_plan {
    static constexpr u32 max_stores = 7;
    native_hypercall_store store[max_stores]{};
    native_hypercall_lookup lookup{};
    u32 eax_value{};
    u16 eax_area_offset{UINT16_MAX};
    u8 stores{};
    u16 cycles{};
    bool terminal{};
    bool host_service{};
};
using x86_native_hypercall_plan_t = bool (*)(u8, native_hypercall_plan &);

#if defined(__clang__) && !defined(__apple_build_version__) && (__clang_major__ >= 21)
#define X86_PRESERVE_NONE [[clang::preserve_none]]
#else
#define X86_PRESERVE_NONE
#endif

#if defined(_WIN32)
struct fault_jmp_context { jmp_buf buf; };
#define X86_FAULT_SETJMP(ctx) setjmp((ctx).buf)
#define X86_FAULT_LONGJMP(ctx) longjmp((ctx).buf, 1)
#define X86_BLOCK_LONGJMP(ctx) longjmp((ctx).buf, 2)
#define X86_HOST_MMU_LONGJMP(ctx) longjmp((ctx).buf, 3)
#else
struct fault_jmp_context { sigjmp_buf buf; };
inline std::atomic<u64> host_fault_handler_thread{};
#define X86_FAULT_SETJMP(ctx) sigsetjmp((ctx).buf, 0)
#define X86_FAULT_LONGJMP(ctx) \
    (X86::host_fault_handler_thread.store(0, std::memory_order_relaxed), siglongjmp((ctx).buf, 1))
#define X86_BLOCK_LONGJMP(ctx) \
    (X86::host_fault_handler_thread.store(0, std::memory_order_relaxed), siglongjmp((ctx).buf, 2))
#define X86_HOST_MMU_LONGJMP(ctx) \
    (X86::host_fault_handler_thread.store(0, std::memory_order_relaxed), siglongjmp((ctx).buf, 3))
#endif

} // namespace X86
