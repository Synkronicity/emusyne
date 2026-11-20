#pragma once

#include "helpers/int.h"

namespace X86 {

struct host_dispatch_source_span {
    u32 physical_page{}, linear_page{}, begin{}, end{};
};

struct region_source_span {
    u32 offset{}, physical{}, length{};
};
static_assert(sizeof(region_source_span) == 12);
struct region_source_table {
    const region_source_span *spans{};
    const u32 *page_offsets{};
    u32 count{};
};

} // namespace X86
