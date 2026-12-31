#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <vector>

#include "miniz.h"
#include "system/xbox360/xbox360_setup.h"
#include "xbox360_console_setup.h"

namespace xbox360_console_setup {
namespace {

namespace fs = std::filesystem;

bool read_file(const fs::path &path, std::vector<u8> &out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    out.resize(static_cast<size_t>(in.tellg()));
    in.seekg(0);
    return static_cast<bool>(in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(out.size())));
}

bool write_file(const fs::path &path, const void *data, size_t size) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    return out && out.write(static_cast<const char *>(data), static_cast<std::streamsize>(size)) && out.flush();
}

} // namespace

bool install(const std::string &zip_path, const std::string &folder, const options &wanted, std::string &error) {
    const fs::path into = fs::path(folder);
    std::error_code ec;
    if (fs::exists(into / "nand.bin", ec)) {
        error = "there is a console here already (" + (into / "nand.bin").string() + "); it is left as it is";
        return false;
    }
    std::vector<u8> zip;
    if (!read_file(zip_path, zip)) {
        error = zip_path + " could not be read";
        return false;
    }
    if (!wanted.any_version && !XBOX360::setup::known_package(zip)) {
        error = zip_path + " is not J-Runner-with-Extras.zip, release V3.4.0 r8";
        return false;
    }
    mz_zip_archive archive{};
    if (!mz_zip_reader_init_mem(&archive, zip.data(), zip.size(), 0)) {
        error = zip_path + " is not a zip file";
        return false;
    }
    const XBOX360::setup::package_reader reader = [&](std::string_view path, XBOX360::setup::bytes &out) {
        const int index = mz_zip_reader_locate_file(&archive, std::string(path).c_str(), nullptr, MZ_ZIP_FLAG_CASE_SENSITIVE);
        mz_zip_archive_file_stat stat{};
        if (index < 0 || !mz_zip_reader_file_stat(&archive, static_cast<mz_uint>(index), &stat)) return false;
        out.resize(static_cast<size_t>(stat.m_uncomp_size));
        return mz_zip_reader_extract_to_mem(&archive, static_cast<mz_uint>(index), out.data(), out.size(), 0) != 0;
    };

    u64 seed = wanted.seed;
    if (!wanted.has_seed) {
        std::ifstream kept(into / "kv_seed.txt");
        std::string text;
        if (kept && kept >> text) {
            seed = std::strtoull(text.c_str(), nullptr, 0);
        } else {
            std::random_device device;
            seed = (u64(device()) << 32) | device();
        }
    }
    XBOX360::setup::console_files console;
    error = XBOX360::setup::build(reader, seed, console);
    mz_zip_reader_end(&archive);
    if (!error.empty()) return false;

    fs::create_directories(into, ec);
    char seed_text[32];
    const int seed_bytes = std::snprintf(seed_text, sizeof seed_text, "%#llx\n", static_cast<unsigned long long>(seed));
    // The flash last: it is what says a console is here.
    if (!write_file(into / "kv_seed.txt", seed_text, static_cast<size_t>(seed_bytes)) ||
        !write_file(into / "key_1bl.bin", console.key_1bl.data(), console.key_1bl.size()) ||
        !write_file(into / "fuses.bin", console.fuses.data(), console.fuses.size()) ||
        !write_file(into / "nand.bin", console.nand.data(), console.nand.size())) {
        fs::remove(into / "nand.bin", ec);
        error = "the console's files could not be written into " + into.string();
        return false;
    }
    return true;
}

} // namespace xbox360_console_setup
