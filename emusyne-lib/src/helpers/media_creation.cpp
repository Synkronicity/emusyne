#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "helpers/media_creation.h"
bool create_blank_media_file(std::string_view path, const blank_media_profile_description &profile,
    std::string &error) {
    namespace fs = std::filesystem;

    error.clear();
    if (path.empty() || !profile.size_bytes || !profile.sector_size || profile.size_bytes % profile.sector_size) {
        error = "invalid blank-media request";
        return false;
    }

    const fs::path output{path};
    std::error_code filesystem_error;
    if (fs::exists(output, filesystem_error)) {
        error = filesystem_error ? filesystem_error.message() : "destination already exists";
        return false;
    }
    if (output.has_parent_path() && !fs::is_directory(output.parent_path(), filesystem_error)) {
        error = filesystem_error ? filesystem_error.message() : "destination directory does not exist";
        return false;
    }

    FILE *file = std::fopen(output.string().c_str(), "wb");
    if (!file) {
        error = "could not create destination file";
        return false;
    }
    if (std::fclose(file)) {
        error = "could not close destination file";
        fs::remove(output, filesystem_error);
        return false;
    }

    bool created = true;
    if (profile.sparse) {
        // llvm-mingw libc++'s resize_file truncates the size to 32 bits.
        std::ofstream sized(output, std::ios::binary | std::ios::trunc);
        sized.seekp(static_cast<std::streamoff>(profile.size_bytes - 1));
        sized.put(0);
        sized.close();
        if (!sized) {
            error = "could not size destination file";
            created = false;
        }
    } else {
        file = std::fopen(output.string().c_str(), "wb");
        if (!file) {
            error = "could not reopen destination file";
            created = false;
        } else {
            std::array<u8, 64 * 1024> fill{};
            fill.fill(profile.fill_value);
            u64 remaining = profile.size_bytes;
            while (remaining) {
                const size_t bytes = static_cast<size_t>(std::min<u64>(remaining, fill.size()));
                if (std::fwrite(fill.data(), 1, bytes, file) != bytes) {
                    error = "could not write destination file";
                    created = false;
                    break;
                }
                remaining -= bytes;
            }
            if (std::fclose(file) && created) {
                error = "could not close destination file";
                created = false;
            }
        }
    }

    if (!created) fs::remove(output, filesystem_error);
    return created;
}
