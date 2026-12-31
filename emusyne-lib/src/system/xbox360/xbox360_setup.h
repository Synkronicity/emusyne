#pragma once
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "helpers/int.h"

// A console of its own for a new install, built from J-Runner with Extras' package: the zip a user
// downloads, or its folder. Nothing in the package is run. Each file taken from it is known by its
// SHA-256 (release V3.4.0 r8's), so any release that carries the same files does, whatever else it
// holds, and a file that differs is named.
//
// The console is a launch one (a Xenon) updated once, to dashboard 2.0.17559.0:
//   - boot loaders CB_A and CB_B 1942 and CD 1942, xeBuild's files
//   - the base kernel (CE 1888) and the SMC image, out of the package's Xenon JTAG image
//   - the 17559 system update's loaders (CF and CG) in the first update slot, and its flash files in
//     the flash file system with the files its patches apply to
//   - xeBuild's donor SMC config in the config blocks
//   - a keyvault made up for this console, and the boot loaders paired to its CPU key as a factory
//     pairs them
// It is byte for byte what tools/x360_inputs.py --board xenon --dash 17559 makes, and
// tools/x360_nand.py names where each layout and rule comes from (Free60's wiki and imgbuild,
// libxenon, J-Runner).
namespace XBOX360::setup {

using bytes = std::vector<u8>;

// One of the package's files by its path in the zip, into `out`; false where it has none.
using package_reader = std::function<bool(std::string_view path, bytes &out)>;

struct console_files {
    bytes nand;       // nand.bin: the 16 MB flash, each page with its spare bytes
    bytes fuses;      // fuses.bin: twelve big-endian lines
    bytes key_1bl;    // key_1bl.bin: the boot ROM's key, read out of the package's xeBuild/options.ini
    bytes pubkey_1bl; // pubkey_1bl.bin: the boot ROM's RSA public key, which the package lacks
};

// Builds the console `seed` names: the same seed gives the same console (its keyvault's serial
// numbers, keys and certificate, and its pairing), so its flash can be made again. Returns why
// not, or an empty string. With `unknown_files`, a file that is not the known one is used as it is.
[[nodiscard]] std::string build(const package_reader &package, u64 seed, console_files &out, bool unknown_files = false);

// That console's keyvault before it is wrapped for the CPU key: 0x4000 bytes, every key made up.
[[nodiscard]] bytes keyvault(u64 seed);

} // namespace XBOX360::setup
