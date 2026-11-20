#pragma once
#include <atomic>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "helpers/enums.h"
#include "helpers/int.h"

namespace machine_container {
constexpr u64 header_bytes = 65536;
// NTFS leaves unwritten ranges unallocated only if asked: a sparse file.
// APFS, ext4 and the other POSIX filesystems leave unwritten ranges unallocated by themselves.
using new_file_creator = bool (*)(std::string_view path);
void set_new_file_creator(new_file_creator creator);
bool disk_region(std::string_view path, u64 &offset, u64 &size);
constexpr const char *extension = ".emachine";
bool is_container_path(std::string_view path);
bool import_disk(std::string_view source, std::string_view destination, std::atomic<u64> *progress,
                 const std::atomic<bool> *cancel, std::string &error);
u64 import_bytes(std::string_view source);
bool is_qcow2(std::string_view path, u64 *disk_size = nullptr);
}
