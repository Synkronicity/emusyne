#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
#endif

#include "emusyne_build_config.h"
#include "disc_image.h"
#include "game_content.h"
#include "qcow2_host.h"
#include "xbox360_game_content.h"
#include "zip_entry.h"
#if EMUSYNE_HAS_CORE(xbox360)
#include "system/xbox360/xbox360_hdd.h"
#endif

namespace fs = std::filesystem;

namespace xbox360_game_content {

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

bool raw_file_io::open(const std::string &path, bool writable, std::string &error, u64 offset, u64 length) {
    file = std::fopen(path.c_str(), writable ? "r+b" : "rb");
    if (!file) return fail(error, std::string("it could not be opened") + (writable ? " to write" : ""));
    std::error_code ec;
    const u64 whole = fs::file_size(path, ec);
    can_write = writable;
    if (ec) return fail(error, "its size could not be read");
    if (offset > whole || (length && length > whole - offset)) return fail(error, "the drive's place in the file is past its end");
    base = offset;
    bytes = length ? length : whole - offset;
    return true;
}

bool raw_file_io::read(u64 offset, std::span<u8> out) {
    return file && offset <= bytes && out.size() <= bytes - offset && !seek(file, base + offset) &&
           std::fread(out.data(), 1, out.size(), file) == out.size();
}

bool raw_file_io::write(u64 offset, std::span<const u8> in) {
    return file && can_write && offset <= bytes && in.size() <= bytes - offset && !seek(file, base + offset) &&
           std::fwrite(in.data(), 1, in.size(), file) == in.size();
}

bool raw_file_io::flush() { return file && !std::fflush(file); }

// Its data partition open, or null with why not.
static std::unique_ptr<opened_drive> with_data(std::unique_ptr<opened_drive> drive, std::string &error) {
    if (!drive || drive->data.open_xbox360_partition(*drive->io, "data")) return drive;
    error = drive->data.error();
    return nullptr;
}

std::unique_ptr<opened_drive> open_image(const std::string &path, bool writable, std::string &error, u64 offset, u64 length) {
    auto drive = std::make_unique<opened_drive>();
    auto raw = std::make_unique<raw_file_io>();
    if (!raw->open(path, writable, error, offset, length)) return nullptr;
    u8 magic[4]{};
    if (offset || length || !raw->read(0, magic) || std::memcmp(magic, "QFI\xfb", sizeof magic)) {
        drive->raw = raw.get();
        drive->io = std::move(raw);
        return drive;
    }
    raw.reset();
    std::string note;
    bool in_use = false;
    drive->image = qcow2_host::open_disk(path, writable, note, error, in_use);
    if (!drive->image) return nullptr;
    if (writable && !drive->image->writable()) {
        error = "it cannot be written (" + note + ")";
        return nullptr;
    }
    drive->io = std::make_unique<fatx::qcow2_io>(*drive->image);
    return drive;
}

std::unique_ptr<opened_drive> open_drive(const std::string &path, bool writable, std::string &error, u64 offset, u64 length) {
    return with_data(open_image(path, writable, error, offset, length), error);
}

std::unique_ptr<opened_drive> open_drive(const disc_reader &reader, std::shared_ptr<void> owner, std::string &error) {
    auto drive = std::make_unique<opened_drive>();
    drive->owner = std::move(owner);
    drive->reader = reader;
    drive->io = std::make_unique<fatx::reader_io>(reader);
    return with_data(std::move(drive), error);
}

bool close_drive(opened_drive &drive, std::string &error) {
    if (!drive.io->writable()) return true;
    if (!drive.data.flush()) return fail(error, drive.data.error());
    if (drive.raw && !drive.raw->flush()) return fail(error, "the image could not be written");
    if (drive.image && !drive.image->flush()) return fail(error, drive.image->error());
    if (drive.reader.flush && !drive.reader.flush(drive.reader.ctx)) return fail(error, "the drive could not be flushed");
    return true;
}

bool close_and_shrink(opened_drive &drive, std::string &error) {
    if (drive.io->writable() && ((drive.image && drive.image->writable()) || drive.reader.discard)) {
        if (!drive.data.flush()) return fail(error, drive.data.error());
        std::vector<std::pair<u64, u64>> ranges;
        if (!drive.data.free_ranges(ranges)) return fail(error, drive.data.error());
        for (const auto &[offset, bytes] : ranges)
            if (!(drive.image ? drive.image->discard(offset, bytes) : drive.reader.discard(drive.reader.ctx, offset, bytes)))
                return fail(error, drive.image ? drive.image->error() : std::string("the drive's free space could not be given back"));
    }
    return close_drive(drive, error);
}

bool summarize_drive(opened_drive &drive, drive_summary &out, std::string &error) {
    out = {};
    out.bytes = drive.io->size();
    std::vector<xbox360_content::installed_content> all;
    std::vector<std::string> skipped;
    if (!xbox360_content::list_content(drive.data, all, skipped, error)) return false;
    for (xbox360_content::installed_content &c : all) {
        if (c.info.title()) out.titles.push_back(std::move(c));
        else ++out.other_content;
    }
    const auto folded = [](std::string name) {
        for (char &c : name) c = static_cast<char>(std::tolower(static_cast<u8>(c)));
        return name;
    };
    std::sort(out.titles.begin(), out.titles.end(), [&](const auto &a, const auto &b) {
        return folded(a.info.display_name) < folded(b.info.display_name);
    });
    out.free_bytes = u64{drive.data.free_clusters()} * drive.data.cluster_bytes();
    return true;
}

u64 drive_image_bytes(const std::string &path) {
    host_file f;
    u8 head[32];
    if (!f.open(path) || !f.reader()(0, head) || std::memcmp(head, "QFI\xfb", 4)) return 0;
    u64 bytes = 0; // (big-endian, at 24)
    for (u32 i = 24; i < 32; ++i) bytes = bytes << 8 | head[i];
    return bytes;
}

// The empty volumes on a drive that has none yet: what the console's start makes of a blank image (XBOX360::hdd).
static bool prepare_blank(opened_drive &drive, std::string &error) {
#if EMUSYNE_HAS_CORE(xbox360)
    fatx::block_io &io = *drive.io;
    const XBOX360::hdd::drive_io through{
        [&io](u64 offset, u8 *out, u64 bytes) { return io.read(offset, {out, static_cast<size_t>(bytes)}); },
        [&io](u64 offset, const u8 *in, u64 bytes) { return io.write(offset, {in, static_cast<size_t>(bytes)}); }};
    const u32 wanted = XBOX360::hdd::PREPARED_SECURITY | XBOX360::hdd::PREPARED_COMPAT | XBOX360::hdd::PREPARED_DATA;
    if ((XBOX360::hdd::prepare_drive(through, io.size(), static_cast<u32>(std::time(nullptr))) & wanted) == wanted) return true;
    return fail(error, "its empty volumes could not be written");
#else
    (void)drive;
    return fail(error, "this build has no Xbox 360");
#endif
}

bool create_drive(const std::string &path, u64 bytes, std::string &error) {
    if (!qcow2_host::create_disk(path, bytes, {}, error)) return false;
    const std::unique_ptr<opened_drive> drive = open_image(path, true, error);
    if (drive && prepare_blank(*drive, error) && (!drive->image || drive->image->flush() || fail(error, drive->image->error())))
        return true;
    std::error_code ec; // (made here a moment ago, with nothing on it)
    fs::remove(path, ec);
    return false;
}

std::unique_ptr<opened_drive> open_drive_for_titles(const std::string &path, bool writable, std::string &error, u64 offset, u64 length) {
    if (std::unique_ptr<opened_drive> drive = open_drive(path, writable, error, offset, length)) return drive;
    // A drive made and never started from: blank to its security sector.
    std::unique_ptr<opened_drive> drive = open_image(path, false, error, offset, length);
    std::vector<u8> sector(0x200);
    if (!drive || !drive->io->read(0x2000, sector) || std::any_of(sector.begin(), sector.end(), [](u8 b) { return b != 0; })) {
        if (drive) error = "it is not an Xbox 360 hard drive, or it is damaged";
        return nullptr;
    }
    drive.reset();
    drive = open_image(path, true, error, offset, length);
    if (!drive || !prepare_blank(*drive, error)) return nullptr;
    return with_data(std::move(drive), error);
}

namespace {
// A title's package where it lies: a file of its own, or a file in a zip, whatever folders it has there. Of several titles in
// one zip the first.
struct title_source {
    host_file own;
    zip_entry::file packed;
    bool zipped{};
    std::string name; // the package's own
    u64 bytes{};
    std::vector<u8> head;
    xbox360_content::package_header header;

    bool open(const std::string &path) {
        const fs::path file(path);
        std::string ext = file.extension().string();
        for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<u8>(c)));
        zipped = ext == ".zip";
        if (!zipped) {
            std::error_code ec;
            name = file.filename().string();
            bytes = fs::file_size(file, ec);
            return !ec && could_be(bytes) && own.open(file) && is_title();
        }
        std::vector<zip_entry::listed> files;
        if (!zip_entry::list(path, files)) return false;
        for (const zip_entry::listed &f : files) {
            if (!could_be(f.bytes) || !packed.open(path, f.index)) continue;
            name = f.path.substr(f.path.rfind('/') + 1);
            bytes = f.bytes;
            if (is_title()) return true;
        }
        return false;
    }
    xbox360_content::reader reader() {
        if (!zipped) return own.reader();
        return [this](u64 offset, std::span<u8> out) { return packed.read(offset, out); };
    }

private:
    // (Whole 4 KiB blocks: told before anything is read, so that a scan of a large folder opens few files.)
    static bool could_be(u64 size) { return size % 0x1000 == 0 && size >= 0xC000; }
    bool is_title() {
        head.assign(xbox360_content::PACKAGE_HEADER_BYTES, 0);
        const xbox360_content::reader read = reader();
        std::string why;
        return read(0, {head.data(), 4}) &&
               (!std::memcmp(head.data(), "LIVE", 4) || !std::memcmp(head.data(), "PIRS", 4) || !std::memcmp(head.data(), "CON ", 4)) &&
               read(0, head) && xbox360_content::read_package_header(head, header, why) && xbox360_content::is_title_type(header.content_type);
    }
};
} // namespace

xbox360_content::install_result install_title_package(opened_drive &drive, const std::string &drive_path, const std::string &package_path,
                                                      const xbox360_content::install_progress &tell,
                                                      xbox360_content::installed_title &out, std::string &error) {
    title_source f;
    if (!f.open(package_path)) {
        error = "its file could not be read, or is no arcade game or demo";
        return xbox360_content::install_result::failed;
    }
    // The image's file grows by what is copied into it, and the computer needs some room besides.
    if (!drive.raw && !drive_path.empty()) {
        constexpr u64 MARGIN = u64{64} << 20;
        std::error_code ec;
        if (const fs::space_info space = fs::space(fs::path(drive_path).parent_path(), ec); !ec && space.available < f.bytes + MARGIN) {
            error = "this computer has " + std::to_string(space.available >> 20) + " MB free where the hard drive's file is, and it needs " +
                    std::to_string((f.bytes + MARGIN) >> 20) + " MB";
            return xbox360_content::install_result::failed;
        }
    }
    return xbox360_content::install_title(drive.data, f.reader(), f.bytes, f.name, now_stamps(), tell, out, error);
}

bool read_title_package(const std::string &path, title_package &out) {
    title_source f;
    if (!f.open(path)) return false;
    const xbox360_content::package_header &h = f.header;
    out = {h.title_id, h.content_type, h.display_name.empty() ? h.title_name : h.display_name, h.magic == "CON ", h.licenses, f.name, f.bytes};
    return true;
}

bool add_title_package(multi_file_set &files, const std::string &path) {
    title_source f;
    if (!f.open(path)) return false;
    const fs::path file(path);
    const std::string folder = file.parent_path().empty() ? std::string(".") : file.parent_path().string();
    files.clear();
    if (f.zipped) files.add_from_buf(f.name.c_str(), folder.c_str(), f.head.data(), f.head.size());
    else files.add_reference(f.name.c_str(), folder.c_str());
    return files.files.size() == 1 && files.files.front().reference_only != f.zipped;
}

bool disc_title(const std::string &path, xbox360_content::execution &out, std::string &error) {
    if (title_source f; f.open(path)) {
        xbox360_content::package p;
        if (!p.open(f.reader(), f.bytes, error)) return false;
        const xbox360_content::package_file *const xex = p.find("default.xex");
        if (!xex) return fail(error, "the package has no default.xex");
        std::vector<u8> head;
        return p.read_file(*xex, head, error, 0x10000) && xbox360_content::read_execution(head, out, error);
    }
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

bool read_package(const std::string &path, std::vector<u8> &bytes, xbox360_content::content_info &out, std::string &error) {
    std::error_code ec;
    const u64 size = fs::file_size(path, ec);
    if (ec) return fail(error, "it could not be read");
    if (size > 0xFFFFFFFFull) return fail(error, "larger than the 360's drive holds in a file");
    std::ifstream in(path, std::ios::binary);
    bytes.resize(size);
    if (!in.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(size))) return fail(error, "it could not be read");
    xbox360_content::package p;
    return p.open(memory_reader(bytes), bytes.size(), error) && p.verify(error) &&
           xbox360_content::describe_content(p, bytes.size(), fs::path(path).filename().string(), out, error);
}

static constexpr char title_not_content[] = "a game, not a game's update or DLC: it belongs in a games folder";

bool list_library(const std::string &root, std::vector<library_item> &out, std::vector<std::string> &skipped) {
    out.clear();
    skipped.clear();
    std::error_code ec;
    if (!fs::is_directory(root, ec)) return true;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.starts_with(".")) {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }
        if (it.depth() >= 4) it.disable_recursion_pending();
        if (!it->is_regular_file(ec) || name == game_content::choices_file) continue;
        host_file f;
        u8 magic[4]{};
        if (!f.open(it->path()) || f.bytes < xbox360_content::PACKAGE_HEADER_BYTES || !f.reader()(0, magic) ||
            (std::memcmp(magic, "CON ", 4) && std::memcmp(magic, "LIVE", 4) && std::memcmp(magic, "PIRS", 4)))
            continue; // not a 360 package: another console's, or notes
        xbox360_content::package p;
        library_item item;
        std::string why;
        if (!p.open(f.reader(), f.bytes, why) || !xbox360_content::describe_content(p, f.bytes, name, item.info, why)) {
            skipped.push_back(it->path().string() + ": " + why);
            continue;
        }
        if (item.info.title()) {
            skipped.push_back(it->path().string() + ": " + title_not_content);
            continue;
        }
        item.path = it->path().string();
        out.push_back(std::move(item));
    }
    // Each title's folder: the deepest holding all of its files.
    std::map<u32, std::vector<std::string>> files;
    for (const library_item &item : out) files[item.info.title_id].push_back(item.path);
    for (library_item &item : out) item.game_folder = game_content::common_folder(root, files[item.info.title_id]);
    std::sort(out.begin(), out.end(), [](const library_item &a, const library_item &b) {
        if (a.info.title_id != b.info.title_id) return a.info.title_id < b.info.title_id;
        if (a.info.content_type != b.info.content_type) return a.info.content_type > b.info.content_type; // updates first
        if (a.info.target_version != b.info.target_version) return a.info.target_version > b.info.target_version;
        return a.info.file_name < b.info.file_name;
    });
    return true;
}

std::string game_folder_for(const std::string &root, const std::vector<library_item> &items, u32 title_id,
                            const std::string &title_name) {
    for (const library_item &item : items)
        if (item.info.title_id == title_id && item.game_folder != fs::path(root).string()) return item.game_folder;
    return (fs::path(root) / game_content::folder_name(title_name, title_id)).string();
}

bool add_to_library(const std::string &root, const std::vector<u8> &bytes, const std::string &file_name, library_item &out,
                    std::string &error) {
    if (!fatx::valid_name(file_name)) return fail(error, "\"" + file_name + "\" is not a name the 360's drive takes");
    xbox360_content::package p;
    if (!p.open(memory_reader(bytes), bytes.size(), error) || !p.verify(error) ||
        !xbox360_content::describe_content(p, bytes.size(), file_name, out.info, error))
        return false;
    if (out.info.title()) return fail(error, title_not_content);
    std::vector<library_item> items;
    std::vector<std::string> skipped;
    static_cast<void>(list_library(root, items, skipped));
    for (const library_item &item : items)
        if (item.info.content_id == out.info.content_id) {
            out = item; // already in the library
            return true;
        }
    out.game_folder = game_folder_for(root, items, out.info.title_id, out.info.title_name);
    const fs::path dir = out.game_folder;
    fs::path target = dir / file_name;
    std::error_code ec;
    for (u32 n = 2; fs::exists(target, ec); ++n) target = dir / (file_name + "_" + std::to_string(n));
    out.path = target.string();
    out.info.file_name = target.filename().string();
    fs::create_directories(dir, ec);
    if (ec) return fail(error, dir.string() + " could not be made");
    const fs::path partial = dir / ("." + target.filename().string() + ".partial");
    {
        std::ofstream o(partial, std::ios::binary | std::ios::trunc);
        if (!o.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            return fail(error, partial.string() + " could not be written");
    }
    fs::rename(partial, target, ec);
    if (ec) return fail(error, target.string() + " could not be written");
    return true;
}

bool remove_from_library(const library_item &item, std::string &error) {
    std::error_code ec;
    fs::remove(item.path, ec);
    if (ec) return fail(error, item.path + " could not be removed");
    return true;
}

wanted wanted_for(const std::string &root, const std::vector<library_item> &items, u32 title_id) {
    wanted out;
    std::vector<const library_item *> updates;
    std::string folder;
    for (const library_item &item : items) {
        if (item.info.title_id != title_id) continue;
        if (folder.empty()) folder = item.game_folder;
        if (item.info.title_update()) updates.push_back(&item);
    }
    if (folder.empty()) return out;
    const game_content::choices chosen = game_content::read_choices(root, folder);
    if (chosen.update_chosen && chosen.update.empty()) {
        out.update_none = true;
    } else {
        for (const library_item *u : updates) // newest first (list_library's order)
            if (!chosen.update_chosen || u->info.file_name == chosen.update) {
                out.update = u;
                break;
            }
        if (!out.update && !updates.empty()) out.update = updates.front(); // the chosen one gone: the newest
    }
    for (const library_item &item : items)
        if (item.info.title_id == title_id && item.info.downloadable())
            (chosen.off.count(item.info.file_name) ? out.downloads_off : out.downloads).push_back(&item);
    return out;
}

bool sync_title(fatx::volume &data, const std::string &root, const std::vector<library_item> &items, u32 title_id,
                const fatx::times &stamps, std::vector<std::string> &done, std::string &error) {
    const wanted want = wanted_for(root, items, title_id);
    if (!want.update && !want.update_none && want.downloads.empty() && want.downloads_off.empty()) return true;
    std::vector<xbox360_content::installed_content> there;
    std::vector<std::string> skipped;
    if (!xbox360_content::list_content(data, there, skipped, error)) return false;
    const auto on_drive = [&](const library_item &item) {
        for (const xbox360_content::installed_content &c : there)
            if (c.info.content_id == item.info.content_id) return true;
        return false;
    };
    const auto install = [&](const library_item &item) {
        std::vector<u8> bytes;
        xbox360_content::content_info checked;
        xbox360_content::installed_content placed;
        if (!read_package(item.path, bytes, checked, error) ||
            !xbox360_content::install_content(data, bytes, item.info.file_name, stamps, placed, error)) {
            error = item.path + ": " + error;
            return false;
        }
        done.push_back("on the drive: " + placed.path);
        return true;
    };
    // The update: the wanted one on (install_content takes the title's others off), or none.
    if (want.update && !on_drive(*want.update)) {
        if (!install(*want.update)) return false;
    } else {
        for (const xbox360_content::installed_content &c : there)
            if (c.info.title_update() && c.info.title_id == title_id &&
                (want.update_none || (want.update && c.info.content_id != want.update->info.content_id))) {
                if (!xbox360_content::remove_content(data, c.path, error)) return false;
                done.push_back("off the drive: " + c.path);
            }
    }
    for (const library_item *d : want.downloads)
        if (!on_drive(*d) && !install(*d)) return false;
    for (const library_item *d : want.downloads_off)
        for (const xbox360_content::installed_content &c : there)
            if (c.info.content_id == d->info.content_id) {
                if (!xbox360_content::remove_content(data, c.path, error)) return false;
                done.push_back("off the drive: " + c.path);
            }
    return true;
}

// A title's package on the drive, under the name it is started by (xbox360_content::drive_name), once.
static bool put_title(opened_drive &drive, const std::string &path, std::vector<std::string> &done, std::string &error) {
    xbox360_content::installed_title placed;
    const xbox360_content::install_result result = install_title_package(drive, {}, path, {}, placed, error);
    if (result == xbox360_content::install_result::installed || result == xbox360_content::install_result::there_already) {
        for (const std::string &gone : placed.replaced) done.push_back("off the drive: " + gone);
        if (result == xbox360_content::install_result::installed) done.push_back("on the drive: " + placed.content.path);
        return true;
    }
    error = path + ": " + error;
    return false;
}

bool sync_for_disc(const std::string &drive_path, const std::string &disc_path, const std::string &root,
                   std::vector<std::string> &done, std::string &error, u64 drive_offset, u64 drive_length) {
    done.clear();
    if (drive_path.empty()) return true;
    return sync_for_disc([&](std::string &why) { return open_drive(drive_path, true, why, drive_offset, drive_length); },
                         disc_path, root, done, error);
}

bool sync_for_disc(const drive_opener &open, const std::string &disc_path, const std::string &root,
                   std::vector<std::string> &done, std::string &error) {
    done.clear();
    if (disc_path.empty()) return true;
    title_package own;
    const bool packaged = read_title_package(disc_path, own);
    if (!packaged && root.empty()) return true;
    xbox360_content::execution title;
    std::string why;
    if (!disc_title(disc_path, title, why)) return packaged ? fail(error, why) : true; // not a 360 game disc: nothing of a game to bring
    std::vector<library_item> items;
    std::vector<std::string> skipped;
    if (!root.empty() && !list_library(root, items, skipped)) return true;
    if (!packaged && std::none_of(items.begin(), items.end(), [&](const library_item &i) { return i.info.title_id == title.title_id; }))
        return true;
    std::unique_ptr<opened_drive> drive = open(error);
    if (!drive) return false;
    if (packaged && !put_title(*drive, disc_path, done, error)) return false;
    return sync_title(drive->data, root, items, title.title_id, now_stamps(), done, error) && close_drive(*drive, error);
}

fatx::times now_stamps() {
    const std::time_t t = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    const u32 stamp = fatx::encode_time({u32(local.tm_year + 1900), u32(local.tm_mon + 1), u32(local.tm_mday),
                                         u32(local.tm_hour), u32(local.tm_min), u32(local.tm_sec)},
                                        fatx::xbox360_epoch);
    return {stamp, stamp, stamp};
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
    // With no console window, and ended as soon as it is cancelled.
    std::string command;
    for (const std::string &a : args) command += "\"" + a + "\" ";
    std::wstring wide(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, nullptr, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, wide.data(), static_cast<int>(wide.size()));
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, wide.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process))
        return fail(error, "curl could not be started");
    CloseHandle(process.hThread);
    bool stopped = false;
    while (WaitForSingleObject(process.hProcess, 50) == WAIT_TIMEOUT)
        if (cancel && cancel->load()) {
            TerminateProcess(process.hProcess, 1);
            WaitForSingleObject(process.hProcess, INFINITE);
            stopped = true;
            break;
        }
    DWORD status = 1;
    GetExitCodeProcess(process.hProcess, &status);
    CloseHandle(process.hProcess);
    if (stopped) return fail(error, "cancelled");
    if (status) return fail(error, "the download failed (curl " + std::to_string(status) + ")");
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

} // namespace xbox360_game_content
