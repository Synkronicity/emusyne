#pragma once

#include "helpers/int.h"
#include "helpers/debug.h"
#include "helpers/debugger/debugger.h"
#include "x86_traits.h"

namespace X86 {

// CS.D selects the default operand and address size; the 8086-286 opcode maps differ from IA-32.
struct dasm_mode {
    u32 cs_base{};
    bool code32{true}; // CS.D; ignored below the 386
    variants cpu{v80686_p3};
};

// EIP is advanced past the instruction, wrapping inside the 64K segment for 16-bit code.
u32 disassemble(u32 &EIP, const dasm_mode &mode, jsm_debug_read_trace &rt, jsm_string &out);

void disassemble_entry(const dasm_mode &mode, jsm_debug_read_trace &rt, disassembly_entry &entry);

}
