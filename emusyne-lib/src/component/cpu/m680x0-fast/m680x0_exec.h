#pragma once
#include <cstdlib>

#include "execution/entry_helpers.inc"

template<M68x_kinds cpukind>
template<bool do_debug>
void core<cpukind>::cycle()
{
    using cpu_policy = cpu_traits<cpukind>;
    using exc_policy = exception_policy<cpukind>;
    const UOP &u = uop_pool[uop_pc++];
    switch (u.op) {

#include "execution/prefetch.inc"
#include "execution/integer.inc"
#include "execution/flow_movem.inc"
#include "execution/memory.inc"
#include "execution/exception_bus.inc"
#include "execution/completion.inc"
#include "execution/system_010.inc"
#include "execution/integer_020.inc"
#include "execution/indexed_ea.inc"
#include "execution/flow_fault_tails.inc"
#include "execution/atomic_packed.inc"
#include "execution/fpu_dispatch.inc"
#include "execution/fault_refill_move16.inc"
#include "execution/fpu_transfer.inc"
#include "execution/mmu_fpu_state.inc"
    case UOP_PARKED:
        uop_pc--;
        break;

    default:
        assert(1 == 0);
        break;
    }
#ifdef M68K_E_CLOCK
    state.e_clock_count = (state.e_clock_count + 1) % 10;
#endif
}
