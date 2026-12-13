#include "xbox_patches.h"

#include <cstdio>
#include <fstream>
#include <sstream>

#include "helpers/xbe_patch.h"

namespace xbox_patches {
namespace fs = std::filesystem;

namespace {
constexpr const char *index_name = "patches.txt";

std::vector<entry> read_index(const fs::path &folder) {
    std::vector<entry> out;
    std::ifstream in(folder / index_name);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::istringstream words(line);
        std::string on, aspect;
        if (!(words >> on >> aspect)) continue;
        std::string name;
        std::getline(words, name);
        const size_t start = name.find_first_not_of(' ');
        if (start == std::string::npos) continue;
        out.push_back({name.substr(start), on == "on", aspect == "16:9"});
    }
    return out;
}

fs::path utf8(const std::string &s) { return fs::path(std::u8string(s.begin(), s.end())); }

std::vector<u8> read_file(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
} // namespace

fs::path store::folder(u32 title_id, const std::string &xbe_sha1) const {
    char id[9];
    std::snprintf(id, sizeof id, "%08X", title_id);
    return root / id / xbe_sha1;
}

std::vector<entry> store::list(u32 title_id, const std::string &xbe_sha1) const {
    const fs::path f = folder(title_id, xbe_sha1);
    std::vector<entry> out;
    std::error_code ec;
    for (entry &e : read_index(f))
        if (fs::is_regular_file(f / utf8(e.file), ec)) out.push_back(std::move(e));
    return out;
}

bool store::write(const fs::path &f, const std::vector<entry> &entries) const {
    std::error_code ec;
    fs::create_directories(f, ec);
    const fs::path temp = f / (std::string(index_name) + ".new");
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        for (const entry &e : entries) out << (e.on ? "on" : "off") << ' ' << (e.widescreen ? "16:9" : "4:3") << ' ' << e.file << '\n';
        if (!out) return false;
    }
    fs::rename(temp, f / index_name, ec);
    return !ec;
}

bool store::add(u32 title_id, const std::string &xbe_sha1, const fs::path &file, std::string &error) const {
    const std::vector<u8> bytes = read_file(file);
    if (bytes.empty()) {
        error = "The file cannot be read.";
        return false;
    }
    if (xbe_patch::kind_of(bytes) == xbe_patch::kind::unknown) {
        error = "This is neither an IPS nor a BPS patch.";
        return false;
    }
    const fs::path f = folder(title_id, xbe_sha1);
    std::error_code ec;
    fs::create_directories(f, ec);
    const std::u8string u8 = file.filename().u8string();
    const std::string name = u8.empty() ? "patch" : std::string(u8.begin(), u8.end());
    fs::copy_file(file, f / utf8(name), fs::copy_options::overwrite_existing, ec);
    if (ec) {
        error = "The file cannot be copied: " + ec.message();
        return false;
    }
    std::vector<entry> entries = list(title_id, xbe_sha1);
    std::erase_if(entries, [&](const entry &e) { return e.file == name; });
    entries.push_back({name, true, xbe_patch::name_says_widescreen(name)});
    if (!write(f, entries)) {
        error = "The patch list cannot be written.";
        return false;
    }
    return true;
}

bool store::remove(u32 title_id, const std::string &xbe_sha1, const std::string &file, std::string &error) const {
    const fs::path f = folder(title_id, xbe_sha1);
    std::vector<entry> entries = list(title_id, xbe_sha1);
    std::erase_if(entries, [&](const entry &e) { return e.file == file; });
    std::error_code ec;
    fs::remove(f / utf8(file), ec);
    if (!write(f, entries)) {
        error = "The patch list cannot be written.";
        return false;
    }
    return true;
}

bool store::set_on(u32 title_id, const std::string &xbe_sha1, const std::string &file, bool on) const {
    std::vector<entry> entries = list(title_id, xbe_sha1);
    for (entry &e : entries)
        if (e.file == file) e.on = on;
    return write(folder(title_id, xbe_sha1), entries);
}

bool store::set_widescreen(u32 title_id, const std::string &xbe_sha1, const std::string &file, bool widescreen) const {
    std::vector<entry> entries = list(title_id, xbe_sha1);
    for (entry &e : entries)
        if (e.file == file) e.widescreen = widescreen;
    return write(folder(title_id, xbe_sha1), entries);
}

std::vector<XBOX::user_patch> store::enabled(u32 title_id, const std::string &xbe_sha1) const {
    std::vector<XBOX::user_patch> out;
    const fs::path f = folder(title_id, xbe_sha1);
    for (const entry &e : list(title_id, xbe_sha1)) {
        if (!e.on) continue;
        XBOX::user_patch p;
        p.name = e.file;
        p.bytes = read_file(f / utf8(e.file));
        p.widescreen = e.widescreen;
        if (!p.bytes.empty()) out.push_back(std::move(p));
    }
    return out;
}

std::function<std::vector<XBOX::user_patch>(u32, const std::string &)> store::provider() const {
    return [copy = *this](u32 title_id, const std::string &xbe_sha1) { return copy.enabled(title_id, xbe_sha1); };
}

} // namespace xbox_patches
