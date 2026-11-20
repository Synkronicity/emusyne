#pragma once
#include "helpers/int.h"
#include "helpers/jsm_string.h"
#include "helpers/debug.h"
#include "m680x0_generated_disasm.h"
namespace M68x {
template<M68x_kinds cpukind> struct core;
template<M68x_kinds cpukind> void disassemble(u32 PC, u16 IR, jsm_debug_read_trace &rt, jsm_string &out, jsm_string *ctxt_out, core<cpukind> *ctxt_core);
}
