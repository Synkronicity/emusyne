
#pragma once
#include <cstddef>
#include <string>

#include "int.h"
struct BUF;
struct simplebuf8 {
    explicit simplebuf8(size_t n) { allocate(n); };
    simplebuf8() = default;
    ~simplebuf8();
    void allocate(size_t sz);
    void clear();
    void copy_from_buf(BUF &src);
    bool map_file(const char *path, bool writable, bool exclusive, std::string &error);
    bool map_file(const char *path, u64 offset, u64 length, bool writable, bool exclusive, std::string &error);
    bool flush(u64 offset, u64 length);
    void release();
    void steal(simplebuf8 &o);
    [[nodiscard]] bool is_mapped() const { return map_base != nullptr; }
    u8 *ptr{};
    size_t sz{};
    u32 mask{};

    bool prefer_file_backed{};
private:
    void *map_base{};
    size_t map_len{};
    i32 map_fd{-1};
    void *map_h0{};
    void *map_h1{};
    bool map_locked{};
};
