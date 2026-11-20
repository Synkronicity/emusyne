#include "emusyne_build_config.h"

#if EMUSYNE_HAS_X86(v80686_p2)
#include "x86_core.inc"

namespace X86 {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
template core<v80686_p2>::cached_insfunc core<v80686_p2>::select_ci_block_entry<true, false>(const decoded_block &) const;
template core<v80686_p2>::cached_insfunc core<v80686_p2>::select_ci_block_entry<true, true>(const decoded_block &) const;
template void core<v80686_p2>::cached_block_prefix_entry<false, false>(
    core<v80686_p2> *, core<v80686_p2>::decoded_cell *);
template void core<v80686_p2>::cached_block_prefix_entry<false, true>(
    core<v80686_p2> *, core<v80686_p2>::decoded_cell *);
template void core<v80686_p2>::cached_block_prefix_entry<true, false>(
    core<v80686_p2> *, core<v80686_p2>::decoded_cell *);
template void core<v80686_p2>::cached_block_prefix_entry<true, true>(
    core<v80686_p2> *, core<v80686_p2>::decoded_cell *);
template void core<v80686_p2>::cached_block_prefix_entry<false, false, true>(
    core<v80686_p2> *, core<v80686_p2>::decoded_cell *);
template void core<v80686_p2>::cached_block_prefix_entry<false, true, true>(
    core<v80686_p2> *, core<v80686_p2>::decoded_cell *);
#endif
template struct core<v80686_p2>;
} // namespace X86
#endif
