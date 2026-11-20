#pragma once

#include "helpers/sys_interface.h"

jsm_system *pc_new(const system_config &cfg = {});
void pc_delete(jsm_system *system);
