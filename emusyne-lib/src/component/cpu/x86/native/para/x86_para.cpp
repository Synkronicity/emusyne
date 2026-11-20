#include "../../x86.h"
#include "emusyne_build_config.h"
#include "../../x86_internal.h"
#include "../mir/cold_exit_sharing.h"
#include "../native_jit.h"
#include "x64_integer_emitter.h"
#include "x64_compile_filter.h"
#include "helpers/test_env.h"

namespace X86 {
#if EMUSYNE_HAS_X86(v8086)
extern template struct core<v8086>;
#endif
#if EMUSYNE_HAS_X86(v80286)
extern template struct core<v80286>;
#endif
#if EMUSYNE_HAS_X86(v80386)
extern template struct core<v80386>;
#endif
#if EMUSYNE_HAS_X86(v80486)
extern template struct core<v80486>;
#endif
#if EMUSYNE_HAS_X86(v80586)
extern template struct core<v80586>;
#endif
#if EMUSYNE_HAS_X86(v80686_p2)
extern template struct core<v80686_p2>;
#endif
#if EMUSYNE_HAS_X86(v80686_p3)
extern template struct core<v80686_p3>;
#endif

#include "x64_integer_bridge.inc"
#include "x64_transition_emitters.inc"

#if EMUSYNE_HAS_X86(v8086)
template bool x86_native_jit<v8086>::emit_para_integer_block(ectx &);
template bool x86_native_jit<v8086>::compile_pinned_integer(MIR_context_t, state *, native_block *, size_t);
template void *x86_native_jit<v8086>::make_x64_flags_entry(MIR_context_t, state *, void *, bool, bool);
template void x86_native_jit<v8086>::build_x64_flags_release(MIR_context_t, state *);
#endif
#if EMUSYNE_HAS_X86(v80286)
template bool x86_native_jit<v80286>::emit_para_integer_block(ectx &);
template bool x86_native_jit<v80286>::compile_pinned_integer(MIR_context_t, state *, native_block *, size_t);
template void *x86_native_jit<v80286>::make_x64_flags_entry(MIR_context_t, state *, void *, bool, bool);
template void x86_native_jit<v80286>::build_x64_flags_release(MIR_context_t, state *);
#endif
#if EMUSYNE_HAS_X86(v80386)
template bool x86_native_jit<v80386>::emit_para_integer_block(ectx &);
template bool x86_native_jit<v80386>::compile_pinned_integer(MIR_context_t, state *, native_block *, size_t);
template void *x86_native_jit<v80386>::make_x64_flags_entry(MIR_context_t, state *, void *, bool, bool);
template void x86_native_jit<v80386>::build_x64_flags_release(MIR_context_t, state *);
#endif
#if EMUSYNE_HAS_X86(v80486)
template bool x86_native_jit<v80486>::emit_para_integer_block(ectx &);
template bool x86_native_jit<v80486>::compile_pinned_integer(MIR_context_t, state *, native_block *, size_t);
template void *x86_native_jit<v80486>::make_x64_flags_entry(MIR_context_t, state *, void *, bool, bool);
template void x86_native_jit<v80486>::build_x64_flags_release(MIR_context_t, state *);
#endif
#if EMUSYNE_HAS_X86(v80586)
template bool x86_native_jit<v80586>::emit_para_integer_block(ectx &);
template bool x86_native_jit<v80586>::compile_pinned_integer(MIR_context_t, state *, native_block *, size_t);
template void *x86_native_jit<v80586>::make_x64_flags_entry(MIR_context_t, state *, void *, bool, bool);
template void x86_native_jit<v80586>::build_x64_flags_release(MIR_context_t, state *);
#endif
#if EMUSYNE_HAS_X86(v80686_p2)
template bool x86_native_jit<v80686_p2>::emit_para_integer_block(ectx &);
template bool x86_native_jit<v80686_p2>::compile_pinned_integer(MIR_context_t, state *, native_block *, size_t);
template void *x86_native_jit<v80686_p2>::make_x64_flags_entry(MIR_context_t, state *, void *, bool, bool);
template void x86_native_jit<v80686_p2>::build_x64_flags_release(MIR_context_t, state *);
#endif
#if EMUSYNE_HAS_X86(v80686_p3)
template bool x86_native_jit<v80686_p3>::emit_para_integer_block(ectx &);
template bool x86_native_jit<v80686_p3>::compile_pinned_integer(MIR_context_t, state *, native_block *, size_t);
template void *x86_native_jit<v80686_p3>::make_x64_flags_entry(MIR_context_t, state *, void *, bool, bool);
template void x86_native_jit<v80686_p3>::build_x64_flags_release(MIR_context_t, state *);
#endif

} // namespace X86
