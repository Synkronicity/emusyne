#pragma once
#include <cstdint>

namespace sysv_unwind {
// x86 encoding order: rax rcx rdx rbx rsp rbp rsi rdi r8..r15.
constexpr unsigned register_count = 16;
using stop_predicate = bool (*)(uint64_t pc, void *opaque) noexcept;

uint64_t walk(uint64_t pc, const uint64_t *gprs, bool pc_is_return, stop_predicate stop,
              void *opaque) noexcept;

uint64_t walk_from_here(stop_predicate stop, void *opaque) noexcept;

inline uint64_t return_pc(uint64_t pc, const uint64_t *gprs, stop_predicate stop,
                          void *opaque) noexcept {
    return gprs ? walk(pc, gprs, false, stop, opaque) : walk_from_here(stop, opaque);
}
}
