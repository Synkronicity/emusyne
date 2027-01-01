#pragma once
#include <cstdio>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "helpers/int.h"

// Files in a zip read where they lie, at any offset, nothing unpacked to the disk or whole into memory: a stored file straight
// from the archive, a deflated one through an inflater whose state is kept every few MiB, so that a read behind the last one
// starts at the state before it.
namespace zip_entry {

struct listed {
    u32 index{};
    std::string path; // in the archive, with '/'
    u64 bytes{};      // unpacked
};
// The archive's files that can be read here (no folders, none encrypted, stored or deflated), in its order. False: not a zip.
[[nodiscard]] bool list(const std::string &zip_path, std::vector<listed> &out);

class file {
public:
    file();
    ~file();
    file(const file &) = delete;
    file &operator=(const file &) = delete;
    [[nodiscard]] bool open(const std::string &zip_path, u32 index);
    [[nodiscard]] bool read(u64 offset, std::span<u8> out);
    [[nodiscard]] u64 size() const { return bytes; }

private:
    struct inflater;
    [[nodiscard]] bool start_at(u64 offset);
    [[nodiscard]] bool inflate_more();
    std::FILE *archive{};
    u64 data_at{}, packed_bytes{}, bytes{};
    bool stored{};
    std::unique_ptr<inflater> now;                // where the last read ended
    std::vector<std::unique_ptr<inflater>> kept;  // the states passed, CHECKPOINT bytes apart
};

} // namespace zip_entry
