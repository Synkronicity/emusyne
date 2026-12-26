#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "component/misc/ata/ata.h"
#include "component/scsi/scsi_device.h"
#include "helpers/buf.h"
#include "helpers/machine_nvram.h"
#include "helpers/machine_container.h"
#include "helpers/qcow2/qcow2_image.h"
#include "host_memory.h"
#include "qcow2_host.h"
#include "raw_disc_source.h"

#include "disk_model.h"
#include "support.h"
#include "synth_image.h"
#include "tests.h"

namespace qcow2_test {

namespace {

constexpr u64 cluster = 65536;

synth_spec disk_spec() {
    synth_spec spec;
    spec.size = 64 * cluster;
    spec.snapshot = true;
    spec.clusters = {{0, SK_data, 3}, {1, SK_data, 4}, {2, SK_data, 5}, {5, SK_compressed, 6}, {7, SK_zero}};
    return spec;
}

// A machine's disk as the frontend attaches one, through disc_reader's calls.
struct attached {
    multi_file_set files;
    std::string note;
    std::string error;
    bool ok{};
    attached(const std::string &path, bool session_only) {
        ok = qcow2_disk_attach(&files, path.c_str(), "test disk", session_only, note, error);
    }

    bool read(u64 offset, std::vector<u8> &out) const {
        return files.disc_rd.read_bytes(files.disc_rd.ctx, offset, out.data(), out.size());
    }

    bool write(u64 offset, const std::vector<u8> &in) const {
        return files.disc_rd.write_bytes(files.disc_rd.ctx, offset, in.data(), in.size());
    }

    bool flush() const { return files.disc_rd.flush(files.disc_rd.ctx); }
    // The core lets its copy go: the image is flushed, closed and unlocked.
    void close() {
        files.disc_rd = {};
        files.disc_source.reset();
    }
};

// Writes through the disk and into the model: a sector, across a cluster boundary, into a compressed
// cluster, a whole unallocated cluster and the last sector.
bool write_pattern(const attached &disk, std::vector<u8> &model, u8 seed) {
    const std::pair<u64, u64> pieces[] = {
        {512, 512}, {cluster - 300, 1000}, {5 * cluster + 1000, 4096}, {20 * cluster, cluster},
        {model.size() - 512, 512}};
    bool ok = true;
    for (const auto &[offset, bytes] : pieces) {
        std::vector<u8> data(bytes);
        for (u64 n = 0; n < bytes; ++n) data[n] = static_cast<u8>(seed + (offset + n) * 13);
        ok &= disk.write(offset, data);
        std::copy(data.begin(), data.end(), model.begin() + static_cast<std::ptrdiff_t>(offset));
    }
    return ok;
}

bool disk_matches(const attached &disk, const std::vector<u8> &model) {
    std::vector<u8> all(model.size());
    return disk.read(0, all) && all == model;
}

void in_place(const qemu_tools &q, const std::string &work) {
    const synth_image source = build_image(disk_spec());
    const std::string path = work + "/live.qcow2";
    if (!check(save_file(path, source.image), "in place: image saved")) return;
    std::vector<u8> model = source.expected;
    attached disk(path, false);
    if (!check(disk.ok && disk.note.empty(), "in place: attached to be written (" + disk.error + disk.note + ")"))
        return;
    check(disk.files.disc_rd.bytes == model.size() && disk.files.disc_rd.flush && disk.files.disc_rd.write_bytes,
          "in place: the reader reads, writes and flushes the whole disk");
    check(disk_matches(disk, model), "in place: the disk reads as the image holds it");
    check(write_pattern(disk, model, 0x40) && disk.flush(), "in place: writes and a flush");
    check(disk_matches(disk, model), "in place: the disk reads its writes");

    // A write to a new cluster, no flush: another reader of the file (sharing it, as qemu-img -U
    // does) finds it once the write-back has run, soon after the last write.
    const auto peek = [&](std::vector<u8> &out, u64 at = 30) {
        std::string share_error;
        std::unique_ptr<qcow2::file_io> shared = qcow2_host::open_file(path, false, share_error, true);
        qcow2::image reader;
        return shared && reader.open(std::move(shared), path, qcow2_host::options(), share_error) &&
               reader.read(at * cluster, out);
    };
    std::vector<u8> fresh(cluster, 0x77), seen(cluster);
    const auto written = std::chrono::steady_clock::now();
    check(disk.write(30 * cluster, fresh), "in place: a write to a new cluster");
    std::copy(fresh.begin(), fresh.end(), model.begin() + static_cast<std::ptrdiff_t>(30 * cluster));
    const bool soon = std::chrono::steady_clock::now() - written < std::chrono::milliseconds(150);
    check(peek(seen) && (!soon || seen == std::vector<u8>(cluster, 0)),
          "in place: until the write-back, the file's tables do not have it");
    for (const auto end = written + std::chrono::milliseconds(2500); std::chrono::steady_clock::now() < end && !(peek(seen) && seen == fresh);)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    check(seen == fresh, "in place: after the write-back, the file's tables have it");

    // The app told to end: every open disk is whole in its file as the call returns, and the machine goes on.
    std::fill(fresh.begin(), fresh.end(), u8{0x78});
    check(disk.write(31 * cluster, fresh), "in place: another write to a new cluster");
    std::copy(fresh.begin(), fresh.end(), model.begin() + static_cast<std::ptrdiff_t>(31 * cluster));
    const disks_saved saved = save_open_disks();
    check(saved.disks == 1 && !saved.failed && peek(seen, 31) && seen == fresh, "in place: saved at once, the file's tables have it");
    check(disk.write(32 * cluster, fresh) && disk.flush(), "in place: a write and a flush after that");
    std::copy(fresh.begin(), fresh.end(), model.begin() + static_cast<std::ptrdiff_t>(32 * cluster));

    // Held by the machine: no second opener.
    attached second(path, false);
    check(!second.ok && second.error.find("is open in another program") != std::string::npos,
          "in place: a second attach is refused while the machine has it (" + second.error + ")");
    attached reader(path, true);
    check(!reader.ok, "in place: a read-only attach is refused while the machine writes it");
    disk.close();
    check(!save_open_disks().disks, "in place: closed, it is not among the open disks");

    opened_image reopened = open_path(path, host_options());
    if (!check(reopened.img != nullptr, "in place: reopened (" + reopened.error + ")")) return;
    check(reads_match(*reopened.img, model, ~0u, "in place: live disk"), "in place: the live disk kept the writes");
    check(reads_match(*reopened.img, source.expected, 0, "in place: snapshot"), "in place: the snapshot is unchanged");
    check(reopened.img->check().clean(), "in place: our check finds nothing");
    reopened.img.reset();
    if (q.available) {
        u64 corruptions = 1, leaks = 1, errors = 1;
        check(q.check(path, corruptions, leaks, errors) && !corruptions && !leaks && !errors,
              "in place: qemu-img check finds nothing");
        std::vector<u8> live, snapshot;
        check(q.convert_raw(path, "", live) && live == model, "in place: qemu reads the writes");
        check(q.convert_raw(path, "snap", snapshot) && snapshot == source.expected,
              "in place: qemu reads the snapshot unchanged");
    }

    // Opened to be read only: what the machine writes lasts until it closes.
    const std::vector<u8> before = load_file(path);
    attached session(path, true);
    std::vector<u8> session_model = model;
    check(session.ok && !session.note.empty(), "session: attached, not to be written (" + session.note + ")");
    check(session.ok && write_pattern(session, session_model, 0x90) && session.flush() &&
              disk_matches(session, session_model),
          "session: the disk reads its writes");
    session.close();
    check(load_file(path) == before, "session: the image's file is unchanged");
}

void corrupt(const std::string &work) {
    synth_spec spec = disk_spec();
    spec.incompatible |= 2;
    const synth_image source = build_image(spec);
    const std::string path = work + "/corrupt.qcow2";
    if (!check(save_file(path, source.image), "corrupt: image saved")) return;
    std::vector<u8> model = source.expected;
    attached disk(path, false);
    check(disk.ok && disk.note.find("marked corrupt") != std::string::npos,
          "corrupt: attached, not to be written, saying why (" + disk.error + disk.note + ")");
    if (!disk.ok) return;
    check(write_pattern(disk, model, 0x21) && disk.flush() && disk_matches(disk, model),
          "corrupt: the disk reads its writes");
    disk.close();
    check(load_file(path) == source.image, "corrupt: the image's file is unchanged");
}

bool region_matches(const std::string &machine, const std::vector<u8> &expected) {
    u64 offset = 0, size = 0;
    if (!machine_container::disk_region(machine, offset, size) || size != expected.size()) return false;
    std::vector<u8> got(size);
    std::ifstream file(machine, std::ios::binary);
    file.seekg(static_cast<std::streamoff>(offset));
    file.read(reinterpret_cast<char *>(got.data()), static_cast<std::streamsize>(got.size()));
    return bool(file) && got == expected;
}

// A qcow2 is recognized by its magic, with its disk's size; a raw image still imports into a PC's
// container (.emachine).
void imports(const std::string &work) {
    const synth_image source = build_image(disk_spec());
    const std::string path = work + "/import.qcow2";
    if (!check(save_file(path, source.image), "import: image saved")) return;
    u64 disk_size = 0;
    check(machine_container::is_qcow2(path, &disk_size) && disk_size == source.expected.size(),
          "import: a qcow2 recognized, with its disk's size");
    std::string error;
    const std::string raw = work + "/import.img";
    const std::string raw_machine = work + "/import-raw.emachine";
    check(save_file(raw, source.expected) && !machine_container::is_qcow2(raw) &&
              machine_container::import_bytes(raw) == source.expected.size() &&
              machine_container::import_disk(raw, raw_machine, nullptr, nullptr, error) &&
              region_matches(raw_machine, source.expected),
          "import: a raw image imports as it is (" + error + ")");
}

// New disks (qcow2_host::create_disk): made whole under a temporary name and renamed into place,
// never left half made at their own names.
void new_disks(const qemu_tools &q, const std::string &work) {
    const u64 size = 8ull << 30;
    std::vector<disk_piece> pieces;
    disk_model model;
    model.size = size;
    const std::pair<u64, u64> places[] = {{1536, 16}, {0x8ca80000, 4096}, {0x8ca81000, 70000}, {size - 512, 512}};
    for (const auto &[offset, bytes] : places) {
        disk_piece piece{offset, std::vector<u8>(bytes)};
        for (u64 n = 0; n < bytes; ++n) piece.bytes[n] = static_cast<u8>(offset / 512 + n * 7);
        model.write(offset, piece.bytes);
        pieces.push_back(std::move(piece));
    }
    const std::string folder = work + "/new folder";
    const std::string path = folder + "/Xbox.qcow2";
    std::string error;
    check(qcow2_host::create_disk(path, size, pieces, error), "new disk: made in a new folder (" + error + ")");
    check(!std::filesystem::exists(path + ".part"), "new disk: no temporary file is left");
    {
        opened_image made = open_path(path, host_options());
        if (check(made.img != nullptr, "new disk: opens (" + made.error + ")")) {
            bool same = made.img->size() == size;
            for (const auto &[offset, bytes] : places) {
                std::vector<u8> got(bytes + 1024);
                const u64 from = offset >= 512 ? offset - 512 : 0;
                const u64 length = std::min<u64>(got.size(), size - from);
                got.resize(length);
                same = same && made.img->read(from, got) && got == model.bytes(from, length);
            }
            check(same, "new disk: its pieces read back, zeros around them");
            check(made.img->check().clean(), "new disk: our check finds nothing");
            check(made.img->info().version == 3 && made.img->layout().cluster_size == 65536,
                  "new disk: version 3, 64 KiB clusters");
        }
    }
    check(std::filesystem::file_size(path) < (4u << 20), "new disk: small on disk (" +
          std::to_string(std::filesystem::file_size(path)) + " bytes)");
    if (q.available) {
        u64 corruptions = 1, leaks = 1, errors = 1;
        check(q.check(path, corruptions, leaks, errors) && !corruptions && !leaks && !errors,
              "new disk: qemu-img check finds nothing");
        const std::string raw = work + "/new-model.raw";
        bool written = false;
        {
            std::ofstream out(raw, std::ios::binary | std::ios::trunc);
            for (const disk_piece &piece : pieces) {
                out.seekp(static_cast<std::streamoff>(piece.offset));
                out.write(reinterpret_cast<const char *>(piece.bytes.data()), static_cast<std::streamsize>(piece.bytes.size()));
            }
            out.flush();
            written = static_cast<bool>(out);
        }
        // A file system without sparse files (exFAT) holds the 8 GB model whole, or cannot.
        if (written)
            check(q.img("compare -q -f qcow2 -F raw " + quote(path) + " " + quote(raw)),
                  "new disk: qemu-img compare with the pieces as a raw disk");
        else
            std::printf("new disk: the raw model does not fit in %s: its compare is skipped\n", work.c_str());
        std::filesystem::remove(raw);
    }

    // One there already is kept as it is.
    const std::vector<u8> before = load_file(path);
    check(!qcow2_host::create_disk(path, size, pieces, error) && error.find("already") != std::string::npos &&
              load_file(path) == before,
          "new disk: an existing file is refused and kept (" + error + ")");
    // A failure leaves nothing at the name, nor a temporary file.
    const std::string failed = folder + "/failed.qcow2";
    std::vector<disk_piece> outside = pieces;
    outside.push_back({size - 100, std::vector<u8>(512, 1)});
    check(!qcow2_host::create_disk(failed, size, outside, error) && !std::filesystem::exists(failed) &&
              !std::filesystem::exists(failed + ".part"),
          "new disk: contents past its end are refused, nothing made (" + error + ")");
    check(!qcow2_host::create_disk(failed, 1000, {}, error) && !std::filesystem::exists(failed) &&
              !std::filesystem::exists(failed + ".part"),
          "new disk: a size the library refuses leaves nothing (" + error + ")");
    // A temporary file a crash left is replaced.
    const std::string again = folder + "/again.qcow2";
    check(save_file(again + ".part", std::vector<u8>(5000, 0xee)) && qcow2_host::create_disk(again, 1 << 20, {}, error) &&
              !std::filesystem::exists(again + ".part") && open_path(again, host_options()).img != nullptr,
          "new disk: a temporary file a crash left is made again (" + error + ")");
#if !defined(_WIN32)
    // A folder it may not write: nothing made.
    const std::string locked = work + "/locked";
    std::filesystem::create_directories(locked);
    std::filesystem::permissions(locked, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    // exFAT and FAT keep no permissions: there the folder stays writable and the check is skipped.
    if (::access(locked.c_str(), W_OK) != 0)
        check(!qcow2_host::create_disk(locked + "/x.qcow2", 1 << 20, {}, error) &&
                  !std::filesystem::exists(locked + "/x.qcow2"),
              "new disk: a folder that cannot be written refuses it, saying why (" + error + ")");
    else
        std::printf("new disk: %s keeps no permissions: the read-only folder's check is skipped\n", work.c_str());
    std::filesystem::permissions(locked, std::filesystem::perms::owner_all);
#endif
}

// The machine's battery-backed memory beside its disk (path + ".nvram"): made at a disk's first start
// in place, mapped for the core and kept; never made for a disk read for its session alone.
void nvram_files(const std::string &work) {
    const synth_image source = build_image(disk_spec());
    const std::string path = work + "/nvram.qcow2";
    const std::string sidecar = path + ".nvram";
    if (!check(save_file(path, source.image), "nvram: image saved")) return;

    // Read for the session alone: none made.
    {
        attached session(path, true);
        check(session.ok && !session.files.nvram && !session.files.nvram_bytes && !std::filesystem::exists(sidecar),
              "nvram: a disk read for its session alone gains no NVRAM file");
    }
    // In place: made all zero (holding nothing), mapped; what the core stores there is in the file
    // once the disk goes, and mapped again next time.
    std::array<u8, machine_nvram::capacity> contents{};
    for (u32 n = 0; n < contents.size(); ++n) contents[n] = static_cast<u8>(n * 31 + 7);
    {
        attached disk(path, false);
        check(disk.ok && disk.files.nvram && disk.files.nvram_bytes == machine_nvram::file_bytes &&
                  std::filesystem::file_size(sidecar) == machine_nvram::file_bytes &&
                  !std::filesystem::exists(sidecar + ".part"),
              "nvram: the disk's first start in place makes its NVRAM file");
        if (!disk.ok || !disk.files.nvram) return;
        check(machine_nvram::stored(disk.files.nvram) == 0 &&
                  std::all_of(disk.files.nvram, disk.files.nvram + machine_nvram::file_bytes, [](u8 v) { return !v; }),
              "nvram: a new NVRAM file holds nothing yet");
        machine_nvram::store(disk.files.nvram, contents);
        disk.close();
    }
    const std::vector<u8> kept = load_file(sidecar);
    check(kept.size() == machine_nvram::file_bytes && machine_nvram::stored(kept.data()) == contents.size() &&
              std::equal(contents.begin(), contents.end(), kept.begin() + machine_nvram::header_bytes) &&
              !std::memcmp(kept.data(), "EMNVRM1", 8),
          "nvram: what the machine stored is in the file once the disk goes");
    {
        attached again(path, false);
        check(again.ok && again.files.nvram && machine_nvram::stored(again.files.nvram) == contents.size() &&
                  std::equal(contents.begin(), contents.end(), machine_nvram::bytes(again.files.nvram)),
              "nvram: the next start maps what was kept");
        again.close();
    }
    {
        attached session(path, true);
        check(session.ok && !session.files.nvram && load_file(sidecar) == kept,
              "nvram: a session-only start leaves the kept NVRAM file alone");
    }

    // A file of another size is not Emusyne's: refused, left as it is, the disk still attached.
    const std::vector<u8> foreign(256, 0xa5);
    check(save_file(sidecar, foreign), "nvram: a 256-byte file in its place");
    {
        attached disk(path, false);
        check(disk.ok && !disk.files.nvram && load_file(sidecar) == foreign,
              "nvram: a file of another size is refused and left as it is");
    }
    // A temporary file a crash left is made again.
    std::filesystem::remove(sidecar);
    check(save_file(sidecar + ".part", std::vector<u8>(7, 1)), "nvram: a temporary file a crash left");
    {
        attached disk(path, false);
        check(disk.ok && disk.files.nvram && !std::filesystem::exists(sidecar + ".part") &&
                  std::filesystem::file_size(sidecar) == machine_nvram::file_bytes,
              "nvram: a temporary file a crash left is made again");
    }

    // A disk that cannot be written gains none: a read-only file, one marked corrupt.
#if !defined(_WIN32)
    const std::string locked = work + "/nvram-ro.qcow2";
    if (check(save_file(locked, source.image), "nvram: read-only image saved")) {
        std::filesystem::permissions(locked, std::filesystem::perms::owner_read | std::filesystem::perms::group_read |
                                                 std::filesystem::perms::others_read);
        if (::access(locked.c_str(), W_OK) != 0) {
            attached disk(locked, false);
            check(disk.ok && !disk.note.empty() && !disk.files.nvram && !std::filesystem::exists(locked + ".nvram"),
                  "nvram: a read-only disk gains no NVRAM file (" + disk.note + ")");
            disk.close();
        } else
            std::printf("nvram: %s keeps no permissions: the read-only disk's check is skipped\n", work.c_str());
        std::filesystem::permissions(locked, std::filesystem::perms::owner_all);
    }
#endif
    synth_spec spec = disk_spec();
    spec.incompatible |= 2;
    const std::string corrupt_path = work + "/nvram-corrupt.qcow2";
    if (check(save_file(corrupt_path, build_image(spec).image), "nvram: corrupt image saved")) {
        attached disk(corrupt_path, false);
        check(disk.ok && !disk.files.nvram && !std::filesystem::exists(corrupt_path + ".nvram"),
              "nvram: a disk marked corrupt gains no NVRAM file");
    }
}

// A qemu-io run holding the image: the attach is refused, saying another program has it (probed only
// once qemu-io has started).
void held_by_qemu(const qemu_tools &q, const std::string &work) {
    const std::string path = work + "/held.qcow2";
    if (!check(save_file(path, build_image(disk_spec()).image), "qemu holds: image saved")) return;
    const auto start = std::chrono::steady_clock::now();
    check(std::system(("qemu-io -f qcow2 -c 'sleep 3000' " + quote(path) + " >/dev/null 2>&1 &").c_str()) == 0,
          "qemu holds: qemu-io holds the image");
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    attached refused(path, false);
    check(!refused.ok && refused.error.find("is open in another program (xemu or QEMU)") != std::string::npos,
          "qemu holds: the attach is refused, saying so (" + refused.error + ")");
    attached session(path, true);
    check(!session.ok, "qemu holds: a read-only attach is refused while qemu writes it");
    bool ok = false;
    while (!ok && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(10000)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        attached later(path, false);
        ok = later.ok;
    }
    check(ok, "qemu holds: the attach succeeds once qemu-io is done");
}

std::atomic<u64> spare{};

// The queue of writes and the copy in memory, against a model: what the machine reads is always the newest, while
// the image takes the writes slowly, the copy loads, runs out of room or goes back, and after a close the file has all.
std::atomic<u32> slow_us{}, load_us{}, loaded_us{}, write_back_us{};
std::atomic<u32> taken_us{}; // from where a write is let through (image_writes has it) to where the image writes it
std::atomic<bool> load_now{};
// Writes into the image let through, one each; below zero, all.
std::atomic<i64> allowed{-1};
std::atomic<u32> write_backs{};
std::atomic<bool> refuse{};
std::atomic<u64> image_writes{};
bool before_disk(qcow2_disk_steps step) {
    if (step != DS_write) {
        write_backs += step == DS_write_back;
        const u32 us = step == DS_load ? load_us.load() : step == DS_loaded ? loaded_us.load() : write_back_us.load();
        if (us) std::this_thread::sleep_for(std::chrono::microseconds(us));
        return step != DS_load || !load_now.load();
    }
    for (i64 let = allowed.load(); let >= 0; let = allowed.load()) {
        if (let > 0 && allowed.compare_exchange_weak(let, let - 1)) break;
        std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
    if (const u32 us = slow_us.load()) std::this_thread::sleep_for(std::chrono::microseconds(us));
    if (refuse.load()) return false;
    image_writes.fetch_add(1);
    if (const u32 us = taken_us.load()) std::this_thread::sleep_for(std::chrono::microseconds(us));
    return true;
}

// The drive over a host that answers late: busy and silent until the host has the bytes, then as ever.
struct late_host {
    disc_answers answer{DA_started};
    u32 starts{}, takes{};
    u64 offset{}, bytes{};
    static bool read(void *context, u64, u8 *out, u64 bytes) {
        std::memset(out, 0x11, static_cast<size_t>(bytes));
        return static_cast<late_host *>(context) != nullptr;
    }
    static bool write(void *, u64, const u8 *, u64) { return true; }
    static bool flush(void *) { return true; }
    static disc_answers start(void *context, u64 offset, u8 *out, u64 bytes) {
        auto &h = *static_cast<late_host *>(context);
        ++h.starts;
        h.offset = offset;
        h.bytes = bytes;
        if (h.answer == DA_done && bytes) std::memset(out, 0x22, static_cast<size_t>(bytes));
        return h.answer;
    }
    static disc_answers start_write(void *context, u64 offset, const u8 *, u64 bytes) {
        auto &h = *static_cast<late_host *>(context);
        ++h.starts;
        h.offset = offset;
        h.bytes = bytes;
        return h.answer;
    }
    static disc_answers take(void *context, u8 *out, u64 bytes) {
        auto &h = *static_cast<late_host *>(context);
        ++h.takes;
        if (h.answer == DA_done && bytes) std::memset(out, 0x33, static_cast<size_t>(bytes));
        return h.answer;
    }
};

void late_drive() {
    late_host host;
    ATA::core d;
    d.endpoint = ATA::core::endpoint_kind::disk;
    d.dma_supported = true;
    d.image_size = 1ull << 20;
    d.heads = 16;
    d.spt = 63;
    d.cyls = 2;
    d.read_at = &late_host::read;
    d.write_at = &late_host::write;
    d.flush_at = &late_host::flush;
    d.start_at = &late_host::start;
    d.take_at = &late_host::take;
    d.start_write_at = &late_host::start_write;
    d.io_context = &host;
    d.soft_reset();
    const auto command = [&](u8 value) {
        d.write_reg(2, 2);
        d.write_reg(3, 5);
        d.write_reg(4, 0);
        d.write_reg(5, 0);
        d.write_reg(6, 0xe0);
        d.write_reg(7, value);
    };
    command(0xc8);
    check(host.starts == 1 && host.offset == 5 * 512 && host.bytes == 1024, "late drive: a read starts with its sectors");
    check(d.status == 0xd0 && !d.irq && !d.dma_pending, "late drive: it is busy and silent");
    check(!d.take_late() && d.status == 0xd0 && !d.irq && host.takes == 1, "late drive: not over, it stays so");
    host.answer = DA_done;
    check(d.take_late() && d.dma_pending && d.status == 0x58 && d.dma_data.size() == 1024 && d.dma_data[0] == 0x33 &&
              d.dma_data[1023] == 0x33, "late drive: over, the bytes are there to be moved");
    check(!d.take_late(), "late drive: it is taken once");
    d.dma_position = d.dma_data.size();
    d.finish_dma();
    check(d.status == 0x50 && d.irq, "late drive: the transfer ends with an interrupt");

    command(0xc8);
    check(d.dma_pending && d.status == 0x58 && d.dma_data[0] == 0x22 && d.late == ATA::core::late_kinds::none,
          "late drive: a read that is done at once is not late");
    host.answer = DA_started;
    command(0xc8);
    host.answer = DA_failed;
    check(d.take_late() && d.status == 0x51 && d.error == 0x40 && d.irq && !d.dma_pending, "late drive: a read that fails says so");

    host.answer = DA_started;
    command(0xe7);
    check(host.bytes == 0 && d.status == 0xd0 && !d.irq, "late drive: a flush is busy and silent");
    host.answer = DA_done;
    check(d.take_late() && d.status == 0x50 && d.irq, "late drive: the flush ends with an interrupt");
    host.answer = DA_started;
    command(0xe7);
    host.answer = DA_failed;
    check(d.take_late() && d.status == 0x51 && d.error == 0x04 && d.irq, "late drive: a flush that fails says so");

    // A write the host cannot take yet: busy and silent once its data has moved, then as ever.
    host.answer = DA_started;
    command(0xca);
    check(d.dma_pending && !d.dma_to_host && d.status == 0x58, "late drive: a write waits for its data");
    d.dma_position = d.dma_data.size();
    d.finish_dma();
    check(host.offset == 5 * 512 && host.bytes == 1024 && d.status == 0xd0 && !d.irq && !d.dma_pending,
          "late drive: with it, a write the host has not taken is busy and silent");
    host.answer = DA_done;
    check(d.take_late() && d.status == 0x50 && d.irq, "late drive: taken, it ends with an interrupt");
    host.answer = DA_started;
    command(0xca);
    d.dma_position = d.dma_data.size();
    d.finish_dma();
    host.answer = DA_failed;
    check(d.take_late() && d.status == 0x51 && d.error == 0x40 && d.irq, "late drive: a write that fails says so");

    host.answer = DA_started;
    command(0xc8);
    d.write_devctl(4);
    d.write_devctl(0);
    host.answer = DA_done;
    check(!d.take_late() && d.status == 0x50 && !d.dma_pending, "late drive: a reset drops the request");
    host.answer = DA_started;
    command(0xc8);
    d.reset();
    host.answer = DA_done;
    check(!d.take_late() && d.status == 0x50 && !d.dma_pending, "late drive: so does a power-on");

    // The DVD: a READ(10) packet the disc has not read is busy until it has, then moves its blocks as ever.
    late_host disc;
    SCSI::device optical;
    optical.attach_reader(&late_host::read, &disc, 64 * 2048, true);
    optical.start_at = &late_host::start;
    optical.take_at = &late_host::take;
    optical.media_changed = false;
    ATA::core dvd;
    dvd.endpoint = ATA::core::endpoint_kind::packet;
    dvd.dma_supported = true;
    dvd.cd = &optical;
    dvd.soft_reset();
    const auto packet = [&](u32 lba, u16 blocks) {
        dvd.write_reg(1, 1); // DMA
        dvd.write_reg(7, 0xa0);
        const u8 cdb[12] = {0x28, 0, static_cast<u8>(lba >> 24), static_cast<u8>(lba >> 16), static_cast<u8>(lba >> 8),
                            static_cast<u8>(lba), 0, static_cast<u8>(blocks >> 8), static_cast<u8>(blocks)};
        for (u32 n = 0; n < 12; n += 2) dvd.atapi_write16(static_cast<u16>(cdb[n] | (cdb[n + 1] << 8)));
    };
    disc.answer = DA_started;
    packet(3, 2);
    check(disc.offset == 3 * 2048 && disc.bytes == 4096, "late DVD: a read starts with its blocks");
    check(dvd.status == 0xd0 && !dvd.irq && !dvd.dma_pending && dvd.late == ATA::core::late_kinds::packet,
          "late DVD: it is busy and silent");
    check(!dvd.take_late() && dvd.status == 0xd0, "late DVD: not over, it stays so");
    disc.answer = DA_done;
    check(dvd.take_late() && dvd.dma_pending && dvd.status == 0x58 && dvd.dma_data.size() == 4096 && dvd.dma_data[0] == 0x33,
          "late DVD: over, the blocks are there to be moved");
    dvd.dma_position = dvd.dma_data.size();
    dvd.finish_dma();
    check(dvd.irq && dvd.status == 0x50, "late DVD: the transfer ends with an interrupt");
    packet(5, 1);
    check(dvd.dma_pending && dvd.dma_data[0] == 0x22 && dvd.late == ATA::core::late_kinds::none,
          "late DVD: a read that is done at once is not late");
    disc.answer = DA_started;
    packet(5, 1);
    disc.answer = DA_failed;
    check(dvd.take_late() && (dvd.status & 1) && optical.sense_key == 5 && dvd.irq, "late DVD: a read that fails says so");
    disc.answer = DA_started;
    packet(70, 1);
    check(!(dvd.status & 0x80) && (dvd.status & 1), "late DVD: past the disc's end fails at once");
}

struct disk_random {
    u64 state;
    u64 next() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    }
    u64 below(u64 limit) { return next() % limit; }
};

synth_spec queue_spec() {
    synth_spec spec;
    spec.size = 320 * cluster - 1024;
    for (u64 c = 0; c < 320; c += 1 + c % 3)
        if (c % 16 != 9) spec.clusters.push_back({c, c % 11 == 4 ? SK_zero : c % 7 == 3 ? SK_compressed : SK_data, static_cast<u8>(c * 5 + 1)});
    return spec;
}

// The long run has every seed of the model and the refcount table growing during write-backs (seconds each).
void queued(const std::string &work, bool long_run) {
    const synth_image source = build_image(queue_spec());
    const std::string path = work + "/queued.qcow2";
    const u64 size = source.expected.size();
    qcow2_disk_before = &before_disk;
    raw_disc_spare_memory = [] { return spare.load(); };
    for (u64 seed = 1; seed <= (long_run ? 16 : 5); ++seed) {
        if (!long_run && seed == 4) continue;
        const std::string name = "queued writes " + std::to_string(seed) + ": ";
        if (!check(save_file(path, source.image), name + "saved")) break;
        disk_random r{seed * 0x9e3779b97f4a7c15ull};
        // Room for the whole disk, for a part of it, for none.
        spare = host_memory_margin() + (seed % 4 == 3 ? 0 : seed % 4 == 2 ? 40 * cluster : 1ull << 30);
        slow_us = seed % 3 == 0 ? 0 : seed % 3 == 1 ? 300 : 3000;
        load_us = seed % 2 ? 0 : 3000;
        // The load beside the traffic, a write crossing its read now and then.
        load_now = seed % 4 == 1;
        loaded_us = seed % 4 == 1 ? 2000 : 0;
        std::vector<u8> model = source.expected;
        attached disk(path, false);
        if (!check(disk.ok, name + "attached (" + disk.error + ")")) break;
        bool same = true, ok = true;
        std::chrono::steady_clock::time_point short_since{};
        for (u32 step = 0; step < 900 && same && ok; ++step) {
            const u64 kind = r.below(100);
            const u64 whole = r.below(4) == 0;
            u64 offset = whole ? r.below(size / cluster) * cluster : r.below(size / 512) * 512;
            u64 bytes = whole ? cluster * (1 + r.below(2)) : 512 * (1 + r.below(r.below(5) ? 16 : 256));
            bytes = std::min(bytes, size - offset);
            if (kind < 45) {
                std::vector<u8> data(bytes);
                const u8 base = static_cast<u8>(r.next());
                for (u64 n = 0; n < bytes; ++n) data[n] = static_cast<u8>(base + n * 7 + (n >> 9));
                ok = disk.write(offset, data);
                std::copy(data.begin(), data.end(), model.begin() + static_cast<std::ptrdiff_t>(offset));
            } else if (kind < 95) {
                std::vector<u8> got(bytes);
                ok = disk.read(offset, got);
                same = std::equal(got.begin(), got.end(), model.begin() + static_cast<std::ptrdiff_t>(offset));
            } else if (kind < 97) {
                ok = disk.flush();
            } else if (kind < 99) {
                // What a whole cluster given back reads as is the image's to say.
                offset = offset / cluster * cluster;
                bytes = std::min(cluster, size - offset);
                std::vector<u8> got(bytes);
                ok = disk.files.disc_rd.discard(disk.files.disc_rd.ctx, offset, bytes) && disk.read(offset, got);
                same = std::all_of(got.begin(), got.end(), [](u8 v) { return !v; }) ||
                       std::equal(got.begin(), got.end(), model.begin() + static_cast<std::ptrdiff_t>(offset));
                std::copy(got.begin(), got.end(), model.begin() + static_cast<std::ptrdiff_t>(offset));
            } else if (seed % 5 == 0) {
                // Short of memory: the copy goes back within a second or so, beside the requests.
                spare = 0;
                if (short_since == std::chrono::steady_clock::time_point{}) short_since = std::chrono::steady_clock::now();
            } else std::this_thread::sleep_for(std::chrono::microseconds(r.below(3000)));
            if (short_since != std::chrono::steady_clock::time_point{} &&
                std::chrono::steady_clock::now() - short_since < std::chrono::milliseconds(1300))
                std::this_thread::sleep_for(std::chrono::microseconds(1500));
        }
        check(ok, name + "every request is answered");
        check(same, name + "every read is of the newest bytes");
        if (seed % 5 == 0 && long_run) std::this_thread::sleep_for(std::chrono::milliseconds(2200));
        check(disk_matches(disk, model), name + "the whole disk reads as written");
        disk.close();
        opened_image reopened = open_path(path, host_options());
        if (!check(reopened.img != nullptr, name + "reopened (" + reopened.error + ")")) break;
        check(reads_match(*reopened.img, model, ~0u, name + "the file"), name + "closing left the file with every write");
        check(reopened.img->check().clean(), name + "our check finds nothing");
    }
    slow_us = load_us = loaded_us = 0;
    load_now = false;
    spare = host_memory_margin() + (1ull << 30);

    // A write is taken at once however slow the image is; a flush waits for every write before it.
    {
        check(save_file(path, source.image), "queue: saved");
        attached disk(path, false);
        std::vector<u8> model = source.expected;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        slow_us = 10000;
        image_writes = 0;
        const auto began = std::chrono::steady_clock::now();
        bool ok = disk.ok;
        // Clusters the image has no data in: the file's tables have them only once written back or flushed.
        const auto fresh = [](u32 n) { return (9 + 16 * static_cast<u64>(n)) * cluster; };
        for (u32 n = 0; n < 20; ++n) {
            const std::vector<u8> data(cluster, static_cast<u8>(n + 1));
            ok &= disk.write(fresh(n), data);
            std::copy(data.begin(), data.end(), model.begin() + static_cast<std::ptrdiff_t>(fresh(n)));
        }
        const auto taken = std::chrono::steady_clock::now() - began;
        check(ok && taken < std::chrono::milliseconds(150), "queue: twenty slow writes are taken at once");
        check(disk_matches(disk, model), "queue: they read back while they wait");
        check(disk.flush() && image_writes.load() == 20, "queue: a flush returns when the image has them all");
        slow_us = 0;
        std::string share_error;
        std::unique_ptr<qcow2::file_io> shared = qcow2_host::open_file(path, false, share_error, true);
        qcow2::image reader;
        bool on_file = shared && reader.open(std::move(shared), path, qcow2_host::options(), share_error);
        for (u32 n = 0; n < 20 && on_file; ++n) {
            std::vector<u8> seen(cluster);
            on_file = reader.read(fresh(n), seen) && seen == std::vector<u8>(cluster, static_cast<u8>(n + 1));
        }
        check(on_file, "queue: after the flush another reader of the file finds them");
    }

    // Past its limit a write waits for room; none is lost.
    {
        check(save_file(path, source.image), "queue limit: saved");
        attached disk(path, false);
        std::vector<u8> model = source.expected;
        slow_us = 300;
        image_writes = 0;
        bool ok = disk.ok;
        u64 most = 0, most_late = 0;
        for (u32 n = 0; n < 3000 && ok; ++n) {
            const std::vector<u8> data(512, static_cast<u8>(n * 3 + 1));
            const u64 at = (n % 300) * cluster;
            ok = disk.write(at, data);
            std::copy(data.begin(), data.end(), model.begin() + static_cast<std::ptrdiff_t>(at));
            const u64 waiting = n + 1 - std::min<u64>(n + 1, image_writes.load());
            most = std::max(most, waiting);
            if (n > 1500) most_late = std::max(most_late, waiting);
        }
        slow_us = 0;
        check(ok && disk_matches(disk, model), "queue limit: every write is taken and reads back");
        // 300 us a write: a quarter of a second is about 830.
        check(most <= 1100 && most_late <= 1100, "queue limit: the queue stays within its limit (" + std::to_string(most) +
                                                      ", then " + std::to_string(most_late) + ")");
    }

    // An image that refuses: writes are still taken and read back, they go in once it can, and a flush says it refused.
    {
        check(save_file(path, source.image), "refused: saved");
        attached disk(path, false);
        std::vector<u8> model = source.expected;
        refuse = true;
        const std::vector<u8> first(cluster, 0x5a), second(cluster, 0xa5);
        check(disk.write(3 * cluster, first), "refused: the first write is taken");
        std::copy(first.begin(), first.end(), model.begin() + 3 * static_cast<std::ptrdiff_t>(cluster));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        check(disk.write(4 * cluster, second), "refused: the next write is taken too: only a flush says");
        std::copy(second.begin(), second.end(), model.begin() + 4 * static_cast<std::ptrdiff_t>(cluster));
        check(disk_matches(disk, model), "refused: both read back");
        // The image takes them on a retry, before any flush: the flush still says it refused, once. (A flush while
        // it still refuses fails too: the late flush's test.)
        // The flush comes while the image is still at the write it refused before: it waits for how that ends.
        const u64 before = image_writes.load();
        taken_us = 50000;
        refuse = false;
        for (const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
             image_writes.load() == before && std::chrono::steady_clock::now() < end;)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        check(image_writes.load() > before, "refused: once it can, the image takes them");
        check(!disk.flush(), "refused, then taken: the flush says it was refused");
        check(disk.flush(), "refused, then taken: once");
        taken_us = 0;
        disk.close();
        opened_image reopened = open_path(path, host_options());
        check(reopened.img && reads_match(*reopened.img, model, ~0u, "refused: the file"), "refused: the file has both");
    }

    // Closed while it refuses, it ends; the image is whole without the write.
    {
        check(save_file(path, source.image), "refused at close: saved");
        attached disk(path, false);
        refuse = true;
        check(disk.write(6 * cluster, std::vector<u8>(512, 0x11)), "refused at close: the write is taken");
        disk.close();
        refuse = false;
        opened_image reopened = open_path(path, host_options());
        check(reopened.img && reopened.img->check().clean(), "refused at close: our check finds nothing");
        check(reopened.img && reads_match(*reopened.img, source.expected, ~0u, "refused at close: the file"),
              "refused at close: the file is as it was");
    }

    // A flush and a read that the machine does not wait for: the flush is over when the image has every write, one
    // that is dropped is not mistaken for the next, and a read gets the newest bytes.
    {
        check(save_file(path, source.image), "late: saved");
        spare = 0; // no copy
        attached disk(path, false);
        const auto &d = disk.files.disc_rd;
        std::vector<u8> model = source.expected;
        slow_us = 10000;
        image_writes = 0;
        for (u32 n = 0; n < 5; ++n) {
            const std::vector<u8> data(cluster, static_cast<u8>(0x60 + n));
            check(disk.write(n * cluster, data), "late: a write is taken");
            std::copy(data.begin(), data.end(), model.begin() + static_cast<std::ptrdiff_t>(n * cluster));
        }
        const auto began = std::chrono::steady_clock::now();
        disc_answers answer = d.start(d.ctx, 0, nullptr, 0);
        check(answer == DA_started && std::chrono::steady_clock::now() - began < std::chrono::milliseconds(20),
              "late: a flush with slow writes ahead of it starts and returns");
        check(d.take(d.ctx, nullptr, 0) == DA_started, "late: it is not over");
        while ((answer = d.take(d.ctx, nullptr, 0)) == DA_started) std::this_thread::sleep_for(std::chrono::microseconds(100));
        check(answer == DA_done && image_writes.load() == 5, "late: it is over when the image has all five");
        slow_us = 10000;
        for (u32 n = 0; n < 6; ++n) check(disk.write((9 + n) * cluster, std::vector<u8>(512, 0x99)), "late: a write is taken");
        for (u32 n = 0; n < 6; ++n) std::fill_n(model.begin() + (9 + n) * static_cast<std::ptrdiff_t>(cluster), 512, static_cast<u8>(0x99));
        check(d.start(d.ctx, 0, nullptr, 0) == DA_started, "late: a flush starts, to be dropped");
        std::vector<u8> got(cluster);
        const auto asked = std::chrono::steady_clock::now();
        answer = d.start(d.ctx, 9 * cluster, got.data(), cluster);
        check(answer == DA_started && std::chrono::steady_clock::now() - asked < std::chrono::milliseconds(30),
              "late: a read asked while the dropped flush runs does not wait for it");
        check(d.take(d.ctx, got.data(), cluster) == DA_started, "late: the dropped flush's end is not its answer");
        while (answer == DA_started) answer = d.take(d.ctx, got.data(), cluster);
        check(answer == DA_done && std::equal(got.begin(), got.end(), model.begin() + 9 * static_cast<std::ptrdiff_t>(cluster)),
              "late: the read after it has the newest bytes");
        slow_us = 0;
        disk_random r{4711};
        bool same = true;
        for (u32 n = 0; n < 600 && same; ++n) {
            const u64 bytes = 512 * (1 + r.below(64)), at = std::min(r.below(size / 512) * 512, size - bytes);
            std::vector<u8> data(bytes);
            for (u8 &v : data) v = static_cast<u8>(r.next());
            const bool ok = disk.write(at, data);
            std::copy(data.begin(), data.end(), model.begin() + static_cast<std::ptrdiff_t>(at));
            const u64 length = 512 * (1 + r.below(64)), from = std::min(r.below(size / 512) * 512, size - length);
            got.assign(length, 0);
            answer = d.start(d.ctx, from, got.data(), length);
            while (answer == DA_started) answer = d.take(d.ctx, got.data(), length);
            same = ok && answer == DA_done && std::equal(got.begin(), got.end(), model.begin() + static_cast<std::ptrdiff_t>(from));
        }
        check(same, "late: reads among writes have the newest bytes");
        // The queue full of slow writes: a write is not taken at once but answered late, after those before it.
        check(disk.flush(), "late writes: flushed");
        slow_us = 10000;
        // Long enough for the queue to learn how slow the image is.
        for (u32 n = 0; n < 24; ++n) disk.write(n * cluster, std::vector<u8>(4096, 0x10));
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        bool late_seen = false, quick = true;
        for (u32 n = 0; n < 40; ++n) {
            const std::vector<u8> data(4096, static_cast<u8>(0x20 + n));
            const auto asked = std::chrono::steady_clock::now();
            answer = d.start_write(d.ctx, n * cluster, data.data(), data.size());
            quick &= std::chrono::steady_clock::now() - asked < std::chrono::milliseconds(15);
            late_seen |= answer == DA_started;
            while (answer == DA_started) answer = d.take(d.ctx, nullptr, 0);
            check(answer == DA_done, "late writes: each is taken");
            std::copy(data.begin(), data.end(), model.begin() + static_cast<std::ptrdiff_t>(n * cluster));
        }
        slow_us = 0;
        check(late_seen, "late writes: some wait on the late thread");
        check(quick, "late writes: none waits on the machine's");
        check(disk_matches(disk, model), "late writes: the disk reads them in order");
        check(disk.flush(), "late writes: flushed after");
        refuse = true;
        check(disk.write(0, std::vector<u8>(512, 1)), "late: a write is taken");
        answer = d.start(d.ctx, 0, nullptr, 0);
        while (answer == DA_started) answer = d.take(d.ctx, nullptr, 0);
        check(answer == DA_failed, "late: a flush that cannot be done fails");
        refuse = false;
        spare = host_memory_margin() + (1ull << 30);
    }

    // Small clusters, so that the refcount table grows as the machine writes, with write-backs that take long and
    // flushes, reads and discards beside them: what waits for a write-back has the image to itself.
    for (u64 seed = 1; seed <= (long_run ? 2 : 0); ++seed) {
        synth_spec small;
        small.cluster_bits = 9;
        small.size = 24ull << 20;
        const std::string name = "growing " + std::to_string(seed) + ": ";
        check(save_file(path, build_image(small).image), name + "saved");
        spare = seed == 1 ? 0 : host_memory_margin() + (1ull << 30);
        write_back_us = 3000000;
        write_backs = 0;
        std::vector<u8> model(small.size);
        attached disk(path, false);
        disk_random r{seed * 977};
        std::atomic<bool> stop{};
        std::atomic<bool> fine{true};
        // Its own part of the disk: the last 4 MB.
        const u64 mine = small.size - (4ull << 20);
        std::thread other([&] {
            disk_random q{seed * 31};
            std::vector<u8> got(4096), part(4ull << 20);
            u32 flushed = 0;
            while (!stop.load()) {
                const u64 at = q.below((part.size() - 4096) / 512) * 512;
                const u64 kind = q.below(20);
                if (kind < 8) {
                    const std::vector<u8> data(4096, static_cast<u8>(1 + q.below(255)));
                    if (!disk.write(mine + at, data)) fine = false;
                    std::copy(data.begin(), data.end(), part.begin() + static_cast<std::ptrdiff_t>(at));
                } else if (kind < 18) {
                    if (!disk.read(mine + at, got) || !std::equal(got.begin(), got.end(), part.begin() + static_cast<std::ptrdiff_t>(at))) fine = false;
                } else if (kind == 18) {
                    if (!disk.files.disc_rd.discard(disk.files.disc_rd.ctx, mine + at, 4096)) fine = false;
                    std::fill_n(part.begin() + static_cast<std::ptrdiff_t>(at), 4096, static_cast<u8>(0));
                } else if (seed == 2 && write_backs.load() != flushed) { // one is in flight
                    flushed = write_backs.load();
                    if (!disk.flush()) fine = false;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(q.below(400)));
            }
            std::copy(part.begin(), part.end(), model.begin() + static_cast<std::ptrdiff_t>(mine));
        });
        bool ok = disk.ok, same = true;
        u32 n = 0;
        const auto wait_for_write_back = [&] {
            const u32 had = write_backs.load();
            for (u32 ms = 0; ms < 8000 && write_backs.load() == had; ++ms) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        };
        for (u64 at = 0; at + 8192 <= mine && ok && same;) {
            // The table grows at 8 and at 16 MB: a write-back is in flight then.
            if (at == 7ull << 20 || at == 15ull << 20) wait_for_write_back();
            {
                std::vector<u8> data(8192);
                for (u8 &v : data) v = static_cast<u8>(r.next());
                ok = disk.write(at, data);
                std::copy(data.begin(), data.end(), model.begin() + static_cast<std::ptrdiff_t>(at));
                at += 8192;
            }
            std::vector<u8> got(2048);
            const u64 from = std::min(r.below((at + 4096) / 512) * 512, mine - 2048);
            ok &= disk.read(from, got);
            same = std::equal(got.begin(), got.end(), model.begin() + static_cast<std::ptrdiff_t>(from));
            if (n++ % 4 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        stop = true;
        other.join();
        write_back_us = 0;
        check(ok && same && fine.load(), name + "every read is of the newest bytes");
        check(write_backs.load() > 0, name + "a write-back was in flight");
        check(disk_matches(disk, model), name + "the whole disk reads as written");
        disk.close();
        opened_image reopened = open_path(path, host_options());
        if (!check(reopened.img != nullptr, name + "reopened (" + reopened.error + ")")) break;
        check(reads_match(*reopened.img, model, ~0u, name + "the file"), name + "closing left the file with every write");
        check(reopened.img->check().clean(), name + "our check finds nothing");
    }
    spare = host_memory_margin() + (1ull << 30);

    // Late writes on a slow image, its queue learnt to be short. One that finds the queue full and gets room within
    // the moment the machine waits is answered at once, as done; one dropped (a reset) is never done, even once
    // room comes, and the write after it to the same place is the one that stays.
    {
        check(save_file(path, source.image), "dropped: saved");
        attached disk(path, false);
        const auto &d = disk.files.disc_rd;
        std::vector<u8> model = source.expected;
        slow_us = 10000;
        bool ok = disk.ok;
        for (u32 n = 0; n < 24; ++n) ok &= disk.write(n * cluster, std::vector<u8>(4096, 0x30));
        for (u32 n = 0; n < 24; ++n) std::fill_n(model.begin() + n * static_cast<std::ptrdiff_t>(cluster), 4096, static_cast<u8>(0x30));
        check(ok && disk.flush(), "dropped: the queue has learnt the image is slow");
        slow_us = 0;
        allowed = 0;
        // Full: the next write is late.
        const auto fill = [&](u8 value) {
            for (u32 n = 0; n < 6000; ++n) {
                const std::vector<u8> data(4096, value);
                const u64 at = (40 + n % 200) * cluster;
                const disc_answers answer = d.start_write(d.ctx, at, data.data(), data.size());
                if (answer == DA_started) return at;
                std::copy(data.begin(), data.end(), model.begin() + static_cast<std::ptrdiff_t>(at));
            }
            return u64{0};
        };
        u64 late_at = fill(0x41);
        check(late_at != 0, "dropped: a write finds the queue full and is late");
        // Room within the moment, each time: never answered as failed. The image takes a write at a time until the
        // late one has room: how many that is is the queue's to say, as it shortens once the image proves slower (and
        // a sleep of microseconds lasts a millisecond or more on Windows, which the writes' times take in).
        const auto answered = [&] {
            disc_answers late;
            while ((late = d.take(d.ctx, nullptr, 0)) == DA_started) {
                i64 none = 0;
                allowed.compare_exchange_strong(none, 1);
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
            return late;
        };
        bool none_failed = true;
        std::vector<u8> data(4096, 0x41);
        allowed = 1;
        disc_answers answer = answered();
        none_failed &= answer == DA_done;
        std::copy(data.begin(), data.end(), model.begin() + static_cast<std::ptrdiff_t>(late_at));
        for (u32 trial = 0; trial < 60; ++trial) {
            const u64 at = (40 + trial % 200) * cluster;
            data.assign(4096, static_cast<u8>(0x50 + trial));
            allowed = 1;
            answer = d.start_write(d.ctx, at, data.data(), data.size());
            if (answer == DA_started) answer = answered();
            none_failed &= answer == DA_done;
            std::copy(data.begin(), data.end(), model.begin() + static_cast<std::ptrdiff_t>(at));
        }
        check(none_failed, "dropped: a late write that gets room is never answered as failed");
        // Dropped while it waits for room.
        late_at = fill(0x62);
        check(late_at != 0, "dropped: another write is late");
        d.drop(d.ctx);
        allowed = -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        check(disk.flush() && disk_matches(disk, model), "dropped: once room comes, the dropped write is not there");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        check(disk_matches(disk, model), "dropped: nor later");
        // Dropped, then a write to the same place: that one stays.
        allowed = 0;
        late_at = fill(0x73);
        check(late_at != 0, "dropped, then written over: a write is late");
        d.drop(d.ctx);
        data.assign(4096, 0x7e);
        answer = d.start_write(d.ctx, late_at, data.data(), data.size());
        allowed = -1;
        while (answer == DA_started) answer = d.take(d.ctx, nullptr, 0);
        std::copy(data.begin(), data.end(), model.begin() + static_cast<std::ptrdiff_t>(late_at));
        check(answer == DA_done && disk.flush() && disk_matches(disk, model), "dropped, then written over: the newer write stays");
        disk.close();
        opened_image reopened = open_path(path, host_options());
        check(reopened.img && reads_match(*reopened.img, model, ~0u, "dropped: the file"), "dropped: the file has the same");
        allowed = -1;
    }

    // Reads on another thread, as the save tools', while the machine writes: each is of one write or another, whole.
    {
        check(save_file(path, source.image), "two readers: saved");
        attached disk(path, false);
        slow_us = 200;
        bool ok = disk.ok;
        for (u64 c = 0; c < 64; ++c) ok &= disk.write(c * cluster, std::vector<u8>(cluster, 1));
        std::atomic<bool> stop{};
        std::atomic<bool> whole{true};
        std::thread other([&] {
            disk_random r{77};
            std::vector<u8> got(cluster);
            while (!stop.load()) {
                if (!disk.read(r.below(64) * cluster, got)) whole = false;
                if (!got[0] || !std::all_of(got.begin(), got.end(), [&](u8 v) { return v == got[0]; })) whole = false;
            }
        });
        disk_random r{78};
        for (u32 n = 0; n < 1500 && ok; ++n) ok = disk.write(r.below(64) * cluster, std::vector<u8>(cluster, static_cast<u8>(1 + r.below(255))));
        stop = true;
        other.join();
        slow_us = 0;
        check(ok && whole.load(), "two readers: every read is of whole writes");
    }
    std::filesystem::remove(path);
    qcow2_disk_before = nullptr;
    raw_disc_spare_memory = nullptr;
}

#if !defined(_WIN32) // a file another handle reads cannot be written there

// A disc's copy in memory, shown by what its file holds after the load: where the copy answers, a changed
// file is not seen.
// The long run loads it in the background too (seconds each way).
void disc_in_memory(const std::string &work, bool long_run) {
    constexpr u64 block = 65536, size = 50ull * 1024 * 1024 + 2048;
    const std::string path = work + "/disc.iso";
    std::vector<u8> disc(size);
    const auto empty = [](u64 at) { return (at / block) % 16 == 5; };
    for (u64 at = 0; at < size; ++at) disc[at] = empty(at) ? 0 : static_cast<u8>(1 + (at * 31 + at / block) % 200);
    const std::vector<u8> other(size, 0xee);
    raw_disc_spare_memory = [] { return spare.load(); };
    const auto reads = [](const multi_file_set &files, u64 offset, u64 bytes) {
        std::vector<u8> out(bytes);
        return files.disc_rd.read_bytes(files.disc_rd.ctx, offset, out.data(), bytes) ? out : std::vector<u8>{};
    };
    for (const CHD_LOAD_MODE mode : {CHD_TO_RAM, CHD_ASYNC, CHD_AUTO}) {
        if (!long_run && mode != CHD_TO_RAM) continue;
        const std::string name = mode == CHD_TO_RAM  ? "disc before it starts: "
                                 : mode == CHD_ASYNC ? "disc in the background: "
                                                     : "small disc, automatic: ";
        if (!check(save_file(path, disc), name + "saved")) break;
        spare = host_memory_margin() + (1ull << 30);
        multi_file_set files;
        files.chd_mode = mode;
        if (!check(raw_disc_attach(&files, path.c_str(), 0, size, "test disc"), name + "attached")) break;
        check(reads(files, 0, size) == disc, name + "reads as the file");
        std::this_thread::sleep_for(std::chrono::milliseconds(mode == CHD_TO_RAM ? 0 : 1500));
        check(save_file(path, other), name + "file changed");
        check(reads(files, 0, size) == disc, name + "reads from memory");
        // Short of memory, the copy goes back while the machine reads the disc: a read is of one or the other.
        spare = 0;
        bool whole = true, gone = false;
        for (const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(3500);
             whole && !gone && std::chrono::steady_clock::now() < end;) {
            gone = true;
            for (u64 at = 2048; at + 6000 < size && whole; at += 3 * 1024 * 1024 + 2048) {
                const std::vector<u8> got = reads(files, at, 4096);
                const bool from_file = got == std::vector<u8>(4096, 0xee);
                whole = from_file || got == std::vector<u8>(disc.begin() + static_cast<i64>(at), disc.begin() + static_cast<i64>(at) + 4096);
                gone &= from_file;
            }
        }
        check(whole, name + "reads stay whole while memory goes back");
        const std::vector<u8> after = reads(files, 0, size);
        bool from_file = after.size() == size;
        for (u64 at = 0; at < size && from_file; at += 4096) from_file = after[at] == 0xee || (empty(at) && !after[at]);
        check(from_file, name + "read from the file again");
    }
    // Reads the machine need not wait for: they answer as the file does, from memory or not.
    for (const CHD_LOAD_MODE mode : {CHD_STREAM, CHD_ASYNC}) {
        const std::string name = mode == CHD_STREAM ? "disc read as asked, late: " : "disc in the background, late: ";
        if (!check(save_file(path, disc), name + "saved")) break;
        spare = host_memory_margin() + (1ull << 30);
        multi_file_set files;
        files.chd_mode = mode;
        if (!check(raw_disc_attach(&files, path.c_str(), 0, size, "test disc"), name + "attached")) break;
        const auto &d = files.disc_rd;
        bool same = true;
        for (u64 at = 0; at + 65536 <= size && same; at += 65536 * 7 + 2048) {
            std::vector<u8> got(65536);
            disc_answers answer = d.start(d.ctx, at, got.data(), got.size());
            while (answer == DA_started) answer = d.take(d.ctx, got.data(), got.size());
            same = answer == DA_done && std::equal(got.begin(), got.end(), disc.begin() + static_cast<i64>(at));
        }
        check(same, name + "each read has the file's bytes");
        std::vector<u8> got(2048);
        check(d.start(d.ctx, size - 1024, got.data(), got.size()) == DA_failed, name + "past the end fails");
        // One never taken: the next waits for it and is not mixed up with it.
        check(d.start(d.ctx, 0, got.data(), got.size()) != DA_failed, name + "one is started and dropped");
        disc_answers answer = d.start(d.ctx, 4096, got.data(), got.size());
        while (answer == DA_started) answer = d.take(d.ctx, got.data(), got.size());
        check(answer == DA_done && std::equal(got.begin(), got.end(), disc.begin() + 4096), name + "the next has its own bytes");
        files.disc_source.reset();
    }
    // No more than what leaves the margin free: nothing is copied.
    check(save_file(path, disc), "disc without room: saved");
    spare = host_memory_margin() - 1;
    multi_file_set files;
    files.chd_mode = CHD_TO_RAM;
    check(raw_disc_attach(&files, path.c_str(), 0, size, "test disc") && save_file(path, other) && reads(files, 0, size) == other,
          "disc without room: read from the file");
    // Read ahead, the file answers each read.
    check(save_file(path, disc), "disc read ahead: saved");
    spare = host_memory_margin() + (1ull << 30);
    files.chd_mode = CHD_READ_AHEAD;
    if (check(raw_disc_attach(&files, path.c_str(), 0, size, "test disc"), "disc read ahead: attached")) {
        check(reads(files, 0, size) == disc, "disc read ahead: reads as the file");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(save_file(path, other) && reads(files, 0, size) == other, "disc read ahead: read from the file");
    }
    // A disc in memory would answer the blocks it found empty with zeros.
    const u64 large = (host_physical_memory() / 4 + 2047) / 2048 * 2048;
    spare = host_memory_margin() + (64ull << 20);
    files.chd_mode = CHD_AUTO;
    check(save_file(path, {}), "large disc, automatic: saved");
    std::filesystem::resize_file(path, large);
    if (check(raw_disc_attach(&files, path.c_str(), 0, large, "test disc"), "large disc, automatic: attached")) {
        check(reads(files, 0, 4096) == std::vector<u8>(4096), "large disc, automatic: reads as the file");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::fstream(path, std::ios::binary | std::ios::in | std::ios::out).write(reinterpret_cast<const char *>(other.data()), 4096);
        check(reads(files, 0, 4096) == std::vector<u8>(4096, 0xee), "large disc, automatic: read from the file");
    }
    files.disc_source.reset();
    std::filesystem::remove(path);
    raw_disc_spare_memory = nullptr;
}
#endif


// Memory another copy takes while the disk's loads (the game disc's, at the same start) counts: the disk's copy stops
// near the margin, not at the limit it set when it began.
std::atomic<u32> margin_steps{};
void copy_keeps_margin(const std::string &work) {
    synth_spec spec;
    spec.size = 64ull << 20; // the most whose expected bytes the image keeps
    for (u64 c = 0; c < spec.size / cluster; ++c) spec.clusters.push_back({c, SK_data, static_cast<u8>(c * 3 + 1)});
    const synth_image source = build_image(spec);
    const std::string path = work + "/margin.qcow2";
    if (!check(save_file(path, source.image), "margin: saved")) return;
    raw_disc_spare_memory = [] { return spare.load(); };
    qcow2_disk_before = [](qcow2_disk_steps step) {
        if (step == DS_loaded && ++margin_steps == 20) spare = host_memory_margin() - 1;
        return true;
    };
    spare = host_memory_margin() + (1ull << 30);
    margin_steps = 0;
    {
        attached disk(path, false);
        check(disk.ok, "margin: attached (" + disk.error + ")");
        u32 last = ~0u;
        for (u32 ms = 0; ms < 10000 && margin_steps.load() != last; ms += 200) {
            last = margin_steps.load();
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        // 16 MB of 256 KB steps past the drop, and the step that finds it.
        check(margin_steps.load() <= 20 + 64 + 2, "margin: the load stops once memory is short (" +
                                                       std::to_string(margin_steps.load()) + " of 256 steps)");
        std::vector<u8> got(cluster);
        check(disk.read(300 * cluster, got) && std::equal(got.begin(), got.end(), source.expected.begin() + 300 * static_cast<std::ptrdiff_t>(cluster)),
              "margin: the rest reads from the file");
        disk.close();
    }
    std::filesystem::remove(path);
    qcow2_disk_before = nullptr;
    raw_disc_spare_memory = nullptr;
}

} // namespace

int run_frontend(const std::string &work, bool long_run) {
    std::error_code ignored;
    std::filesystem::remove_all(work, ignored);
    std::filesystem::create_directories(work, ignored);
    const qemu_tools q(work);
    in_place(q, work);
    corrupt(work);
    imports(work);
    new_disks(q, work);
    nvram_files(work);
    late_drive();
    queued(work, long_run);
    copy_keeps_margin(work);
    chd_discs(work);
#if !defined(_WIN32)
    disc_in_memory(work, long_run);
#endif
    if (q.available) held_by_qemu(q, work);
    else std::printf("qemu-img and qemu-io not found: the qemu checks are skipped\n");
    std::printf("frontend: %llu checks, %llu failures\n", static_cast<unsigned long long>(totals.checks),
                static_cast<unsigned long long>(totals.failures));
    if (!totals.failures) std::filesystem::remove_all(work, ignored);
    return totals.failures ? 1 : 0;
}

} // namespace qcow2_test
