// An Xbox 360 built for an install (xbox360_setup.h, xbox360_console_setup.h): a seed's keyvault is the one
// tools/x360_nand.py makes for it, and, where EMUSYNE_X360_PACKAGE names J-Runner with Extras' zip (or its
// folder), the whole console is byte for byte the one tools/x360_inputs.py makes.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "nanosha256.h"
#include "system/xbox360/xbox360_setup.h"
#include "xbox360_console_setup.h"

namespace {
int failures;
void check(bool good, const std::string &what) {
    if (good) return;
    ++failures;
    std::fprintf(stderr, "xbox360-setup-tests: failed: %s\n", what.c_str());
}

std::string sha256_hex(const std::vector<u8> &data) {
    SHA256_CTX context;
    u8 hash[32];
    SHA256_Init(&context);
    SHA256_Update(&context, data.data(), data.size());
    SHA256_Final(hash, &context);
    std::string text;
    char two[3];
    for (const u8 b : hash) std::snprintf(two, sizeof two, "%02x", b), text += two;
    return text;
}

std::vector<u8> read_file(const std::filesystem::path &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
} // namespace

int main() {
    namespace setup = XBOX360::setup;
    // Python's hashlib.sha256(x360_nand.kv_synthetic(seed)): a seed of one 32-bit word and of two.
    check(sha256_hex(setup::keyvault(5)) == "ce1b60a385b566c5f512127a4761f89fd1eff3f3dcf1d2871eeb3d972aa12468",
          "the keyvault of seed 5");
    check(sha256_hex(setup::keyvault(0xdeadbeefcafef00dull)) == "c19f7d8c7483cf5ba3a8d084c74afc226e09dd2863f6175cb37ce89d01719d72",
          "the keyvault of seed 0xdeadbeefcafef00d");
    check(setup::keyvault(5) != setup::keyvault(6), "two seeds, two consoles");

    // A package with nothing in it says which file it wanted first.
    setup::console_files none;
    const std::string refused = setup::build([](std::string_view, setup::bytes &) { return false; }, 5, none);
    check(refused.find("no xeBuild/common/cb_1888.bin") != std::string::npos, "an empty package names the file it lacks");
    // A file that is not the known one is named, and nothing is built from it.
    const std::string other = setup::build([](std::string_view, setup::bytes &out) { out.assign(0x400, 0); return true; }, 5, none);
    check(other.find("xeBuild/common/cb_1888.bin is not the file") != std::string::npos, "a file of another content is refused by name");

    const char *package = std::getenv("EMUSYNE_X360_PACKAGE");
    if (!package || !package[0]) {
        std::printf("xbox360-setup-tests: EMUSYNE_X360_PACKAGE names no package: the whole console was not built\n");
    } else {
        const std::filesystem::path folder = std::filesystem::temp_directory_path() / "emusyne-xbox360-setup-test";
        std::filesystem::remove_all(folder);
        std::string error;
        xbox360_console_setup::options wanted;
        wanted.has_seed = true;
        wanted.seed = 5;
        check(xbox360_console_setup::install(package, folder.string(), wanted, error), "the console of seed 5 builds: " + error);
        check(sha256_hex(read_file(folder / "nand.bin")) == "f8ea5248c7099f4ebeef2a36d672c743fed9b620768dff0862259387067f7f62",
              "seed 5's flash is x360_inputs.py's");
        check(sha256_hex(read_file(folder / "fuses.bin")) == "e8b08852dd4ca82defadb0c4b5813f6845b4b560118b544c08fa40ae678908d9",
              "the fuses are x360_inputs.py's");
        check(sha256_hex(read_file(folder / "key_1bl.bin")) == "d59238767d1bde5b98c35c6bb48a4f5a48fc7e0d2d187a0715b897aa86af8bc1",
              "the boot ROM key is the one the catalog names");
        check(sha256_hex(read_file(folder / "pubkey_1bl.bin")) == "10d62017128adfa2dafc8b796dc5fded520480da53a55c11347af0e8dab9799a",
              "the boot ROM's public key is the one the catalog names");
        // A console in use is never built over, and its seed builds it again once it is gone.
        check(!xbox360_console_setup::install(package, folder.string(), wanted, error), "a second console is not written over the first");
        std::filesystem::remove(folder / "nand.bin");
        check(xbox360_console_setup::install(package, folder.string(), {}, error), "the folder's seed builds its console again: " + error);
        check(sha256_hex(read_file(folder / "nand.bin")) == "f8ea5248c7099f4ebeef2a36d672c743fed9b620768dff0862259387067f7f62",
              "the same console again from kv_seed.txt");
        std::filesystem::remove_all(folder);
    }
    if (failures) return 1;
    std::printf("xbox360-setup-tests: passed\n");
    return 0;
}
