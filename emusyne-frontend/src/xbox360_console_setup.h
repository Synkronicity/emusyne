#pragma once
#include <string>

#include "helpers/int.h"

// An Xbox 360 of its own for this install, from J-Runner with Extras' package as the user downloaded
// it (system/xbox360/xbox360_setup.h builds it): the zip read and checked, and the console's
// firmware files written into the firmware folder.
namespace xbox360_console_setup {

struct options {
    // Build from a zip that is not the release the builder was written against.
    bool any_version{};
    // The console to build; else the folder's kv_seed.txt names it, else it is a new one.
    bool has_seed{};
    u64 seed{};
};

// Writes nand.bin, fuses.bin, key_1bl.bin and kv_seed.txt (the console's seed, to build the same
// console again) into `folder`. A nand.bin already there is a console in use, with its settings
// and whatever the system has written: nothing is written and `error` says so.
[[nodiscard]] bool install(const std::string &zip_path, const std::string &folder, const options &wanted,
                           std::string &error);

} // namespace xbox360_console_setup
