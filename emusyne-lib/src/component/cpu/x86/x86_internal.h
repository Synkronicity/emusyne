#pragma once

#include "helpers/int.h"

namespace X86 {

enum aluops {
    ALU_add = 0,
    ALU_or = 1,
    ALU_adc = 2,
    ALU_sbb = 3,
    ALU_and = 4,
    ALU_sub = 5,
    ALU_xor = 6,
    ALU_cmp = 7,
};

enum shiftops {
    SH_rol = 0,
    SH_ror = 1,
    SH_rcl = 2,
    SH_rcr = 3,
    SH_shl = 4,
    SH_shr = 5,
    SH_setmo = 6, // undocumented SHL alias on 8086
    SH_sar = 7,
};

inline u8 parity_table[256];
inline bool parity_table_built = false;

} // namespace X86
