#pragma once
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "helpers/disc_reader.h"
#include "helpers/disk_piece.h"
#include "helpers/int.h"

namespace qcow2 {
struct image;
}

// FATX, the Xbox's file system, on a hard disk's partitions and on memory units. A volume is a 4 KiB
// superblock ("FATX", volume id, sectors per cluster, the root directory's first cluster), the FAT
// (16-bit entries below 65525 clusters, else 32-bit; one entry per cluster the partition could hold,
// rounded up to 4 KiB), then the clusters, numbered from 1. A directory is a chain of clusters of
// 64-byte entries: name length (E5h deleted; 00h or FFh ends the directory), attributes, the name in
// 42 bytes, first cluster, size, then the creation, last-write and last-access times. A hard disk's
// sectors are 512 bytes; a memory unit's file system sees 4 KiB pages as its sectors.
//
// The Xbox 360's FATX ("XTAF") is the same file system big-endian, with its own sums (Free60's FATX
// page, aerosoul94's write-up): the chain map has an entry per cluster and one more, 16-bit below
// 0xFFF0 entries, and its times count years from 1980 (as the 17559 dashboard writes them).
namespace fatx {

enum class family : u8 { xbox, xbox360 };

struct block_io {
    virtual ~block_io() = default;
    virtual bool read(u64 offset, std::span<u8> out) = 0;
    virtual bool write(u64 offset, std::span<const u8> in) = 0;
    [[nodiscard]] virtual u64 size() const = 0;
    [[nodiscard]] virtual bool writable() const { return true; }
};

struct memory_io final : block_io {
    explicit memory_io(std::span<u8> bytes, bool read_only = false) : bytes(bytes), read_only(read_only) {}
    bool read(u64 offset, std::span<u8> out) override;
    bool write(u64 offset, std::span<const u8> in) override;
    [[nodiscard]] u64 size() const override { return bytes.size(); }
    [[nodiscard]] bool writable() const override { return !read_only; }
    std::span<u8> bytes;
    bool read_only{};
};

struct piece_io final : block_io {
    explicit piece_io(u64 bytes) : bytes(bytes) {}
    bool read(u64 offset, std::span<u8> out) override;
    bool write(u64 offset, std::span<const u8> in) override;
    [[nodiscard]] u64 size() const override { return bytes; }
    [[nodiscard]] std::vector<disk_piece> pieces() const;
    u64 bytes{};
    std::map<u64, std::vector<u8>> runs;
};

struct qcow2_io final : block_io {
    explicit qcow2_io(qcow2::image &image, i64 snapshot = -1) : image(image), snapshot(snapshot) {}
    bool read(u64 offset, std::span<u8> out) override;
    bool write(u64 offset, std::span<const u8> in) override;
    [[nodiscard]] u64 size() const override;
    [[nodiscard]] bool writable() const override;
    qcow2::image &image;
    i64 snapshot{-1};
};

struct reader_io final : block_io {
    explicit reader_io(const disc_reader &reader) : reader(reader) {}
    bool read(u64 offset, std::span<u8> out) override;
    bool write(u64 offset, std::span<const u8> in) override;
    [[nodiscard]] u64 size() const override;
    [[nodiscard]] bool writable() const override;
    disc_reader reader;
};

// A FATX time: bits 31-25 the year from 2000 (the 360's from 1980), 24-21 month, 20-16 day, 15-11
// hour, 10-5 minute, 4-0 seconds in 2 s steps. Local time, as the Xbox keeps it.
constexpr u32 xbox_epoch = 2000, xbox360_epoch = 1980;
struct date_time {
    u32 year{2000};
    u32 month{1};
    u32 day{1};
    u32 hour{};
    u32 minute{};
    u32 second{};
};
[[nodiscard]] date_time decode_time(u32 stamp, u32 epoch = xbox_epoch);
[[nodiscard]] u32 encode_time(const date_time &when, u32 epoch = xbox_epoch);
[[nodiscard]] std::string time_text(u32 stamp, u32 epoch = xbox_epoch);

struct times {
    u32 created{};
    u32 written{};
    u32 accessed{};
};

enum attributes : u8 {
    A_read_only = 0x01,
    A_hidden = 0x02,
    A_system = 0x04,
    A_directory = 0x10,
    A_archive = 0x20,
};

constexpr u32 max_name = 42;
constexpr u32 entry_bytes = 64;
constexpr u32 superblock_bytes = 4096;
constexpr u32 hdd_sector_bytes = 512;
constexpr u32 memory_unit_sector_bytes = 4096;

// A retail hard disk's partitions, at fixed offsets (the kernel keeps no partition table): caches X, Y
// and Z, system C and data E. The refurbishment record sits in sector 3.
struct partition {
    char letter{};
    u64 offset{};
    u64 size{};
};
constexpr partition retail_partitions[]{
    {'X', 0x00080000, 0x2EE00000}, {'Y', 0x2EE80000, 0x2EE00000}, {'Z', 0x5DC80000, 0x2EE00000},
    {'C', 0x8CA80000, 0x1F400000}, {'E', 0xABE80000, 0x1312D6000}};
constexpr u64 retail_disk_bytes = 0xABE80000 + 0x1312D6000;
[[nodiscard]] const partition *find_partition(char letter);

// A retail Xbox 360 drive's FATX partitions, also at fixed offsets (the layout the emulator prepares,
// XBOX360::hdd in xbox360_hdd.h): the two caches, the compatibility partition and the data partition
// (Partition1, Hdd1:), which runs to the drive's end (size 0 here).
struct xbox360_partition {
    const char *name{};
    u64 offset{};
    u64 size{};
};
constexpr xbox360_partition xbox360_partitions[]{
    {"data", 0x130EB0000, 0}, {"compat", 0x120EB0000, 0x10000000}, {"cache0", 0x80000, 0x80000000},
    {"cache1", 0x80080000, 0x80000000}};
[[nodiscard]] const xbox360_partition *find_xbox360_partition(std::string_view name);

// A name FATX accepts: 1 to 42 printable ASCII characters, none of "*/:<>?\|, and not "." or "..".
[[nodiscard]] bool valid_name(std::string_view name);
// Names compare without regard to ASCII case.
[[nodiscard]] bool same_name(std::string_view a, std::string_view b);

struct format_options {
    u32 volume_id{};
    u32 sector_bytes{hdd_sector_bytes};
    u32 sectors_per_cluster{32};
    bool zeroed{};
    family kind{family::xbox};
};
// A new volume: its superblock, its FAT and an empty root directory in cluster 1.
[[nodiscard]] bool format(block_io &io, u64 offset, u64 size, const format_options &options, std::string &error);

struct entry {
    std::string name;
    u8 attributes{};
    u32 first_cluster{};
    u32 size{};
    times stamps;
    [[nodiscard]] bool directory() const { return attributes & A_directory; }
};

struct check_report {
    u64 errors{};
    u64 lost_clusters{};
    u64 cross_links{};
    u64 bad_chains{};
    u64 bad_entries{};
    u64 notes{};
    u64 files{};
    u64 directories{};
    u64 used_clusters{};
    u64 free_clusters{};
    std::vector<std::string> messages;
    static constexpr u32 max_messages = 64;
    [[nodiscard]] bool clean() const { return !errors && !lost_clusters; }
};

struct volume {
    volume();
    ~volume();
    volume(const volume &) = delete;
    volume &operator=(const volume &) = delete;

    [[nodiscard]] bool open(block_io &io, u64 offset, u64 size, u32 sector_bytes);
    [[nodiscard]] bool open_partition(block_io &io, char letter);
    [[nodiscard]] bool open_memory_unit(block_io &io);
    // One of a 360 drive's partitions by name (xbox360_partitions).
    [[nodiscard]] bool open_xbox360_partition(block_io &io, std::string_view name);
    [[nodiscard]] const std::string &error() const { return last_error; }

    [[nodiscard]] u32 volume_id() const { return id; }
    [[nodiscard]] u32 cluster_bytes() const { return cluster_size; }
    [[nodiscard]] u32 cluster_count() const { return clusters; }
    [[nodiscard]] bool wide() const { return fat_entry_bytes == 4; }
    [[nodiscard]] family kind() const { return fam; }
    // The year its times count from.
    [[nodiscard]] u32 epoch() const { return fam == family::xbox360 ? xbox360_epoch : xbox_epoch; }
    [[nodiscard]] bool writable() const { return io && io->writable(); }

    [[nodiscard]] bool stat(std::string_view path, entry &out);
    [[nodiscard]] bool list(std::string_view path, std::vector<entry> &out);
    [[nodiscard]] bool read(std::string_view path, std::vector<u8> &out);
    [[nodiscard]] bool read_at(const entry &file, u64 offset, std::span<u8> out);

    [[nodiscard]] bool make_directory(std::string_view path, const times &stamps);
    [[nodiscard]] bool make_directories(std::string_view path, const times &stamps);
    [[nodiscard]] bool write_file(std::string_view path, std::span<const u8> bytes, const times &stamps,
                                  u8 attributes = 0);
    // The same from `source`, which gives `out` from `offset` of the file's bytes on, a piece at a time: for a file too large to
    // hold. False from it (a read that failed, a copy called off) ends the write, and the volume is as it was: the file's entry
    // and the directories of its path come last, and its clusters are free again.
    using file_source = std::function<bool(u64 offset, std::span<u8> out)>;
    [[nodiscard]] bool write_file_from(std::string_view path, u64 size, const file_source &source, const times &stamps,
                                       u8 attributes = 0);
    [[nodiscard]] bool truncate(std::string_view path, u32 size, u32 written);
    [[nodiscard]] bool remove(std::string_view path);
    [[nodiscard]] bool remove_tree(std::string_view path);
    [[nodiscard]] bool rename(std::string_view path, std::string_view new_name);
    [[nodiscard]] bool set_times(std::string_view path, const times &stamps);
    [[nodiscard]] bool set_attributes(std::string_view path, u8 attributes);
    [[nodiscard]] bool flush();

    [[nodiscard]] u32 free_clusters();
    // The free clusters' bytes on the disk (the volume's offset included), as (offset, bytes), runs joined.
    [[nodiscard]] bool free_ranges(std::vector<std::pair<u64, u64>> &out);
    [[nodiscard]] check_report check();

private:
    struct LOCATION {
        u32 cluster{};
        u32 index{};
    };
    struct FOUND {
        entry e;
        LOCATION at;
        u32 parent_cluster{};
    };
    struct CHECKER;

    [[nodiscard]] bool fail(std::string why);
    // A 32-bit field in the volume's byte order.
    [[nodiscard]] u32 get32(const u8 *p) const;
    void put32(u8 *p, u32 v) const;
    [[nodiscard]] u64 cluster_offset(u32 cluster) const;
    [[nodiscard]] bool fat_page(u32 page, u8 *&bytes);
    [[nodiscard]] bool fat_get(u32 cluster, u32 &value);
    [[nodiscard]] bool fat_set(u32 cluster, u32 value);
    [[nodiscard]] bool end_value(u32 value) const;
    [[nodiscard]] u32 end_of_chain() const { return wide() ? 0xFFFFFFFF : 0xFFFF; }
    [[nodiscard]] bool chain(u32 first, u64 max_clusters, std::vector<u32> &out, bool whole);
    [[nodiscard]] bool directory_clusters(u32 first, std::vector<u32> &out);
    [[nodiscard]] bool read_directory(u32 first, std::vector<FOUND> &out);
    [[nodiscard]] bool resolve(std::string_view path, FOUND &out);
    [[nodiscard]] bool resolve_parent(std::string_view path, u32 &parent_cluster, std::string &leaf);
    [[nodiscard]] bool find_in(u32 directory, std::string_view name, FOUND &out, bool &found);
    [[nodiscard]] bool write_entry(const LOCATION &at, const entry &e);
    [[nodiscard]] bool mark_deleted(const LOCATION &at);
    [[nodiscard]] bool free_slot(u32 directory, LOCATION &out);
    [[nodiscard]] bool allocate(u32 count, std::vector<u32> &out);
    [[nodiscard]] bool link(const std::vector<u32> &clusters);
    [[nodiscard]] bool free_chain(u32 first);
    [[nodiscard]] bool write_clusters(const std::vector<u32> &clusters, std::span<const u8> bytes);
    // Clusters just allocated, free again (no file has them yet).
    [[nodiscard]] bool release(const std::vector<u32> &clusters);
    [[nodiscard]] bool place_file(std::string_view path, u32 first, u32 size, const times &stamps, u8 attributes);
    [[nodiscard]] bool fill_cluster(u32 cluster, u8 value);
    [[nodiscard]] bool remove_found(const FOUND &found);

    block_io *io{};
    family fam{family::xbox};
    u64 base{};
    u64 bytes{};
    u32 id{};
    u32 cluster_size{};
    u32 clusters{};
    u32 root{};
    u32 fat_entry_bytes{};
    u64 fat_bytes{};
    u64 data{};
    std::vector<std::unique_ptr<u8[]>> fat_pages;
    std::vector<u8> fat_dirty;
    u32 free_hint{1};
    i64 free_count{-1};
    std::string last_error;
};

[[nodiscard]] bool split_path(std::string_view path, std::vector<std::string> &names);

} // namespace fatx
