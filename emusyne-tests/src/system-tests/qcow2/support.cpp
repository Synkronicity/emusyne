#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>

#include "qcow2_host.h"

#include "support.h"

namespace qcow2_test {

tally totals;

bool check(bool good, const std::string &label) {
    static const bool verbose = std::getenv("QCOW2_TEST_VERBOSE") != nullptr;
    if (verbose) std::fprintf(stderr, "check %s\n", label.c_str());
    ++totals.checks;
    if (!good) {
        ++totals.failures;
        std::fprintf(stderr, "FAIL %s\n", label.c_str());
    }
    return good;
}

qcow2::open_options memory_options(const memory_files *files, u64 cache_bytes) {
    qcow2::open_options options;
    options.inflate = &qcow2_host::inflate;
    options.cache_bytes = cache_bytes;
    if (files) {
        options.open_file = [files](const qcow2::file_request &request, std::string &opened, std::string &error)
            -> std::unique_ptr<qcow2::file_io> {
            const auto found = files->find(std::string(request.stored_name));
            if (found == files->end()) {
                error = "no such file";
                return nullptr;
            }
            opened = found->first;
            return make_fault_file(found->second);
        };
    }
    return options;
}

qcow2::open_options host_options(u64 cache_bytes) {
    qcow2::open_options options = qcow2_host::options();
    options.cache_bytes = cache_bytes;
    return options;
}

opened_image open_memory(std::vector<u8> bytes, const qcow2::open_options &options) {
    opened_image out;
    auto file = make_fault_file(std::move(bytes), &out.state);
    out.img = std::make_unique<qcow2::image>();
    if (!out.img->open(std::move(file), "memory.qcow2", options, out.error)) out.img.reset();
    return out;
}

opened_image open_path(const std::string &path, const qcow2::open_options &options) {
    opened_image out;
    auto file = qcow2_host::open_file(path, false, out.error);
    if (!file) return out;
    out.img = std::make_unique<qcow2::image>();
    if (!out.img->open(std::move(file), path, options, out.error)) out.img.reset();
    return out;
}

bool reads_match(qcow2::image &img, const std::vector<u8> &expected, u32 snapshot, const std::string &label) {
    const bool live = snapshot == ~0u;
    std::vector<u8> all(expected.size());
    const bool whole = live ? img.read(0, all) : img.read_snapshot(snapshot, 0, all);
    if (!check(whole, label + ": whole read (" + img.error() + ")")) return false;
    if (all != expected) {
        u64 at = 0;
        while (all[at] == expected[at]) ++at;
        return check(false, label + ": whole read differs first at " + std::to_string(at));
    }
    std::mt19937_64 random(expected.size());
    for (u32 n = 0; n < 40 && !expected.empty(); ++n) {
        const u64 offset = random() % expected.size();
        const u64 length = std::min<u64>(expected.size() - offset, 1 + random() % 70000);
        std::vector<u8> piece(length);
        const bool ok = live ? img.read(offset, piece) : img.read_snapshot(snapshot, offset, piece);
        if (!check(ok && std::equal(piece.begin(), piece.end(), expected.begin() + static_cast<std::ptrdiff_t>(offset)),
                   label + ": piece at " + std::to_string(offset) + "+" + std::to_string(length)))
            return false;
    }
    return true;
}

std::vector<u8> load_file(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<u8>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

bool save_file(const std::string &path, const std::vector<u8> &bytes) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return f.good();
}

std::string quote(const std::string &text) {
#if defined(_WIN32)
    return "\"" + text + "\"";
#else
    std::string out = "'";
    for (char c : text) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    return out + "'";
#endif
}

qemu_tools::qemu_tools(std::string directory) : work(std::move(directory)) {
    std::error_code ignored;
    std::filesystem::create_directories(work, ignored);
    log = path("qemu.log");
    if (FILE *f = std::fopen(log.c_str(), "wb")) std::fclose(f);
    available = run("qemu-img --version") && run("qemu-io --version");
}

std::string qemu_tools::path(const std::string &name) const {
    return (std::filesystem::path(work) / name).string();
}

bool qemu_tools::run(const std::string &command) const {
    if (FILE *f = std::fopen(log.c_str(), "ab")) {
        std::fprintf(f, "$ %s\n", command.c_str());
        std::fclose(f);
    }
    return std::system((command + " >>" + quote(log) + " 2>&1").c_str()) == 0;
}

bool qemu_tools::io(const std::string &image, const std::vector<std::string> &commands,
                    const std::string &options) const {
    std::string line = "qemu-io " + options;
    for (const std::string &c : commands) line += " -c " + quote(c);
    return run(line + " " + quote(image));
}

bool qemu_tools::convert_raw(const std::string &image, const std::string &snapshot, std::vector<u8> &out) const {
    const std::string raw = path("convert.raw");
    remove("convert.raw");
    std::string line = "qemu-img convert -O raw ";
    if (!snapshot.empty()) line += "-l " + quote("snapshot.name=" + snapshot) + " ";
    if (!run(line + quote(image) + " " + quote(raw))) return false;
    out = load_file(raw);
    remove("convert.raw");
    return true;
}

bool qemu_tools::check(const std::string &image, u64 &corruptions, u64 &leaks, u64 &check_errors) const {
    const std::string json = path("check.json");
    // qemu-img check exits 2 for corruptions and 3 for leaks; its JSON is written either way.
    if (std::system(("qemu-img check --output=json " + quote(image) + " >" + quote(json) + " 2>>" + quote(log)).c_str()) < 0)
        return false;
    const std::vector<u8> bytes = load_file(json);
    remove("check.json");
    const std::string text(bytes.begin(), bytes.end());
    if (text.find("\"check-errors\"") == std::string::npos) return false;
    const auto field = [&](const char *name) -> u64 {
        const std::string key = std::string("\"") + name + "\": ";
        const u64 at = text.find(key);
        return at == std::string::npos ? 0 : std::strtoull(text.c_str() + at + key.size(), nullptr, 10);
    };
    corruptions = field("corruptions");
    leaks = field("leaks");
    check_errors = field("check-errors");
    return true;
}

void qemu_tools::remove(const std::string &name) const {
    std::error_code ignored;
    std::filesystem::remove(path(name), ignored);
}

} // namespace qcow2_test
