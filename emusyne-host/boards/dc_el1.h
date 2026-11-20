#pragma once
namespace DREAMCAST { struct core; }
namespace el1 {
bool prepare_dc_memory();
bool install_dc_memory(DREAMCAST::core &dc);
void remove_dc_memory();
}
