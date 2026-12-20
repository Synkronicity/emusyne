#pragma once
#include "helpers/sys_interface.h"

jsm_system *xbox360_new();

namespace DYNAMIC { struct host_timer; }
// The host's clock and wait for real-time timing where the machine runs inside the EL1 VM (the
// resident board's: the VM's counter, its service timer and WFI); a process uses the steady clock.
void xbox360_set_host_timer(jsm_system *machine, const DYNAMIC::host_timer &timer);
