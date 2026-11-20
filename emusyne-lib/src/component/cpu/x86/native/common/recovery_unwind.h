#pragma once
#include <cstdint>
namespace X86::native_recovery {
using unwind_fn = uint64_t (*)(uint64_t pc, const uint64_t *gprs) noexcept;
inline unwind_fn unwind_return_pc{};
}
