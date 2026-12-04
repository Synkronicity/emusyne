#pragma once
// Every change the emulator makes to the guest's own code or data: the one list to look at when
// the firmware changes. Each is matched on the words it expects, so another build of the kernel or
// hypervisor (a newer dashboard's, another console's) is left alone, and then the patch says so: a
// patch that never applies on a new firmware is one to find again there. Each was the owner's
// decision, made where a real console's answer needs a secret or a chip no source gives; the notes
// keep the same list (X360_BRINGUP.md, "Guest patches").
//
// Applied once a millisecond (core::apply_guest_patches), in this order, each once.
#include <utility>
#include <vector>

#include "helpers/int.h"

namespace XBOX360 {

struct guest_patch {
    const char *name;      // a short name, as the notes' table has it
    const char *component; // report_unmodelled's component
    const char *report;    // what it reports when it applies
    // (physical address, word): every one must hold, then each write is made.
    std::vector<std::pair<u32, u32>> expect, write;
    // The writes are code: the cached interpreter's blocks and the host layer's code on those pages
    // are dropped.
    bool code{};
};

const std::vector<guest_patch> &guest_patches();

} // namespace XBOX360
