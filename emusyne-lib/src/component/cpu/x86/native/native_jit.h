#pragma once

#include <algorithm>
#include "../x86_native_region.h"
#include <atomic>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if defined(__x86_64__)
#include <x86intrin.h>
#endif
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif
#include "helpers/mir_error.h"
#include "helpers/work_pool.h"
#include "mir.h"
#include "common/code_allocator.h"
#include "common/report.h"
#include "baseline/stencil.h"
#include "para/x64_state.h"
#include "common/recovery_exception.h"
#include "helpers/test_env.h"
namespace X86::x64 { struct pinned_integer_artifact; }
#include "../x86_native_validator.h"
#include "mir-gen.h"

namespace X86 {


} // namespace X86

#include "common/abi.h"

namespace X86 {

#if defined(__aarch64__)
extern "C" void x86_native_div8u();
extern "C" void x86_native_div16u();
extern "C" void x86_native_div8s_p5();
extern "C" void x86_native_div16s_p5();
extern "C" void x86_native_div8s_p6();
extern "C" void x86_native_div16s_p6();
#endif

template<variants V>
struct x86_native_jit {
    using C = core<V>;
    using cell_t = typename C::decoded_cell;
    using block_t = typename C::decoded_block;
    using key_t = typename C::logical_block_key;
    using key_hash_t = typename C::logical_block_key_hash;

#include "common/state.inc"
#include "../diagnostics/native_admission.inl"
#include "common/mir_context.inc"
#include "common/dispatch.inc"
#include "common/admission.inc"
#include "common/helpers.inc"
#include "common/code_metadata.inc"
#if defined(__aarch64__)
#include "baseline/baseline.inc"
#include "baseline/baseline_templates.inc"
#endif
#include "../diagnostics/native_code_map.inc"
#include "common/layout.inc"

#include "mir/emitter.inc"
#include "mir/memory.inc"

#include "mir/emit_stack.inc"
#include "mir/emit_operands.inc"
#include "mir/emit_shift.inc"
#include "mir/emit_boundary.inc"
#include "mir/opcodes_x87.inc"
#include "mir/emit_x87_fast.inc"
#include "mir/opcodes.inc"

    static bool emit_para_integer_block(ectx &e);
    static bool compile_pinned_integer(MIR_context_t mc, state *st, native_block *nb, size_t ctx_index);
    template<class CellAt>
    static bool para_region_cells(u32 count, CellAt cell_at) {
        for (u32 n = 0; n < count; ++n) {
            const auto &c = cell_at(n);
            const u32 op = c.opcode, op2 = c.opcode2, sub = (c.modrm >> 3) & 7;
            if (c.rep || c.has_lock || !c.asize32) return false;
            bool ok;
            if (op == 0x0f)
                ok = (op2 >= 0x80 && op2 <= 0x8f && c.osize32) || (op2 >= 0x90 && op2 <= 0x9f) ||
                    (op2 >= 0x40 && op2 <= 0x4f) || op2 == 0xb6 || op2 == 0xb7 || op2 == 0xbe ||
                    op2 == 0xbf || op2 == 0xaf || op2 == 0xa3 || op2 == 0xab || op2 == 0xb3 ||
                    op2 == 0xbb || (op2 == 0xba && sub >= 4) || op2 == 0xa4 || op2 == 0xa5 ||
                    op2 == 0xac || op2 == 0xad || op2 == 0xbc || op2 == 0xbd ||
                    (op2 >= 0xc8 && op2 <= 0xcf) || op2 == 0x31;
            else if (op < 0x40) ok = (op & 7) < 6;
            else if (op < 0x60) ok = true; // INC/DEC, PUSH/POP r
            else if (op == 0x68 || op == 0x6a || op == 0x69 || op == 0x6b) ok = true;
            else if (op >= 0x70 && op <= 0x7f) ok = c.osize32;
            else if (op >= 0x80 && op <= 0x8b) ok = true;
            else if (op == 0x8d) ok = !c.ea.is_reg;
            else if (op >= 0x90 && op <= 0x99) ok = true;
            else if (op >= 0xa0 && op <= 0xa3) ok = true;
            else if (op == 0xa8 || op == 0xa9 || (op >= 0xb0 && op <= 0xbf)) ok = true;
            else if (op == 0xc0 || op == 0xc1 || (op >= 0xd0 && op <= 0xd3) || op == 0xc6 ||
                     op == 0xc7) ok = true;
            else if (op == 0xc2 || op == 0xc3 || op == 0xe8 || op == 0xe9 || op == 0xeb)
                ok = c.osize32;
            else if (op >= 0xd8 && op <= 0xdf) ok = true;
            else if (op == 0x9b) ok = true;
            else if (op == 0xf6 || op == 0xf7) ok = sub < 6;
            else if (op == 0xfe) ok = sub < 2;
            else if (op == 0xff) ok = sub < 2 || sub == 6 || ((sub == 2 || sub == 4) && c.osize32);
            else ok = false;
            if (!ok) return false;
        }
        return true;
    }
#include "mir/compiler.inc"
#include "common/catalog.inc"
#include "common/driver.inc"
#include "common/driver_sharing.inc"
#include "../diagnostics/native_frame_schedule.inc"
#include "common/workers.inc"
#include "common/tiering.inc"
};

} // namespace X86

#include "common/runtime.inl"
#include "common/tiering.inl"
#include "../diagnostics/native_report.inl"
