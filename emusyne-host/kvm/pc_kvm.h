#pragma once
namespace PC { struct core; }
namespace XBOX { struct core; }
namespace kvm {
bool prepare_pc_memory();
bool install_pc_memory();
bool register_pc_media(PC::core &);
bool register_xbox_media(XBOX::core &);
bool install_pc_dynamic(PC::core *);
bool install_xbox_dynamic(XBOX::core *);
void remove_pc_memory();
}
