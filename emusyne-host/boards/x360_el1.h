#pragma once
// The Xbox 360's resident glue (hvf/x360_el1.cpp): the machine's CPU thread runs inside the EL1 vCPU,
// where the host layer's windows and dispatch aperture work on 16 KB-page hosts.
struct jsm_system;
namespace el1 {
bool prepare_x360_memory();
bool install_x360_memory(jsm_system &machine);
void remove_x360_memory();
// XBOX360_THREADED: the machine's workers (helpers/cpu_workers.h) asked back out of the VM and their
// host threads joined. Before el1::shutdown.
void stop_x360_workers();
// From inside the VM before the machine's own vCPU leaves it: the workers asked out and waited for.
void leave_x360_workers();
}
