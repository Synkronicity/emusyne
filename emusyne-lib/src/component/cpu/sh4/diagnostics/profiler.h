#pragma once
#include <cstdint>
#include "helpers/dc_diag.h"

namespace SH4 { namespace sh4_jitprof {
#if DC_JIT_PROFILE
void register_block(void *code, uint32_t guest_pc, uint16_t n_insns);
void start();
bool want_ir_dump(uint32_t guest_pc);
#endif
} }
