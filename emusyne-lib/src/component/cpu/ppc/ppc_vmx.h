#pragma once
#include <cstddef>

#include "ppc.h"

// The vector unit (ppc_vmx.cpp): Book I's vector facility (VMX, as the Xenon has it, with lvlx and
// its kin) and the Xenon's VMX128 extension. Its opcode entries are a table of their own, which
// ppc_ops.cpp's decoder takes in after its own.
namespace PPC::vmx {

extern const op_entry table[];
extern const size_t table_size;

} // namespace PPC::vmx
