#pragma once
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "helpers/int.h"

#include "qcow2_cache.h"
#include "qcow2_format.h"
#include "qcow2_io.h"

namespace qcow2 {

struct snapshot {
    std::string id;
    std::string name;
    u64 l1_table_offset{};
    u32 l1_size{};
    u32 date_sec{};
    u32 date_nsec{};
    u64 vm_clock_nsec{};
    u64 vm_state_size{};
    u64 disk_size{}; // the image's size when the entry does not store one
    u64 icount{~0ull}; // ~0: none recorded
    u32 extra_data_size{};
    std::vector<u8> unknown_extra; // extra data past the 24 bytes
};

struct check_report {
    u64 corruptions{}; // references past refcounts, bad entries, OFLAG_COPIED mismatches
    u64 leaks{}; // clusters whose refcount is above their references
    u64 check_errors{};
    u64 references_outside{};
    u64 copied_unset{}; // OFLAG_COPIED clear on a refcount of 1 only costs a copy
    std::vector<std::string> messages;
    static constexpr u32 max_messages = 64;
    [[nodiscard]] bool clean() const { return !corruptions && !leaks && !check_errors; }
};

struct snapshot_request {
    std::string name;
    u32 date_sec{};
    u32 date_nsec{};
    u64 vm_clock_nsec{};
};

struct image {
    image();
    ~image();
    image(const image &) = delete;
    image &operator=(const image &) = delete;

    [[nodiscard]] bool open(std::unique_ptr<file_io> file, std::string_view path, const open_options &options,
                            std::string &error);

    [[nodiscard]] u64 size() const { return disk_bytes; }
    [[nodiscard]] bool read(u64 offset, std::span<u8> out);
    // The first byte from `offset` on that a read takes from a file, or `end`: what is before it reads as zeros.
    [[nodiscard]] bool next_data(u64 offset, u64 end, u64 &first);
    [[nodiscard]] bool read_snapshot(u32 index, u64 offset, std::span<u8> out);
    [[nodiscard]] const std::vector<snapshot> &snapshots() const { return snaps; }
    [[nodiscard]] i64 find_snapshot(std::string_view id_or_name) const;
    [[nodiscard]] const std::string &error() const { return last_error; }

    [[nodiscard]] const header &info() const { return hdr; }
    [[nodiscard]] const geometry &layout() const { return geo; }
    [[nodiscard]] bool dirty() const { return (hdr.incompatible_features & INCOMPAT_dirty) != 0; }
    [[nodiscard]] bool corrupt() const { return (hdr.incompatible_features & INCOMPAT_corrupt) != 0; }
    [[nodiscard]] const std::string &read_only_reason() const { return read_only_why; }
    [[nodiscard]] const std::string &backing_name() const { return backing_file_name; }
    [[nodiscard]] const std::string &backing_format() const { return backing_file_format; }
    [[nodiscard]] const std::string &data_file_name() const { return data_name; }
    [[nodiscard]] image *backing_image() const { return backing_qcow2.get(); }
    [[nodiscard]] u64 file_size() const { return file_bytes; }
    [[nodiscard]] const std::vector<feature_name> &feature_names() const { return features; }
    [[nodiscard]] const std::vector<raw_extension> &unknown_extensions() const { return unknown_ext; }
    // The bitmaps extension; null unless it is present with its autoclear bit set.
    [[nodiscard]] const bitmaps_extension *bitmaps() const { return has_bitmaps ? &bitmap_ext : nullptr; }
    [[nodiscard]] u64 memory_bytes() const;
    [[nodiscard]] const slice_cache &table_cache() const { return cache; }

    [[nodiscard]] bool refcount(u64 cluster_index, u64 &value);
    [[nodiscard]] check_report check();

    [[nodiscard]] bool writable() const { return write_enabled; }
    [[nodiscard]] bool write_failed() const { return write_broken; }
    [[nodiscard]] bool write(u64 offset, std::span<const u8> in);
    // The whole clusters in the range read as zeros from then on and give back their space: a cluster no
    // snapshot shares is freed (punched out of the file, and cut off at the next flush when it ends the
    // file). As qemu's discard leaves an image, so xemu opens it as it opens its own.
    [[nodiscard]] bool discard(u64 offset, u64 bytes);
    // The tables as they are at one moment, written out while other threads use the image: begin_epoch and
    // finish_epoch run with the caller's lock, write_epoch (steps 0 to epoch_steps - 1) without it.
    struct EPOCH {
        struct SLICE {
            u64 at{};
            std::vector<u8> bytes;
        };
        std::vector<SLICE> counts, tables;
        std::vector<std::pair<u64, u64>> count_entries, l1_entries;
        u64 count_table_offset{}, l1_offset{}, stamp{};
        bool data{}, full{}, changes{};
    };
    enum epoch_starts {
        ES_nothing,
        ES_begun,
        ES_failed,
    };
    static constexpr u32 epoch_steps = 3;
    [[nodiscard]] epoch_starts begin_epoch(EPOCH &epoch);
    [[nodiscard]] bool write_epoch(const EPOCH &epoch, u32 step);
    [[nodiscard]] bool finish_epoch(EPOCH &epoch, bool written);
    [[nodiscard]] bool epoch_in_flight() const { return epoch_running; }
    // What waits, with the lock held, until no epoch is in flight; the lock may be let go meanwhile.
    void set_epoch_wait(std::function<void()> wait) { epoch_wait = std::move(wait); }
    [[nodiscard]] bool settle_frees() { return apply_frees(); }
    [[nodiscard]] bool write_tables();
    [[nodiscard]] bool flush();
    [[nodiscard]] bool close();
    [[nodiscard]] bool create_snapshot(const snapshot_request &request);
    [[nodiscard]] bool delete_snapshot(u32 index);
    [[nodiscard]] bool delete_all_snapshots();
    [[nodiscard]] bool goto_snapshot(u32 index);

private:
    enum run_kinds {
        RK_unallocated,
        RK_zero,
        RK_data,
        RK_compressed,
    };
    struct RUN {
        run_kinds kind{};
        u64 host{};
        u64 bytes{};
    };
    struct VIEW {
        std::vector<u64> l1;
        u64 disk_bytes{};
        i64 snapshot{-1};
    };
    struct CHECKER;
    struct FREE {
        u64 offset{};
        u64 bytes{};
        u64 epoch{};
    };
    struct L2E {
        u64 entry{};
        u64 bitmap{};
    };

    [[nodiscard]] bool open_at(std::unique_ptr<file_io> source, std::string_view path, const open_options &options,
                               u32 depth, std::string &error);
    [[nodiscard]] bool parse_extensions(std::string &error);
    [[nodiscard]] bool open_backing(std::string_view path, u32 depth, std::string &error);
    [[nodiscard]] bool parse_snapshots(std::string &error);
    [[nodiscard]] bool load_l1(u64 offset, u32 entries, std::vector<u64> &out, std::string &error);
    [[nodiscard]] bool load_refcount_table();
    [[nodiscard]] bool load_snapshot_l1(const snapshot &s, std::vector<u64> &out);
    [[nodiscard]] bool read_view(VIEW &view, u64 offset, std::span<u8> out);
    [[nodiscard]] bool map(const VIEW &view, u64 offset, u64 max_bytes, RUN &run);
    [[nodiscard]] static run_kinds subcluster_kind(u64 bitmap, u32 index);
    [[nodiscard]] bool entry_fail(u64 table, u64 l2_index, const std::string &why);
    [[nodiscard]] bool check_host(u64 table, u64 l2_index, u64 host, u64 guest);
    [[nodiscard]] bool table_fits(u64 offset, u64 bytes) const;
    [[nodiscard]] bool fill(const RUN &run, u64 offset, std::span<u8> out);
    [[nodiscard]] bool read_data(u64 host, std::span<u8> out);
    [[nodiscard]] bool read_backing(u64 offset, std::span<u8> out);
    [[nodiscard]] bool read_compressed(u64 entry, u64 within, std::span<u8> out);
    [[nodiscard]] u8 *table_entry(u64 table, u64 byte);
    [[nodiscard]] bool read_clipped(file_io &source, u64 source_bytes, u64 offset, std::span<u8> out);
    [[nodiscard]] u64 data_size() const { return data_file ? data_bytes : file_bytes; }
    bool fail(std::string why);

    [[nodiscard]] u8 *mutable_entry(u64 table, u64 byte, slice_kinds kind);
    [[nodiscard]] bool read_l2(u64 table, u64 index, L2E &out);
    [[nodiscard]] bool write_l2(u64 table, u64 index, const L2E &value);
    [[nodiscard]] bool write_failure(std::string why);
    [[nodiscard]] bool begin_change();
    [[nodiscard]] bool write_cluster(u64 cluster, u64 within, std::span<const u8> in);
    [[nodiscard]] bool discard_cluster(u64 cluster, bool backed);
    [[nodiscard]] bool trim_end();
    [[nodiscard]] bool write_subclusters(u64 cluster, u64 within, std::span<const u8> in, L2E &e, u64 host,
                                         bool mine, u64 &new_host);
    [[nodiscard]] bool merge_base(u64 cluster, u64 from, u64 bytes, std::span<u8> out);
    [[nodiscard]] bool ensure_l2(u64 l1_index, u64 &table);
    [[nodiscard]] bool exclusive(u64 entry, u64 host, bool &result);
    [[nodiscard]] bool allocate(u64 count, u64 &offset);
    [[nodiscard]] bool find_free(u64 count, u64 &first);
    [[nodiscard]] bool claimed_cluster(u64 cluster) const;
    [[nodiscard]] u64 used_clusters() const;
    [[nodiscard]] bool set_refcount(u64 cluster, u64 value);
    [[nodiscard]] bool ensure_block(u64 table_index);
    [[nodiscard]] bool grow_refcount_table(u64 need_index);
    [[nodiscard]] bool write_direct(u64 offset, std::span<const u8> bytes);
    [[nodiscard]] bool write_data(u64 host, std::span<const u8> bytes);
    [[nodiscard]] bool write_header(u64 offset, std::span<const u8> bytes);
    [[nodiscard]] bool sync();
    [[nodiscard]] bool writeback();
    [[nodiscard]] bool commit();
    [[nodiscard]] bool apply_frees();
    void queue_free(u64 offset, u64 bytes, bool unlinked = false);
    void queue_entry_free(u64 entry, bool unlinked = false);
    [[nodiscard]] bool tree_counts(const std::vector<u64> &l1, bool apply);
    [[nodiscard]] bool check_tree_references(const std::vector<u64> &l1);
    [[nodiscard]] bool add_tree_references(const std::vector<u64> &l1);
    [[nodiscard]] bool drop_tree_references(const std::vector<u64> &l1);
    [[nodiscard]] bool clear_copied(const std::vector<u64> &l1);
    [[nodiscard]] bool refresh_copied();
    [[nodiscard]] bool write_snapshot_table(const std::vector<snapshot> &next);
    [[nodiscard]] bool rebuild_refcounts();
    [[nodiscard]] bool prepare_snapshot_change();
    [[nodiscard]] bool set_dirty_bit(bool on);
    [[nodiscard]] bool drop_snapshots(const std::vector<snapshot> &gone);

    std::unique_ptr<file_io> file;
    std::unique_ptr<file_io> data_file;
    std::unique_ptr<image> backing_qcow2;
    std::unique_ptr<file_io> backing_raw;
    open_options opts;
    header hdr;
    geometry geo;
    u64 file_bytes{};
    u64 data_bytes{};
    u64 backing_bytes{};
    u64 disk_bytes{};
    VIEW live;
    VIEW snapshot_view;
    std::vector<snapshot> snaps;
    u64 snapshot_table_bytes{};
    slice_cache cache;
    std::vector<u64> refcount_table;
    bool refcount_table_loaded{};
    std::vector<u8> compressed_in;
    std::vector<u8> compressed_out;
    u64 compressed_entry{};
    bool compressed_valid{};
    std::string last_error;
    std::string read_only_why;
    std::string backing_file_name;
    std::string backing_file_format;
    std::string data_name;
    std::vector<feature_name> features;
    std::vector<raw_extension> unknown_ext;
    bool has_bitmaps{};
    bitmaps_extension bitmap_ext;

    bool write_enabled{};
    bool changes_begun{};
    bool write_broken{};
    std::mutex pushing; // held while the files are synced
    bool push_failed{};
    bool epoch_running{};
    bool epoch_changes{};
    std::function<void()> epoch_wait;
    [[nodiscard]] bool settle_epoch();
    [[nodiscard]] bool barrier_files(bool full);
    bool unflushed{};
    bool undurable{};
    bool full_syncs{};
    u64 alloc_cursor{};
    u64 alloc_high{};
    u64 durable_epoch{1};
    std::vector<FREE> frees;
    std::vector<u64> claimed;
    std::set<u64> dirty_l1;
    std::set<u64> dirty_refcount_table;
    std::vector<u8> cluster_buffer;
};

// The image qemu-img create -f qcow2 makes: version 3 with 64 KiB clusters and 16-bit refcounts,
// no lazy refcounts.
[[nodiscard]] bool create(file_io &file, u64 size, std::string &error);
// A raw disk image seen through a qcow2 image (an Xbox hard disk xemu keeps as a .bin): an image of `size` bytes whose
// data is the external raw file `data_name` (named as open_options.open_file resolves it), every cluster mapped to the
// same offset in it, so a read or write of the disk is a read or write of the raw file in place. Written into `file`,
// which only holds the tables: memory_file, made anew each time the raw file is opened.
[[nodiscard]] bool create_raw_view(file_io &file, u64 size, std::string_view data_name, std::string &error);

} // namespace qcow2
