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
    // does) finds it once the write-back has run, a second after the last write.
    const auto peek = [&](std::vector<u8> &out) {
        std::string share_error;
        std::unique_ptr<qcow2::file_io> shared = qcow2_host::open_file(path, false, share_error, true);
        qcow2::image reader;
        return shared && reader.open(std::move(shared), path, qcow2_host::options(), share_error) &&
               reader.read(30 * cluster, out);
    };
    std::vector<u8> fresh(cluster, 0x77), seen(cluster);
    const auto written = std::chrono::steady_clock::now();
    check(disk.write(30 * cluster, fresh), "in place: a write to a new cluster");
    std::copy(fresh.begin(), fresh.end(), model.begin() + static_cast<std::ptrdiff_t>(30 * cluster));
    const bool soon = std::chrono::steady_clock::now() - written < std::chrono::milliseconds(500);
    check(peek(seen) && (!soon || seen == std::vector<u8>(cluster, 0)),
          "in place: until the write-back, the file's tables do not have it");
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    check(peek(seen) && seen == fresh, "in place: after the write-back, the file's tables have it");

    // Held by the machine: no second opener.
    attached second(path, false);
    check(!second.ok && second.error.find("is open in another program") != std::string::npos,
          "in place: a second attach is refused while the machine has it (" + second.error + ")");
    attached reader(path, true);
    check(!reader.ok, "in place: a read-only attach is refused while the machine writes it");
    disk.close();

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

#if !defined(_WIN32) // a file another handle reads cannot be written there
std::atomic<u64> spare{};

// A disc's copy in memory, shown by what its file holds after the load: where the copy answers, a changed
// file is not seen.
void disc_in_memory(const std::string &work) {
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
        bool whole = true;
        for (const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(3500); std::chrono::steady_clock::now() < end;)
            for (u64 at = 2048; at + 6000 < size && whole; at += 3 * 1024 * 1024 + 2048) {
                const std::vector<u8> got = reads(files, at, 4096);
                whole = got == std::vector<u8>(disc.begin() + static_cast<i64>(at), disc.begin() + static_cast<i64>(at) + 4096) ||
                        got == std::vector<u8>(4096, 0xee);
            }
        check(whole, name + "reads stay whole while memory goes back");
        const std::vector<u8> after = reads(files, 0, size);
        bool from_file = after.size() == size;
        for (u64 at = 0; at < size && from_file; at += 4096) from_file = after[at] == 0xee || (empty(at) && !after[at]);
        check(from_file, name + "read from the file again");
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

} // namespace

int run_frontend(const std::string &work) {
    std::error_code ignored;
    std::filesystem::remove_all(work, ignored);
    std::filesystem::create_directories(work, ignored);
    const qemu_tools q(work);
    in_place(q, work);
    corrupt(work);
    imports(work);
    new_disks(q, work);
    nvram_files(work);
#if !defined(_WIN32)
    disc_in_memory(work);
#endif
    if (q.available) held_by_qemu(q, work);
    else std::printf("qemu-img and qemu-io not found: the qemu checks are skipped\n");
    std::printf("frontend: %llu checks, %llu failures\n", static_cast<unsigned long long>(totals.checks),
                static_cast<unsigned long long>(totals.failures));
    if (!totals.failures) std::filesystem::remove_all(work, ignored);
    return totals.failures ? 1 : 0;
}

} // namespace qcow2_test
