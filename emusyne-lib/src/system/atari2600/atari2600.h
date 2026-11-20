#pragma once

#include "helpers/sys_interface.h"

jsm_system *atari2600_new(bool pal = false);
void atari2600_delete(jsm_system* system);
