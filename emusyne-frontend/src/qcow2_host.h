#pragma once
#include <memory>
#include <span>
#include <string>

#include "helpers/disk_piece.h"
#include "helpers/int.h"
#include "helpers/qcow2/qcow2_image.h"
#include "helpers/qcow2/qcow2_io.h"

namespace qcow2_host {
// It is locked as QEMU locks an image it opens; force_share, read-only, skips the locks,
// as qemu-img -U does.
std::unique_ptr<qcow2::file_io> open_file(const std::string &path, bool writable, std::string &error,
                                          bool force_share = false, bool *in_use = nullptr);
// A compressed cluster: raw deflate data.
bool inflate(std::span<const u8> in, std::span<u8> out);
// A resolver that opens backing and data files relative to the image naming them.
qcow2::open_options options();

std::unique_ptr<qcow2::image> open_disk(const std::string &path, bool writable, std::string &note,
                                        std::string &error, bool &in_use);
bool create_disk(const std::string &path, u64 size, std::span<const disk_piece> pieces, std::string &error);

bool save_file(const std::string &path, std::span<const u8> bytes, std::string &error);

struct mapped_nvram {
    u8 *bytes{};
    ~mapped_nvram();
#if defined(_WIN32)
    void *file{};
    void *mapping{};
#else
    i32 fd{-1};
#endif
};
std::unique_ptr<mapped_nvram> map_nvram(const std::string &disk_path, bool &created, std::string &error);
}
