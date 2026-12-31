#pragma once
#include <string>

#include "helpers/int.h"

// An Xbox 360 of its own for this install, from J-Runner with Extras' package as the user downloaded
// it, its zip or the folder it was unpacked into (system/xbox360/xbox360_setup.h builds it and knows
// each file it takes by its hash): the console's firmware files written into the firmware folder.
namespace xbox360_console_setup {

struct options {
    // Build from files that are not the ones the builder knows (another release's).
    bool any_version{};
    // The console to build; else the folder's kv_seed.txt names it, else it is a new one.
    bool has_seed{};
    u64 seed{};
};

// Writes nand.bin, fuses.bin, key_1bl.bin, pubkey_1bl.bin and kv_seed.txt (the console's seed, to
// build the same console again) into `folder`. A nand.bin already there is a console in use, with its
// settings and whatever the system has written: nothing is written and `error` says so.
[[nodiscard]] bool install(const std::string &package_path, const std::string &folder, const options &wanted,
                           std::string &error);

} // namespace xbox360_console_setup
