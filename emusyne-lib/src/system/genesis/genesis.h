#pragma once
#include "helpers/enums.h"
#include "helpers/debug.h"
#include "helpers/int.h"
#include "helpers/sys_interface.h"

namespace genesis {
}

jsm_system *genesis_new(jsm::systems kind);
void genesis_delete(jsm_system* system);
