#pragma once
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "helpers/int.h"
#include "helpers/qcow2/qcow2_image.h"

#include "fault_file.h"

namespace qcow2_test {

// Exit status for a test that cannot run here (ctest's SKIP_RETURN_CODE).
constexpr int skip_status = 77;

struct tally {
    u64 checks{};
    u64 failures{};
};
extern tally totals;

// Counts a check; prints the label when it fails. Returns good.
bool check(bool good, const std::string &label);

// Files the resolver of memory_options() opens, by the name an image stores.
using memory_files = std::map<std::string, std::vector<u8>>;
// Options whose resolver opens files from `files` (as fault_files) and whose inflater is the
// front end's.
qcow2::open_options memory_options(const memory_files *files = nullptr, u64 cache_bytes = 1 << 20);
// The front end's options: files on disk, relative to the naming image.
qcow2::open_options host_options(u64 cache_bytes = 1 << 20);

// An image opened from memory; img is null when the open failed (error says why).
struct opened_image {
    std::unique_ptr<qcow2::image> img;
    std::shared_ptr<fault_state> state;
    std::string error;
};
opened_image open_memory(std::vector<u8> bytes, const qcow2::open_options &options);
opened_image open_path(const std::string &path, const qcow2::open_options &options);

// Reads a disk (snapshot ~0u: the live one) whole, then in pieces of odd sizes from odd offsets,
// comparing each with expected.
bool reads_match(qcow2::image &img, const std::vector<u8> &expected, u32 snapshot, const std::string &label);

std::vector<u8> load_file(const std::string &path);
bool save_file(const std::string &path, const std::vector<u8> &bytes);

// qemu-img and qemu-io, run as programs in a work directory.
struct qemu_tools {
    std::string work;
    std::string log;
    bool available{};
    explicit qemu_tools(std::string directory);
    [[nodiscard]] std::string path(const std::string &name) const;
    // Runs a command line, its output appended to the log; true when it exits 0.
    bool run(const std::string &command) const;
    bool img(const std::string &arguments) const { return run("qemu-img " + arguments); }
    // qemu-io on an image, one -c per command.
    bool io(const std::string &image, const std::vector<std::string> &commands, const std::string &options = "") const;
    // The image's disk (or a snapshot's) as qemu-img convert writes it raw.
    bool convert_raw(const std::string &image, const std::string &snapshot, std::vector<u8> &out) const;
    // qemu-img check's corruptions and leaks; false when it does not report them.
    bool check(const std::string &image, u64 &corruptions, u64 &leaks, u64 &check_errors) const;
    void remove(const std::string &name) const;
};

std::string quote(const std::string &text);

} // namespace qcow2_test
