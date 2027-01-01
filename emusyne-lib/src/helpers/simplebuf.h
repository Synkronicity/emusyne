
#pragma once
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "int.h"
struct BUF;
struct disc_layout;
struct simplebuf8 {
    explicit simplebuf8(size_t n) { allocate(n); };
    simplebuf8() = default;
    ~simplebuf8();
    void allocate(size_t sz);
    void clear();
    void copy_from_buf(BUF &src);
    bool map_file(const char *path, bool writable, bool exclusive, std::string &error);
    bool map_file(const char *path, u64 offset, u64 length, bool writable, bool exclusive, std::string &error);
    // Files side by side as one piece of memory, to be read only (disc_layout.h). On Windows from Windows 10 version 1803 on.
    bool map_layout(const disc_layout &layout, std::string &error);
    // These bytes are about to be read: asked before every read of a layout. On Windows its files are opened and mapped as they are
    // first needed, and until then their place is no memory: the host looks at a file when it is first opened (5 to 12 ms each, a
    // disc of 20,137 files more than 80 s before its game began). False where one of them cannot be read, and past the end. From any thread.
    [[nodiscard]] bool need(u64 offset, u64 length) const { return offset <= sz && length <= sz - offset && (!later || open_files(offset, length)); }
    // Where the next file of a layout begins after the one at this place; the end of it all after the last, and where this is none.
    [[nodiscard]] u64 next_file(u64 offset) const { return later ? file_after(offset) : sz; }
    bool flush(u64 offset, u64 length);
    // A file mapping's bytes from offset on are not needed for now (the whole pages among them): they leave the process's
    // memory and come back from the file, or the system's cache of it, at the next read. Nothing where this is no mapping.
    void forget(u64 offset, u64 length) const;
    void release();
    void steal(simplebuf8 &o);
    [[nodiscard]] bool is_mapped() const { return map_base != nullptr; }
    // Told after a file mapping goes, with its address and length: a resident VM that mapped the
    // memory lets it go too (EL1 sets it).
    static inline void (*after_unmap)(void *address, size_t bytes) = nullptr;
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
    size_t kept_head{}; // of a layout: its head's bytes, which no file can give back
    std::vector<std::pair<void *, bool>> pieces; // of a layout on Windows: each view but the files', and whether it is the head's memory
    struct files_later;
    std::shared_ptr<files_later> later; // of a layout on Windows: its files, each mapped or still to be
    [[nodiscard]] bool open_files(u64 offset, u64 length) const;
    [[nodiscard]] u64 file_after(u64 offset) const;
};
