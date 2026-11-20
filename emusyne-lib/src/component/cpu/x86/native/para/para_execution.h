#pragma once
#include "../../execution_config.h"
#include <cstdlib>
#include <cstring>
#include "helpers/test_env.h"

namespace X86 {
// the Xbox kernel boots on a based or limited CS
inline void apply_para_execution(execution_config &execution, bool para, bool segmented) {
#if defined(EMUSYNE_X64_PARA)
    if (const char *value = test_env("PC_CI_PARA")) para = !std::strcmp(value, "1");
    execution.para = para;
    if (!para) return;
    const char *regions = test_env("PC_CI_PARA_REGIONS");
    execution.shared_cfg = !regions || std::strcmp(regions, "0") != 0;
    if (!execution.instruction_limit) execution.instruction_limit = 64;
    execution.kernel_hot_view = true;
    execution.para_segmented = segmented;
#else
#endif
}
}
