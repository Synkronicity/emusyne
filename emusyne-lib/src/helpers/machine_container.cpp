#include "machine_container.h"
#include "qcow2/qcow2_format.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <span>
#include <string>
#include <vector>

namespace machine_container {
namespace {
new_file_creator g_new_file_creator{};
u64 read_u64_le(const char *source) {
    u64 value = 0;
    for (u32 index = 0; index < 8; ++index) value |= static_cast<u64>(static_cast<u8>(source[index])) << (index * 8);
    return value;
}
bool ends_with(std::string_view text, std::string_view tail) {
    return text.size() >= tail.size() && text.substr(text.size() - tail.size()) == tail;
}
void write_u64_le(char *destination, u64 value) {
    for (u32 index = 0; index < 8; ++index) destination[index] = static_cast<char>(value >> (index * 8));
}
bool create_container(std::string_view path, u64 disk_size, std::fstream &file, std::string &error) {
    std::error_code filesystem_error;
    if (std::filesystem::exists(path, filesystem_error)) {
        error = "That destination already exists.";
        return false;
    }
    if (!std::filesystem::path(path).parent_path().empty())
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), filesystem_error);
    if (filesystem_error) {
        error = "The destination folder could not be created.";
        return false;
    }
    if (g_new_file_creator) {
        if (g_new_file_creator(path)) file.open(std::string(path), std::ios::binary | std::ios::in | std::ios::out);
    } else {
        file.open(std::string(path), std::ios::binary | std::ios::in | std::ios::out | std::ios::trunc);
    }
    if (!file) {
        error = "The machine file could not be created.";
        return false;
    }
    std::array<char, header_bytes> header{};
    std::memcpy(header.data(), "EMACHN1", 8);
    write_u64_le(header.data() + 8, 1);
    write_u64_le(header.data() + 16, header_bytes);
    write_u64_le(header.data() + 24, disk_size);
    file.write(header.data(), header.size());
    return static_cast<bool>(file);
}
template<class Read>
bool write_disk(std::fstream &file, u64 disk_size, Read &&read, std::atomic<u64> *progress, u64 progress_base,
                const std::atomic<bool> *cancel) {
    std::vector<char> buffer(4 * 1024 * 1024);
    u64 written = 0;
    while (written < disk_size && file) {
        if (cancel && cancel->load()) return false;
        const size_t amount = static_cast<size_t>(std::min<u64>(disk_size - written, buffer.size()));
        if (!read(written, std::span<char>(buffer.data(), amount))) return false;
        // libc++'s resize_file truncated the size to 32 bits.
        if (written + amount < disk_size &&
            std::all_of(buffer.begin(), buffer.begin() + amount, [](char byte) { return byte == 0; }))
            file.seekp(static_cast<std::streamoff>(amount), std::ios::cur);
        else
            file.write(buffer.data(), static_cast<std::streamsize>(amount));
        written += amount;
        if (progress) progress->store(progress_base + written);
    }
    file.flush();
    return written == disk_size && file;
}
bool finish(std::string_view path, std::fstream &file, u64 disk_size, bool written, const std::atomic<bool> *cancel,
            std::string &error, const char *failure) {
    const bool whole = written && file && static_cast<u64>(file.tellp()) == header_bytes + disk_size;
    file.close();
    std::error_code filesystem_error;
    if (whole) return true;
    std::filesystem::remove(path, filesystem_error);
    error = cancel && cancel->load() ? "The import was canceled." : failure;
    return false;
}
}

void set_new_file_creator(new_file_creator creator) { g_new_file_creator = creator; }

bool is_qcow2(std::string_view path, u64 *disk_size) {
    std::ifstream file{std::string(path), std::ios::binary};
    u8 head[32]{};
    if (!file.read(reinterpret_cast<char *>(head), sizeof head) || qcow2::get_be(head, 4) != qcow2::header_magic)
        return false;
    if (disk_size) *disk_size = qcow2::get_be(head + 24, 8);
    return true;
}

bool disk_region(std::string_view path, u64 &offset, u64 &size) {
    offset = size = 0;
    std::ifstream file{std::string(path), std::ios::binary};
    char header[32]{};
    if (!file.read(header, sizeof header) || std::memcmp(header, "EMACHN1", 8)) return false;
    const u64 version = read_u64_le(header + 8);
    offset = read_u64_le(header + 16);
    size = read_u64_le(header + 24);
    if (version != 1 || offset < header_bytes || offset % header_bytes || size < 512 || size % 512) return false;
    std::error_code error;
    const u64 file_size = std::filesystem::file_size(std::string(path), error);
    return !error && offset <= file_size && size <= file_size - offset;
}

bool is_container_path(std::string_view path) { return ends_with(path, extension); }

bool import_disk(std::string_view source_path, std::string_view destination_path, std::atomic<u64> *progress,
                 const std::atomic<bool> *cancel, std::string &error) {
    error.clear();
    if (progress) progress->store(0);
    std::error_code filesystem_error;
    const u64 disk_size = std::filesystem::file_size(source_path, filesystem_error);
    if (filesystem_error || disk_size < 512 || disk_size % 512) {
        error = "The source is not a sector-aligned hard-disk image.";
        return false;
    }
    std::ifstream source(std::string(source_path), std::ios::binary);
    if (!source) {
        error = "The disk image could not be opened for import.";
        return false;
    }
    std::fstream file;
    if (!create_container(destination_path, disk_size, file, error)) return false;
    const bool written = write_disk(file, disk_size, [&](u64, std::span<char> piece) {
        source.read(piece.data(), static_cast<std::streamsize>(piece.size()));
        return static_cast<size_t>(source.gcount()) == piece.size();
    }, progress, 0, cancel);
    return finish(destination_path, file, disk_size, written, cancel, error, "The disk image could not be imported.");
}

u64 import_bytes(std::string_view source) {
    std::error_code error;
    const u64 file_size = std::filesystem::file_size(source, error);
    if (error) return 0;
    return file_size;
}
}
