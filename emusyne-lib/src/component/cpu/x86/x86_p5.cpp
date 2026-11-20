#include "emusyne_build_config.h"

#if EMUSYNE_HAS_X86(v80586)
#include "x86_core.inc"

namespace X86 {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
template core<v80586>::cached_insfunc core<v80586>::select_ci_block_entry<true, false>(const decoded_block &) const;
template core<v80586>::cached_insfunc core<v80586>::select_ci_block_entry<true, true>(const decoded_block &) const;
template void core<v80586>::cached_block_prefix_entry<false, false>(
    core<v80586> *, core<v80586>::decoded_cell *);
template void core<v80586>::cached_block_prefix_entry<false, true>(
    core<v80586> *, core<v80586>::decoded_cell *);
template void core<v80586>::cached_block_prefix_entry<true, false>(
    core<v80586> *, core<v80586>::decoded_cell *);
template void core<v80586>::cached_block_prefix_entry<true, true>(
    core<v80586> *, core<v80586>::decoded_cell *);
template void core<v80586>::cached_block_prefix_entry<false, false, true>(
    core<v80586> *, core<v80586>::decoded_cell *);
template void core<v80586>::cached_block_prefix_entry<false, true, true>(
    core<v80586> *, core<v80586>::decoded_cell *);
#endif
template struct core<v80586>;
} // namespace X86
#endif
