#pragma once

#include "helpers/int.h"
#include "helpers/simplebuf.h"
#include "helpers/disc_reader.h"
#include <memory>
#include <vector>

#define MFS_MAX 20


struct BUF {
    explicit BUF(size_t s) { allocate(s); };
    BUF() = default;
    ~BUF() { del(); }

    BUF (const BUF&) = delete;
    BUF& operator=(const BUF&) = delete;

    BUF(BUF&& other) noexcept
    {
        ptr = other.ptr;
        size = other.size;
        other.ptr = nullptr;
        other.size = 0;
    }

    BUF& operator=(BUF&& other) noexcept {
        if (this != &other) {
            del();
            ptr = other.ptr;
            size = other.size;
            other.ptr = nullptr;
            other.size = 0;
        }
        return *this;
    }

    void *ptr{};
    size_t size{};
    u32 dirty{};

    void allocate(size_t size);
    void del();
    void copy(const BUF* src);
};

struct read_file_buf {
    BUF buf{};
    char path[255]{};
    char name[255]{};
    u64 pos{};
    u64 file_offset{};
    u64 file_size{};
    bool reference_only{};

    int read(const char *fname, const char *fpath);
    i32 reference(const char *fname, const char *fpath, u64 offset = 0, u64 size = 0);
    // `size` bytes from offset of an image whose plain bytes are not the file's (a compressed disc image): the file
    // is not measured.
    void reference_image(const char *fname, const char *fpath, u64 offset, u64 size);
};

struct cd_track_desc {
    int track_no{};
    int mode{};
    u32 idx0_file_lba{};
    u32 idx1_file_lba{};
    i32 area{};
    u32 disc_fad{};
    u32 data_frames{};
    u32 stored_sector_size{2352}; // CHD track storage: 2352 = raw (MODE1_RAW, user data @+16/+24); 2048 = cooked
};

enum CHD_LOAD_MODE {
    CHD_ASYNC = 0,
    CHD_TO_DISC = 1,
    CHD_TO_RAM = 2,
    CHD_STREAM = 3,
    CHD_READ_AHEAD = 4,
    CHD_AUTO = 5,
};

struct disc_layout;
struct multi_file_set {
    std::vector<read_file_buf> files{};

    std::vector<cd_track_desc> disc_toc{};

    bool prefer_mmap{};
    bool has_disc_image{};
    bool cdda_bigendian{};
    simplebuf8 disc_image{};
    CHD_LOAD_MODE chd_mode{CHD_TO_DISC};
    disc_reader disc_rd{};
    std::shared_ptr<void> disc_source;
    std::shared_ptr<const disc_layout> disc_files; // of a disc that is a folder's files side by side
    u8 *nvram{};
    u64 nvram_bytes{};

    void add(const char *fname, const char *fpath);
    void add_reference(const char *fname, const char *fpath, u64 offset = 0, u64 size = 0);
    void add_image_reference(const char *fname, const char *fpath, u64 offset, u64 size) {
        files.emplace_back().reference_image(fname, fpath, offset, size);
    }
    void add_from_buf(const char *fname, const char *fpath, const void *ptr, size_t size);
    void clear();
};
