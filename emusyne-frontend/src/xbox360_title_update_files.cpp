#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <thread>

#ifndef _WIN32
#include <csignal>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
#endif

#include "disc_image.h"
#include "xbox360_title_update_files.h"

namespace fs = std::filesystem;

namespace xbox360_title_update_files {

namespace {

bool fail(std::string &error, std::string why) {
    error = std::move(why);
    return false;
}

int seek(std::FILE *f, u64 at) {
#ifdef _WIN32
    return _fseeki64(f, static_cast<__int64>(at), SEEK_SET);
#else
    return fseeko(f, static_cast<off_t>(at), SEEK_SET);
#endif
}

std::string hex_digest(const sha1::digest &d) {
    static const char digits[] = "0123456789ABCDEF";
    std::string out;
    for (const u8 b : d) out += digits[b >> 4], out += digits[b & 15];
    return out;
}

std::string hex8(u32 v) {
    char text[16];
    std::snprintf(text, sizeof text, "%08X", v);
    return text;
}

// A file on the host read through xbox360_content's reader.
struct host_file {
    std::FILE *f{};
    u64 bytes{};
    ~host_file() {
        if (f) std::fclose(f);
    }
    bool open(const fs::path &path) {
        f = std::fopen(path.string().c_str(), "rb");
        std::error_code ec;
        bytes = f ? fs::file_size(path, ec) : 0;
        return f && !ec;
    }
    xbox360_content::reader reader() {
        return [this](u64 offset, std::span<u8> out) {
            return offset <= bytes && out.size() <= bytes - offset && !seek(f, offset) &&
                   std::fread(out.data(), 1, out.size(), f) == out.size();
        };
    }
};

xbox360_content::reader memory_reader(const std::vector<u8> &bytes) {
    return [&bytes](u64 offset, std::span<u8> out) {
        if (offset > bytes.size() || out.size() > bytes.size() - offset) return false;
        std::memcpy(out.data(), bytes.data() + offset, out.size());
        return true;
    };
}

// A small JSON reader: XboxUnity's listing is all it reads.
struct json {
    enum kind_t { null_v, bool_v, number_v, string_v, array_v, object_v } kind{null_v};
    std::string text; // a string's, or a number's digits
    std::vector<json> items;              // an array's
    std::vector<std::string> keys;        // an object's, with its values in items

    [[nodiscard]] const json *get(std::string_view key) const {
        for (size_t i = 0; i < keys.size() && i < items.size(); ++i)
            if (keys[i] == key) return &items[i];
        return nullptr;
    }
    // A member as text: a string's own, a number's digits.
    [[nodiscard]] std::string str(std::string_view key) const {
        const json *v = get(key);
        return v && (v->kind == string_v || v->kind == number_v) ? v->text : std::string();
    }
};

struct json_parser {
    const std::string &s;
    size_t at{};
    u32 depth{};

    void space() {
        while (at < s.size() && (s[at] == ' ' || s[at] == '\t' || s[at] == '\n' || s[at] == '\r')) ++at;
    }
    bool literal(const char *word) {
        const size_t n = std::strlen(word);
        if (s.compare(at, n, word)) return false;
        at += n;
        return true;
    }
    bool string(std::string &out) {
        if (at >= s.size() || s[at] != '"') return false;
        ++at;
        while (at < s.size() && s[at] != '"') {
            char c = s[at++];
            if (c != '\\') {
                out += c;
                continue;
            }
            if (at >= s.size()) return false;
            c = s[at++];
            switch (c) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'u': {
                if (at + 4 > s.size()) return false;
                const u32 code = static_cast<u32>(std::strtoul(s.substr(at, 4).c_str(), nullptr, 16));
                at += 4;
                if (code < 0x80) {
                    out += static_cast<char>(code);
                } else if (code < 0x800) {
                    out += static_cast<char>(0xC0 | code >> 6);
                    out += static_cast<char>(0x80 | (code & 0x3F));
                } else {
                    out += static_cast<char>(0xE0 | code >> 12);
                    out += static_cast<char>(0x80 | (code >> 6 & 0x3F));
                    out += static_cast<char>(0x80 | (code & 0x3F));
                }
                break;
            }
            default: out += c;
            }
        }
        if (at >= s.size()) return false;
        ++at;
        return true;
    }
    bool value(json &out) {
        if (++depth > 32) return false;
        space();
        if (at >= s.size()) return false;
        const char c = s[at];
        bool ok = true;
        if (c == '{') {
            out.kind = json::object_v;
            ++at;
            space();
            if (at < s.size() && s[at] == '}') {
                ++at;
            } else {
                for (;;) {
                    std::string key;
                    json v;
                    space();
                    if (!string(key)) return false;
                    space();
                    if (at >= s.size() || s[at++] != ':' || !value(v)) return false;
                    out.keys.push_back(std::move(key));
                    out.items.push_back(std::move(v));
                    space();
                    if (at < s.size() && s[at] == ',') {
                        ++at;
                        continue;
                    }
                    if (at < s.size() && s[at] == '}') {
                        ++at;
                        break;
                    }
                    return false;
                }
            }
        } else if (c == '[') {
            out.kind = json::array_v;
            ++at;
            space();
            if (at < s.size() && s[at] == ']') {
                ++at;
            } else {
                for (;;) {
                    json v;
                    if (!value(v)) return false;
                    out.items.push_back(std::move(v));
                    space();
                    if (at < s.size() && s[at] == ',') {
                        ++at;
                        continue;
                    }
                    if (at < s.size() && s[at] == ']') {
                        ++at;
                        break;
                    }
                    return false;
                }
            }
        } else if (c == '"') {
            out.kind = json::string_v;
            ok = string(out.text);
        } else if (literal("true") || literal("false")) {
            out.kind = json::bool_v;
        } else if (literal("null")) {
            out.kind = json::null_v;
        } else {
            out.kind = json::number_v;
            const size_t start = at;
            while (at < s.size() && std::strchr("+-0123456789.eE", s[at])) ++at;
            out.text = s.substr(start, at - start);
            ok = at > start;
        }
        --depth;
        return ok;
    }
};

bool offer_from(const json &u, u32 media_id, xboxunity::offer &out) {
    if (u.kind != json::object_v) return false;
    out = {};
    out.media_id = media_id;
    out.id = u.str("TitleUpdateID");
    out.number = static_cast<u32>(std::strtoul(u.str("Version").c_str(), nullptr, 10));
    out.base_version = u.str("BaseVersion");
    out.kib = std::strtoull(u.str("Size").c_str(), nullptr, 10);
    out.content_id = u.str("hash");
    std::transform(out.content_id.begin(), out.content_id.end(), out.content_id.begin(),
                   [](char c) { return static_cast<char>(std::toupper(static_cast<u8>(c))); });
    out.uploaded = u.str("UploadDate").substr(0, 10);
    out.name = u.str("Name");
    // Only digits in an ID that goes into a URL.
    return !out.id.empty() && std::all_of(out.id.begin(), out.id.end(), [](char c) { return c >= '0' && c <= '9'; });
}

} // namespace

raw_file_io::~raw_file_io() {
    if (file) std::fclose(file);
}

bool raw_file_io::open(const std::string &path, bool writable, std::string &error) {
    file = std::fopen(path.c_str(), writable ? "r+b" : "rb");
    if (!file) return fail(error, std::string("it could not be opened") + (writable ? " to write" : ""));
    std::error_code ec;
    bytes = fs::file_size(path, ec);
    can_write = writable;
    if (ec) return fail(error, "its size could not be read");
    return true;
}

bool raw_file_io::read(u64 offset, std::span<u8> out) {
    return file && offset <= bytes && out.size() <= bytes - offset && !seek(file, offset) &&
           std::fread(out.data(), 1, out.size(), file) == out.size();
}

bool raw_file_io::write(u64 offset, std::span<const u8> in) {
    return file && can_write && offset <= bytes && in.size() <= bytes - offset && !seek(file, offset) &&
           std::fwrite(in.data(), 1, in.size(), file) == in.size();
}

bool raw_file_io::flush() { return file && !std::fflush(file); }

std::unique_ptr<opened_drive> open_drive(const std::string &path, bool writable, std::string &error) {
    auto drive = std::make_unique<opened_drive>();
    if (!drive->io.open(path, writable, error)) return nullptr;
    if (!drive->data.open_xbox360_partition(drive->io, "data")) {
        error = drive->data.error();
        return nullptr;
    }
    return drive;
}

bool close_drive(opened_drive &drive, std::string &error) {
    if (!drive.io.writable()) return true;
    if (!drive.data.flush() || !drive.io.flush()) return fail(error, drive.data.error().empty() ? "the image could not be written" : drive.data.error());
    return true;
}

bool disc_title(const std::string &path, xbox360_content::execution &out, std::string &error) {
    const std::unique_ptr<disc_image> image = open_disc_image(path.c_str(), error);
    if (!image) return false;
    for (const u64 sectors : {u64(0), u64(16640), u64(129824)}) {
        const u64 partition = sectors * 2048;
        u8 magic[20];
        if (partition + 33 * 2048 > image->size() || !image->read(partition + 32 * 2048, magic, sizeof magic) ||
            std::memcmp(magic, "MICROSOFT*XBOX*MEDIA", 20))
            continue;
        const disc_image *img = image.get();
        return xbox360_content::read_disc_title(
            [img, partition](u64 offset, std::span<u8> o) { return img->read(partition + offset, o.data(), o.size()); },
            image->size() - partition, out, error);
    }
    return fail(error, "no Xbox 360 game partition on it");
}

bool read_title_update(const std::string &path, std::vector<u8> &bytes, xbox360_content::title_update &out,
                       std::string &error) {
    std::error_code ec;
    const u64 size = fs::file_size(path, ec);
    if (ec) return fail(error, "it could not be read");
    if (size > 0x80000000ull) return fail(error, "larger than a title update can be");
    std::ifstream in(path, std::ios::binary);
    bytes.resize(size);
    if (!in.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(size))) return fail(error, "it could not be read");
    xbox360_content::package p;
    return p.open(memory_reader(bytes), bytes.size(), error) && p.verify(error) &&
           xbox360_content::describe_title_update(p, bytes.size(), fs::path(path).filename().string(), out, error);
}

std::string library_folder(const std::string &base) { return (fs::path(base) / "title updates" / "xbox360").string(); }

bool list_library(const std::string &folder, std::vector<library_update> &out, std::vector<std::string> &skipped) {
    out.clear();
    skipped.clear();
    std::error_code ec;
    if (!fs::is_directory(folder, ec)) return true;
    for (fs::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (it.depth() > 2) {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec) || it->path().filename().string().starts_with(".")) continue;
        host_file f;
        xbox360_content::package p;
        library_update u;
        std::string why;
        if (!f.open(it->path()) || !p.open(f.reader(), f.bytes, why) ||
            !xbox360_content::describe_title_update(p, f.bytes, it->path().filename().string(), u.update, why)) {
            skipped.push_back(it->path().string() + ": " + (why.empty() ? "it could not be read" : why));
            continue;
        }
        u.path = it->path().string();
        out.push_back(std::move(u));
    }
    std::sort(out.begin(), out.end(), [](const library_update &a, const library_update &b) {
        return a.update.title_id != b.update.title_id ? a.update.title_id < b.update.title_id
                                                      : a.update.target_version > b.update.target_version;
    });
    return true;
}

bool add_to_library(const std::string &folder, const std::vector<u8> &bytes, const std::string &file_name,
                    library_update &out, std::string &error) {
    if (!fatx::valid_name(file_name)) return fail(error, "\"" + file_name + "\" is not a name the 360's drive takes");
    xbox360_content::package p;
    if (!p.open(memory_reader(bytes), bytes.size(), error) || !p.verify(error) ||
        !xbox360_content::describe_title_update(p, bytes.size(), file_name, out.update, error))
        return false;
    const fs::path dir = fs::path(folder) / hex8(out.update.title_id) / hex_digest(out.update.content_id);
    const fs::path target = dir / file_name;
    std::error_code ec;
    out.path = target.string();
    if (fs::exists(target, ec) && fs::file_size(target, ec) == bytes.size()) return true;
    fs::create_directories(dir, ec);
    if (ec) return fail(error, dir.string() + " could not be made");
    const fs::path partial = dir / (file_name + ".partial");
    {
        std::ofstream o(partial, std::ios::binary | std::ios::trunc);
        if (!o.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            return fail(error, partial.string() + " could not be written");
    }
    fs::rename(partial, target, ec);
    if (ec) return fail(error, target.string() + " could not be written");
    return true;
}

bool remove_from_library(const library_update &u, std::string &error) {
    std::error_code ec;
    const fs::path file = u.path, dir = file.parent_path();
    fs::remove(file, ec);
    if (ec) return fail(error, file.string() + " could not be removed");
    if (fs::is_empty(dir, ec)) fs::remove(dir, ec);
    if (fs::is_empty(dir.parent_path(), ec)) fs::remove(dir.parent_path(), ec);
    return true;
}

namespace xboxunity {

std::string list_url(u32 title_id) { return "https://xboxunity.net/Resources/Lib/TitleUpdateInfo.php?titleid=" + hex8(title_id); }

std::string download_url(const std::string &update_id) {
    return "https://xboxunity.net/Resources/Lib/TitleUpdate.php?tuid=" + update_id;
}

bool parse_listing(const std::string &text, std::vector<offer> &out, std::string &error) {
    out.clear();
    json root;
    json_parser parser{text};
    if (text.find_first_not_of(" \t\r\n") == std::string::npos) return true; // nothing listed
    if (!parser.value(root) || root.kind != json::object_v) return fail(error, "XboxUnity's answer is not the JSON it gives");
    const std::string type = root.str("Type");
    if (type == "1") {
        const json *medias = root.get("MediaIDS");
        if (!medias || medias->kind != json::array_v) return true;
        for (const json &m : medias->items) {
            const u32 media = static_cast<u32>(std::strtoul(m.str("MediaID").c_str(), nullptr, 16));
            if (const json *updates = m.get("Updates"); updates && updates->kind == json::array_v)
                for (const json &u : updates->items)
                    if (offer o; offer_from(u, media, o)) out.push_back(std::move(o));
        }
    } else if (type == "2") {
        const json *updates = root.get("Updates");
        if (updates && updates->kind == json::array_v)
            for (const json &u : updates->items)
                if (offer o; offer_from(u, static_cast<u32>(std::strtoul(u.str("MediaID").c_str(), nullptr, 16)), o))
                    out.push_back(std::move(o));
    } else if (!type.empty() || root.get("MediaIDS") || root.get("Updates")) {
        return fail(error, "XboxUnity answered in a shape not known here (Type " + type + ")");
    }
    std::stable_sort(out.begin(), out.end(), [](const offer &a, const offer &b) {
        return a.media_id != b.media_id ? a.media_id < b.media_id : a.number > b.number;
    });
    return true;
}

bool fetch(const std::string &url, const std::string &path, const std::string &headers_path,
           const std::atomic<bool> *cancel, std::string &error) {
    std::vector<std::string> args{"curl", "-fsSL", "--retry", "2", "--connect-timeout", "15", "-A", "emusyne",
                                  "-e", "https://xboxunity.net/", "-o", path};
    if (!headers_path.empty()) args.insert(args.end(), {"-D", headers_path});
    args.push_back(url);
#ifndef _WIN32
    std::vector<char *> argv;
    for (std::string &a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid_t pid = 0;
    if (posix_spawnp(&pid, "curl", nullptr, nullptr, argv.data(), environ)) return fail(error, "curl could not be started");
    int status = 0;
    for (;;) {
        const pid_t done = waitpid(pid, &status, WNOHANG);
        if (done == pid) break;
        if (done < 0) return fail(error, "curl was lost");
        if (cancel && cancel->load()) {
            kill(pid, SIGTERM);
            waitpid(pid, &status, 0);
            return fail(error, "cancelled");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        return fail(error, "the download failed (curl " + std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1) + ")");
#else
    std::string command;
    for (const std::string &a : args) command += "\"" + a + "\" ";
    if (std::system(command.c_str())) return fail(error, "the download failed (network error, or curl is missing)");
    if (cancel && cancel->load()) return fail(error, "cancelled");
#endif
    return true;
}

std::string file_name_from_headers(const std::string &headers_path) {
    std::ifstream in(headers_path);
    std::string line, name;
    while (std::getline(in, line)) {
        std::string lower = line;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<u8>(c))); });
        if (!lower.starts_with("content-disposition:")) continue;
        const size_t at = lower.find("filename=");
        if (at == std::string::npos) continue;
        name = line.substr(at + 9);
        while (!name.empty() && (name.back() == '\r' || name.back() == ' ' || name.back() == ';')) name.pop_back();
        if (name.size() >= 2 && name.front() == '"' && name.back() == '"') name = name.substr(1, name.size() - 2);
        name = fs::path(name).filename().string();
    }
    return fatx::valid_name(name) ? name : std::string();
}

} // namespace xboxunity

} // namespace xbox360_title_update_files
