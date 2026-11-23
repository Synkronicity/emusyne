#include "xbox_save_files.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

#include "helpers/disc_reader.h"
#include "miniz.h"
#include "qcow2_host.h"

namespace xbox_save_files {

namespace {

constexpr u64 max_zip_bytes = static_cast<u64>(1) << 30;
constexpr u64 max_file_bytes = static_cast<u64>(256) << 20;

std::filesystem::path native_path(const std::string &path) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t *>(path.data()), path.size()));
}

std::string utf8_path(const std::filesystem::path &path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char *>(text.data()), text.size());
}

std::string generic_utf8(const std::filesystem::path &path) {
    const std::u8string text = path.generic_u8string();
    return std::string(reinterpret_cast<const char *>(text.data()), text.size());
}

bool read_whole(const std::string &path, u64 limit, std::vector<u8> &out, std::string &error) {
    std::error_code fs_error;
    const u64 size = std::filesystem::file_size(native_path(path), fs_error);
    if (fs_error) {
        error = fs_error.message();
        return false;
    }
    if (size > limit) {
        error = "it is too large";
        return false;
    }
    std::ifstream in(native_path(path), std::ios::binary);
    out.resize(size);
    if (!in || !in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(size))) {
        error = "it could not be read";
        return false;
    }
    return true;
}

std::time_t host_time(const std::filesystem::file_time_type &when) {
    const auto system = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        when - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
    return std::chrono::system_clock::to_time_t(system);
}

std::string lower(std::string text) {
    for (char &c : text)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return text;
}

std::string upper(std::string text) {
    for (char &c : text)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
    return text;
}

std::string file_name_text(const std::string &text) {
    std::string out;
    for (const char c : text) {
        const u8 b = static_cast<u8>(c);
        out += (b < 0x20 || std::strchr("/\\:*?\"<>|", c)) ? '_' : c;
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    return out;
}

bool hex_name(const std::string &name, size_t digits) {
    if (name.size() != digits) return false;
    for (const char c : name)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

// macOS's "._" AppleDouble files on exFAT and FAT drives are not the archive's.
bool blob_name(const std::string &name) { return hex_name(name, 64); }

bool manifest_name_of(const std::string &name) {
    return name.size() == 20 && name.compare(16, 4, ".txt") == 0 && hex_name(name.substr(0, 16), 16);
}

// The "._" file macOS keeps beside a file on exFAT and FAT drives, which it leaves behind.
bool remove_file(const std::filesystem::path &path, std::error_code &fs_error) {
    std::error_code twin_error;
    std::filesystem::remove(path.parent_path() / ("._" + path.filename().string()), twin_error);
    return std::filesystem::remove(path, fs_error);
}

std::string blob_path(const std::string &folder, const std::string &hash) {
    return utf8_path(native_path(folder) / "blobs" / native_path(hash.substr(0, 2)) / native_path(hash));
}

bool save_blob(const std::string &folder, const std::string &hash, std::span<const u8> bytes, std::string &error) {
    const std::string path = blob_path(folder, hash);
    std::error_code fs_error;
    if (std::filesystem::exists(native_path(path), fs_error)) return true;
    if (qcow2_host::save_file(path, bytes, error)) return true;
    error = "the archive could not keep a file (" + error + ")";
    return false;
}

std::string version_folder(const std::string &folder, const xbox_saves::save_set &set) {
    const std::string which = set.saves.empty() ? std::string("title-data") : upper(set.saves.front().id);
    return utf8_path(native_path(folder) / native_path(lower(set.title_id)) / native_path(which));
}

bool read_manifest(const std::string &path, xbox_saves::save_set &set, std::string &error) {
    std::vector<u8> bytes;
    if (!read_whole(path, static_cast<u64>(16) << 20, bytes, error)) return false;
    return xbox_saves::save_set::parse({reinterpret_cast<const char *>(bytes.data()), bytes.size()}, set, error);
}

void manifests_in(const std::string &folder, std::vector<std::string> &out) {
    std::error_code fs_error;
    for (std::filesystem::directory_iterator title(native_path(folder), fs_error), end; !fs_error && title != end;
         title.increment(fs_error)) {
        const std::string title_name = utf8_path(title->path().filename());
        if (!title->is_directory(fs_error) || title_name == "blobs") continue;
        for (std::filesystem::directory_iterator which(title->path(), fs_error); !fs_error && which != end;
             which.increment(fs_error)) {
            if (!which->is_directory(fs_error)) continue;
            for (std::filesystem::directory_iterator file(which->path(), fs_error); !fs_error && file != end;
                 file.increment(fs_error))
                if (manifest_name_of(utf8_path(file->path().filename()))) out.push_back(utf8_path(file->path()));
        }
    }
}

xbox_saves::signing_keys keys_for(const signing *keys, const std::string &title_id, std::string *disc = nullptr) {
    xbox_saves::signing_keys out;
    if (!keys) return out;
    out.console = keys->console;
    out.hdd_key = keys->hdd_key;
    std::string found;
    out.title = keys->title_key && keys->title_key(title_id, out.title_key, found);
    if (disc) *disc = found;
    return out;
}

bool apply_signed(fatx::volume &e, const xbox_saves::save_set &set, const xbox_saves::file_source &source,
                  xbox_saves::existing_saves mode, std::time_t now, const std::string &disk_console,
                  const signing *keys, xbox_saves::apply_result &result, resign_outcome &outcome, std::string &error) {
    outcome = {};
    outcome.title = set.title_name.empty() ? set.title_id : set.title_name;
    xbox_saves::file_filter filter;
    xbox_saves::signing_keys found;
    if (!other_console(set, disk_console))
        outcome.state = RS_same_console;
    else if (!set.signatures_title)
        outcome.state = RS_no_layout;
    else {
        outcome.unmatched = xbox_saves::unsigned_files(set, source);
        outcome.console_looked = set.signatures_console;
        if (!xbox_saves::console_signed(set))
            outcome.state = RS_not_needed;
        else if (!keys || !keys->console)
            outcome.state = keys && keys->no_eeprom ? RS_no_eeprom : RS_console_unknown;
        else {
            found = keys_for(keys, set.title_id, &outcome.disc);
            if (!found.title) outcome.state = RS_no_disc;
            else {
                outcome.state = RS_resigned;
                filter = xbox_saves::resign_filter(set, found, outcome.files);
            }
        }
    }
    return xbox_saves::apply(e, set, source, mode, fatx_time_of(now), result, error, filter);
}

std::string file_list(const std::vector<std::string> &paths) {
    std::string out;
    for (size_t n = 0; n < paths.size() && n < 4; ++n) {
        const size_t slash = paths[n].rfind('/');
        out += (n ? ", " : "") + (slash == std::string::npos ? paths[n] : paths[n].substr(slash + 1));
    }
    if (paths.size() > 4) out += " and " + std::to_string(paths.size() - 4) + " more";
    return out;
}

} // namespace

std::string resign_text(const resign_outcome &o) {
    const std::string damaged = "if the game says a save is damaged, that is why.";
    std::string text;
    switch (o.state) {
    case RS_same_console: return {};
    case RS_not_needed: break;
    case RS_resigned:
        text = "Re-signed for this console (" + std::to_string(o.files) + (o.files == 1 ? " file" : " files") + ").";
        break;
    case RS_no_layout:
        return "They were signed on another Xbox, and how they are signed was not recorded (the .zip was not "
               "made by Emusyne, or was exported without " + o.title + "'s disc), so they were not re-signed: " +
               damaged;
    case RS_no_disc:
        return "They were signed for another Xbox and could not be re-signed: no disc of " + o.title +
               " was found among your Xbox games. Add the game, then import them again; until then, " + damaged;
    case RS_console_unknown:
        return "They were signed for another Xbox and could not be re-signed: this hard disk has no console of "
               "its own yet (it gets one when it first starts). Start it once, then import them again; until then, " +
               damaged;
    case RS_no_eeprom:
        return "They were signed for another Xbox and could not be re-signed: the EEPROM of this hard disk's "
               "console was not found. Choose it (xemu keeps it as eeprom.bin), then import them again; until then, " +
               damaged;
    }
    if (!o.unmatched.empty()) {
        if (!text.empty()) text += " ";
        text += o.console_looked
            ? "No signature was found in " + file_list(o.unmatched) + "; " + damaged
            : "The console they were signed on was not known when they were exported, so " + file_list(o.unmatched) +
                  " may be signed for it; " + damaged;
    }
    return text;
}

opened_disk::~opened_disk() {
    if (io && io->writable()) static_cast<void>(e.flush());
}

std::unique_ptr<opened_disk> open_disk(const std::string &path, bool writable, std::string &error, bool *in_use) {
    auto disk = std::make_unique<opened_disk>();
    disk->path = path;
    std::string note;
    bool held = false;
    disk->image = qcow2_host::open_disk(path, writable, note, error, held);
    if (in_use) *in_use = held;
    if (!disk->image) return nullptr;
    if (writable && !disk->image->writable()) {
        error = "the disk cannot be written (" + note + ")";
        return nullptr;
    }
    disk->io = std::make_unique<fatx::qcow2_io>(*disk->image);
    if (!disk->e.open_partition(*disk->io, 'E')) {
        error = "its E: drive cannot be read (" + disk->e.error() + ")";
        return nullptr;
    }
    return disk;
}

std::unique_ptr<opened_disk> open_reader(const disc_reader &reader, const std::string &path, std::string &error) {
    auto disk = std::make_unique<opened_disk>();
    disk->path = path;
    disk->io = std::make_unique<fatx::reader_io>(reader);
    if (!disk->e.open_partition(*disk->io, 'E')) {
        error = "its E: drive cannot be read (" + disk->e.error() + ")";
        return nullptr;
    }
    return disk;
}

bool same_file(const std::string &a, const std::string &b) {
    if (a.empty() || b.empty()) return false;
    std::error_code fs_error;
    if (std::filesystem::equivalent(native_path(a), native_path(b), fs_error)) return true;
    if (!fs_error) return false;
    std::error_code a_error, b_error;
    const std::filesystem::path x = std::filesystem::weakly_canonical(native_path(a), a_error);
    const std::filesystem::path y = std::filesystem::weakly_canonical(native_path(b), b_error);
    return !a_error && !b_error && x == y;
}

std::unique_ptr<opened_disk> open_unheld_disk(const std::string &path, const std::string &machine_disk,
                                              bool writable, disk_holder &holder, std::string &error) {
    holder = DH_none;
    if (same_file(path, machine_disk)) {
        holder = DH_machine;
        error = "the loaded machine plays on it";
        return nullptr;
    }
    bool in_use = false;
    std::unique_ptr<opened_disk> disk = open_disk(path, writable, error, &in_use);
    if (in_use) holder = DH_other_program;
    return disk;
}

bool close_disk(opened_disk &disk, const disc_reader *reader, std::string &error) {
    if (disk.io && disk.io->writable()) {
        if (!disk.e.flush()) {
            error = disk.e.error();
            return false;
        }
        // The disk image gives back the space of E:'s free clusters: what a deleted or replaced save left.
        const bool direct = disk.image && disk.image->writable();
        if (direct || (reader && reader->discard)) {
            std::vector<std::pair<u64, u64>> ranges;
            if (!disk.e.free_ranges(ranges)) {
                error = disk.e.error();
                return false;
            }
            for (const auto &[offset, bytes] : ranges) {
                if (direct ? disk.image->discard(offset, bytes) : reader->discard(reader->ctx, offset, bytes)) continue;
                error = direct ? disk.image->error() : std::string("the disk's free space could not be given back");
                return false;
            }
        }
    }
    if (disk.image && disk.image->writable() && !disk.image->flush()) {
        error = disk.image->error();
        return false;
    }
    if (reader && reader->flush && !reader->flush(reader->ctx)) {
        error = "the disk could not be flushed";
        return false;
    }
    return true;
}

u32 fatx_time_of(std::time_t seconds) {
    std::tm t{};
#if defined(_WIN32)
    localtime_s(&t, &seconds);
#else
    localtime_r(&seconds, &t);
#endif
    return fatx::encode_time({static_cast<u32>(std::max(t.tm_year + 1900, 2000)), static_cast<u32>(t.tm_mon + 1),
                              static_cast<u32>(t.tm_mday), static_cast<u32>(t.tm_hour), static_cast<u32>(t.tm_min),
                              static_cast<u32>(t.tm_sec)});
}

std::time_t time_of_fatx(u32 stamp) {
    const fatx::date_time when = fatx::decode_time(stamp);
    std::tm t{};
    t.tm_year = static_cast<i32>(when.year) - 1900;
    t.tm_mon = static_cast<i32>(std::clamp<u32>(when.month, 1, 12)) - 1;
    t.tm_mday = static_cast<i32>(std::clamp<u32>(when.day, 1, 31));
    t.tm_hour = static_cast<i32>(when.hour);
    t.tm_min = static_cast<i32>(when.minute);
    t.tm_sec = static_cast<i32>(when.second);
    t.tm_isdst = -1;
    return std::mktime(&t);
}

std::string export_folder(const std::string &saves_dir) {
    return utf8_path(native_path(saves_dir) / "xbox.lle" / "exported-saves");
}

std::string archive_folder(const std::string &saves_dir) {
    return utf8_path(native_path(saves_dir) / "xbox.lle" / "save-archive");
}

std::string export_path(const std::string &folder, const xbox_saves::save_set &set) {
    std::string base = file_name_text(set.title_name.empty() ? set.title_id : set.title_name);
    if (set.saves.size() == 1) {
        const std::string save = file_name_text(set.saves.front().name.empty() ? set.saves.front().id
                                                                                 : set.saves.front().name);
        if (!save.empty()) base += " - " + save;
    }
    if (base.empty()) base = "Xbox save";
    std::error_code fs_error;
    for (u32 n = 1;; ++n) {
        const std::string name = base + (n == 1 ? std::string() : " (" + std::to_string(n) + ")") + ".zip";
        const std::filesystem::path path = native_path(folder) / native_path(name);
        if (!std::filesystem::exists(path, fs_error) || n > 999) return utf8_path(path);
    }
}

bool export_zip(fatx::volume &e, const xbox_saves::gather_request &request, const std::string &zip_path,
                const std::string &source, const std::string &console, std::time_t now, const signing *keys,
                xbox_saves::save_set &out, std::string &error) {
    std::vector<xbox_saves::save_set> sets;
    if (!export_zip(e, std::vector<xbox_saves::gather_request>{request}, zip_path, source, console, now, keys, sets,
                    error))
        return false;
    out = std::move(sets.front());
    return true;
}

bool export_zip(fatx::volume &e, const std::vector<xbox_saves::gather_request> &requests, const std::string &zip_path,
                const std::string &source, const std::string &console, std::time_t now, const signing *keys,
                std::vector<xbox_saves::save_set> &out, std::string &error) {
    out.clear();
    if (requests.empty()) {
        error = "no saves were chosen";
        return false;
    }
    mz_zip_archive zip{};
    if (!mz_zip_writer_init_heap(&zip, 0, 65536)) {
        error = "the zip could not be started";
        return false;
    }
    bool ok = true;
    const auto add = [&](const std::string &name, std::span<const u8> bytes, u32 stamp) {
        MZ_TIME_T when = time_of_fatx(stamp);
        if (!mz_zip_writer_add_mem_ex_v2(&zip, name.c_str(), bytes.data(), bytes.size(), nullptr, 0,
                                         MZ_DEFAULT_LEVEL, 0, 0, &when, nullptr, 0, nullptr, 0)) {
            error = "the zip could not take " + name;
            return false;
        }
        return true;
    };
    for (size_t r = 0; ok && r < requests.size(); ++r) {
        const xbox_saves::gather_request &request = requests[r];
        const xbox_saves::signing_keys found = keys_for(keys, request.title_id);
        xbox_saves::save_set set, signed_files;
        // The game's folder is named for it, so its files wait until its name is read.
        std::vector<std::pair<xbox_saves::set_entry, std::vector<u8>>> files;
        ok = xbox_saves::gather(e, request, set,
                                [&](const xbox_saves::set_entry &entry, std::span<const u8> bytes) {
                                    xbox_saves::record_signatures(signed_files, entry, bytes, found);
                                    files.emplace_back(entry, std::vector<u8>(bytes.begin(), bytes.end()));
                                    return true;
                                },
                                error);
        std::string folder;
        if (requests.size() > 1) {
            const std::string name = file_name_text(set.title_name);
            folder = (name.empty() ? set.title_id : name + " (" + set.title_id + ")") + "/";
        }
        for (size_t n = 0; ok && n < files.size(); ++n)
            ok = add(folder + files[n].first.path, files[n].second, files[n].first.stamps.written);
        for (size_t n = 0; ok && n < set.entries.size(); ++n)
            if (set.entries[n].directory)
                ok = add(folder + set.entries[n].path + "/", {}, set.entries[n].stamps.written);
        set.signatures_title = found.title;
        set.signatures_console = found.title && found.console;
        set.signatures = std::move(signed_files.signatures);
        set.source = source;
        set.console = console;
        set.captured = static_cast<i64>(now);
        set.reason = "export";
        const std::string text = set.text();
        ok = ok && add(folder + xbox_saves::manifest_name, {reinterpret_cast<const u8 *>(text.data()), text.size()},
                       fatx_time_of(now));
        out.push_back(std::move(set));
    }
    void *archive = nullptr;
    size_t archive_bytes = 0;
    if (ok && !mz_zip_writer_finalize_heap_archive(&zip, &archive, &archive_bytes)) {
        error = "the zip could not be finished";
        ok = false;
    }
    if (ok && !qcow2_host::save_file(zip_path, {static_cast<const u8 *>(archive), archive_bytes}, error)) ok = false;
    mz_zip_writer_end(&zip);
    return ok;
}

struct import_package::ZIP {
    mz_zip_archive archive{};
    std::vector<u8> bytes;
    std::map<std::string, u32> index;
    bool open{};
    ~ZIP() {
        if (open) mz_zip_reader_end(&archive);
    }
};

import_package::import_package() = default;
import_package::~import_package() = default;

bool import_package::read(const xbox_saves::set_entry &entry, std::vector<u8> &bytes, std::string &error) {
    bytes.clear();
    const std::string &where = entry.origin.empty() ? entry.path : entry.origin;
    if (!held.empty()) {
        const auto found = held.find(where);
        if (found == held.end()) {
            error = where + " was not read from the disk";
            return false;
        }
        bytes = found->second;
        return true;
    }
    if (zip) {
        const auto found = zip->index.find(where);
        if (found == zip->index.end()) {
            error = where + " is not in the zip";
            return false;
        }
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&zip->archive, found->second, &stat) || stat.m_uncomp_size > max_file_bytes) {
            error = where + " is too large";
            return false;
        }
        bytes.resize(stat.m_uncomp_size);
        if (stat.m_uncomp_size &&
            !mz_zip_reader_extract_to_mem(&zip->archive, found->second, bytes.data(), bytes.size(), 0)) {
            error = where + " could not be unpacked";
            return false;
        }
        return true;
    }
    std::filesystem::path file = native_path(path);
    size_t at = 0;
    while (at < where.size()) {
        size_t end = where.find('/', at);
        if (end == std::string::npos) end = where.size();
        const std::string name = where.substr(at, end - at);
        if (name == "..") {
            error = where + " is not a save's file";
            return false;
        }
        if (!name.empty() && name != ".") file /= native_path(name);
        at = end + 1;
    }
    return read_whole(utf8_path(file), max_file_bytes, bytes, error);
}

bool open_import(const std::string &path, std::time_t now, import_package &out, std::string &error) {
    out.path = path;
    out.sets.clear();
    out.manifest = false;
    out.zip.reset();
    out.held.clear();
    std::vector<xbox_saves::loose_file> files;
    std::error_code fs_error;
    const std::filesystem::path root = native_path(path);
    if (std::filesystem::is_directory(root, fs_error)) {
        std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied,
                                                         fs_error), end;
        for (; !fs_error && it != end; it.increment(fs_error)) {
            if (it.depth() > 20) {
                it.disable_recursion_pending();
                continue;
            }
            xbox_saves::loose_file file;
            file.path = generic_utf8(std::filesystem::relative(it->path(), root, fs_error));
            file.directory = it->is_directory(fs_error);
            if (!file.directory) file.size = it->file_size(fs_error);
            const std::filesystem::file_time_type when = it->last_write_time(fs_error);
            if (!fs_error) file.written = fatx_time_of(host_time(when));
            fs_error.clear();
            files.push_back(std::move(file));
        }
    } else {
        auto zip = std::make_unique<import_package::ZIP>();
        std::string why;
        if (!read_whole(path, max_zip_bytes, zip->bytes, why)) {
            error = "the file could not be read (" + why + ")";
            return false;
        }
        if (!mz_zip_reader_init_mem(&zip->archive, zip->bytes.data(), zip->bytes.size(), 0)) {
            error = "it is not a zip file";
            return false;
        }
        zip->open = true;
        const mz_uint count = mz_zip_reader_get_num_files(&zip->archive);
        for (mz_uint n = 0; n < count && n < 100000; ++n) {
            mz_zip_archive_file_stat stat{};
            if (!mz_zip_reader_file_stat(&zip->archive, n, &stat)) continue;
            xbox_saves::loose_file file;
            file.path = stat.m_filename;
            std::replace(file.path.begin(), file.path.end(), '\\', '/');
            file.directory = mz_zip_reader_is_file_a_directory(&zip->archive, n) || (!file.path.empty() && file.path.back() == '/');
            while (!file.path.empty() && file.path.back() == '/') file.path.pop_back();
            if (file.path.empty() || !stat.m_is_supported) continue;
            file.size = stat.m_uncomp_size;
            file.written = stat.m_time > 0 ? fatx_time_of(stat.m_time) : 0;
            zip->index[file.path] = n;
            files.push_back(std::move(file));
        }
        out.zip = std::move(zip);
    }
    const xbox_saves::file_source source = [&out](const xbox_saves::set_entry &entry, std::vector<u8> &bytes,
                                                  std::string &why) { return out.read(entry, bytes, why); };
    // The manifests nearest the top: one game's export has one at its root, several games' one in each game's folder.
    std::vector<const xbox_saves::loose_file *> manifests;
    size_t manifest_depth = std::string::npos;
    for (const xbox_saves::loose_file &file : files) {
        const size_t slash = file.path.rfind('/');
        const std::string leaf = slash == std::string::npos ? file.path : file.path.substr(slash + 1);
        if (file.directory || leaf != xbox_saves::manifest_name) continue;
        const size_t depth = static_cast<size_t>(std::count(file.path.begin(), file.path.end(), '/'));
        if (depth < manifest_depth) {
            manifest_depth = depth;
            manifests.clear();
        }
        if (depth == manifest_depth) manifests.push_back(&file);
    }
    std::vector<xbox_saves::save_set> described;
    for (const xbox_saves::loose_file *manifest : manifests) {
        if (manifest->size > (static_cast<u64>(16) << 20)) break;
        const std::string prefix = manifest->path.substr(0, manifest->path.size() - std::strlen(xbox_saves::manifest_name));
        xbox_saves::set_entry entry;
        entry.origin = manifest->path;
        entry.size = static_cast<u32>(manifest->size);
        std::vector<u8> text;
        xbox_saves::save_set set;
        std::string why;
        if (!out.read(entry, text, why) ||
            !xbox_saves::save_set::parse({reinterpret_cast<const char *>(text.data()), text.size()}, set, why))
            break;
        for (xbox_saves::set_entry &e : set.entries) e.origin = prefix + e.path;
        described.push_back(std::move(set));
    }
    if (!manifests.empty() && described.size() == manifests.size()) {
        out.sets = std::move(described);
        out.manifest = true;
        return true;
    }
    return xbox_saves::sets_from_files(files, source, fatx_time_of(now), out.sets, error);
}

bool open_disk_import(const std::string &disk_path, const std::string &source_console, std::time_t now,
                      const signing *source_keys, import_package &out, std::string &error) {
    out.path = disk_path;
    out.sets.clear();
    out.held.clear();
    out.zip.reset();
    out.manifest = true;
    const std::unique_ptr<opened_disk> disk = open_disk(disk_path, false, error);
    if (!disk) return false;
    std::vector<xbox_saves::title_info> titles;
    if (!xbox_saves::list_titles(disk->e, titles, error)) return false;
    for (const xbox_saves::title_info &title : titles) {
        if (title.saves.empty()) continue;
        xbox_saves::gather_request request;
        request.title_id = title.id;
        const xbox_saves::signing_keys found = keys_for(source_keys, title.id);
        xbox_saves::save_set set, signed_files;
        if (!xbox_saves::gather(disk->e, request, set,
                                [&](const xbox_saves::set_entry &entry, std::span<const u8> bytes) {
                                    xbox_saves::record_signatures(signed_files, entry, bytes, found);
                                    out.held[entry.path].assign(bytes.begin(), bytes.end());
                                    return true;
                                },
                                error))
            return false;
        set.signatures_title = found.title;
        set.signatures_console = found.title && found.console;
        set.signatures = std::move(signed_files.signatures);
        set.source = disk_path;
        set.console = source_console;
        set.captured = static_cast<i64>(now);
        set.reason = "import";
        out.sets.push_back(std::move(set));
    }
    if (out.sets.empty()) {
        error = "there are no saves on its E: drive";
        return false;
    }
    return true;
}

bool import_set(fatx::volume &e, import_package &package, const xbox_saves::save_set &set,
                xbox_saves::existing_saves mode, std::time_t now, const std::string &disk_console, const signing *keys,
                xbox_saves::apply_result &result, resign_outcome &outcome, std::string &error) {
    return apply_signed(
        e, set,
        [&package](const xbox_saves::set_entry &entry, std::vector<u8> &bytes, std::string &why) {
            return package.read(entry, bytes, why);
        },
        mode, now, disk_console, keys, result, outcome, error);
}

bool other_console(const xbox_saves::save_set &set, const std::string &disk_console) {
    return set.console.empty() || disk_console.empty() || set.console != disk_console;
}

bool archive_backup(fatx::volume &e, const std::string &folder, const std::string &source, const std::string &console,
                    std::time_t now, const std::string &reason, const signing *keys, backup_result &result,
                    std::string &error) {
    result = {};
    std::vector<xbox_saves::title_info> titles;
    if (!xbox_saves::list_titles(e, titles, error)) return false;
    std::map<std::string, xbox_saves::signing_keys> title_keys;
    const auto keep = [&](const xbox_saves::gather_request &request) {
        auto known = title_keys.find(request.title_id);
        if (known == title_keys.end()) known = title_keys.emplace(request.title_id, keys_for(keys, request.title_id)).first;
        const xbox_saves::signing_keys &found = known->second;
        xbox_saves::save_set set, signed_files;
        if (!xbox_saves::gather(e, request, set,
                                [&](const xbox_saves::set_entry &entry, std::span<const u8> bytes) {
                                    xbox_saves::record_signatures(signed_files, entry, bytes, found);
                                    return save_blob(folder, entry.sha256, bytes, error);
                                },
                                error))
            return false;
        set.signatures_title = found.title;
        set.signatures_console = found.title && found.console;
        set.signatures = std::move(signed_files.signatures);
        set.source = source;
        set.console = console;
        set.captured = static_cast<i64>(now);
        set.reason = reason;
        ++result.versions;
        const std::string manifest =
            utf8_path(native_path(version_folder(folder, set)) / native_path(set.content_id().substr(0, 16) + ".txt"));
        std::error_code fs_error;
        if (std::filesystem::exists(native_path(manifest), fs_error)) {
            xbox_saves::save_set there;
            std::string why;
            if (!set.signatures_title || (read_manifest(manifest, there, why) &&
                                          (there.signatures_console || !set.signatures_console) &&
                                          (there.signatures_title || !set.signatures_title)))
                return true;
            set.source = there.source;
            set.captured = there.captured;
            set.reason = there.reason;
            const std::string text = set.text(), fresh = manifest + ".new";
            std::filesystem::remove(native_path(fresh), fs_error);
            if (!qcow2_host::save_file(fresh, {reinterpret_cast<const u8 *>(text.data()), text.size()}, error)) {
                error = "the archive could not keep a version (" + error + ")";
                return false;
            }
            std::error_code renamed;
            std::filesystem::rename(native_path(fresh), native_path(manifest), renamed);
            if (renamed) {
                std::filesystem::remove(native_path(fresh), fs_error);
                error = "the archive could not keep a version (" + renamed.message() + ")";
                return false;
            }
            return true;
        }
        const std::string text = set.text();
        if (!qcow2_host::save_file(manifest, {reinterpret_cast<const u8 *>(text.data()), text.size()}, error)) {
            error = "the archive could not keep a version (" + error + ")";
            return false;
        }
        ++result.written;
        result.manifests.push_back(manifest);
        return true;
    };
    for (const xbox_saves::title_info &title : titles) {
        for (const xbox_saves::save_info &save : title.saves) {
            xbox_saves::gather_request request;
            request.title_id = title.id;
            request.save_ids = {save.id};
            if (!keep(request)) return false;
        }
        if (title.title_data) {
            xbox_saves::gather_request request;
            request.title_id = title.id;
            request.saves = false;
            request.title_data = true;
            if (!keep(request)) return false;
        }
    }
    return true;
}

bool archive_list(const std::string &folder, std::vector<archived_version> &out, std::string &error) {
    out.clear();
    std::error_code fs_error;
    if (!std::filesystem::is_directory(native_path(folder), fs_error)) return true;
    std::vector<std::string> manifests;
    manifests_in(folder, manifests);
    for (const std::string &manifest : manifests) {
        archived_version version;
        version.manifest = manifest;
        std::string why;
        if (read_manifest(manifest, version.set, why)) out.push_back(std::move(version));
    }
    std::sort(out.begin(), out.end(), [](const archived_version &a, const archived_version &b) {
        if (a.set.newest() != b.set.newest()) return a.set.newest() > b.set.newest();
        return a.set.captured > b.set.captured;
    });
    error.clear();
    return true;
}

bool archive_restore(fatx::volume &e, const std::string &folder, const std::string &manifest,
                     xbox_saves::existing_saves mode, std::time_t now, const std::string &disk_console,
                     const signing *keys, xbox_saves::apply_result &result, resign_outcome &outcome,
                     std::string &error) {
    xbox_saves::save_set set;
    if (!read_manifest(manifest, set, error)) {
        error = "the version cannot be read (" + error + ")";
        return false;
    }
    return apply_signed(
        e, set,
        [&folder](const xbox_saves::set_entry &entry, std::vector<u8> &bytes, std::string &why) {
            if (entry.sha256.empty()) {
                why = entry.path + " has no hash in the manifest";
                return false;
            }
            if (!read_whole(blob_path(folder, entry.sha256), max_file_bytes, bytes, why)) {
                why = entry.path + " is missing from the archive (" + why + ")";
                return false;
            }
            return true;
        },
        mode, now, disk_console, keys, result, outcome, error);
}

bool archive_delete(const std::string &folder, const std::string &manifest, std::string &error) {
    std::error_code fs_error;
    const std::filesystem::path base = std::filesystem::weakly_canonical(native_path(folder), fs_error);
    const std::filesystem::path target = std::filesystem::weakly_canonical(native_path(manifest), fs_error);
    const std::string inside = utf8_path(target.lexically_relative(base));
    if (fs_error || inside.empty() || inside.rfind("..", 0) == 0 || !manifest_name_of(utf8_path(target.filename()))) {
        error = "that is not a version in the archive";
        return false;
    }
    if (!remove_file(target, fs_error)) {
        error = "the version could not be removed (" + (fs_error ? fs_error.message() : std::string("not found")) + ")";
        return false;
    }
    std::filesystem::remove(target.parent_path(), fs_error); // only when empty
    fs_error.clear();
    std::filesystem::remove(target.parent_path().parent_path(), fs_error);
    std::set<std::string> named;
    std::vector<std::string> manifests;
    manifests_in(folder, manifests);
    for (const std::string &path : manifests) {
        xbox_saves::save_set set;
        std::string why;
        if (!read_manifest(path, set, why)) {
            return true;
        }
        for (const xbox_saves::set_entry &entry : set.entries)
            if (!entry.sha256.empty()) named.insert(entry.sha256);
    }
    fs_error.clear();
    const std::filesystem::path blobs = native_path(folder) / "blobs";
    for (std::filesystem::recursive_directory_iterator it(blobs, fs_error), end; !fs_error && it != end;
         it.increment(fs_error)) {
        if (!it->is_regular_file(fs_error)) continue;
        const std::string name = utf8_path(it->path().filename());
        if (blob_name(name) && !named.count(name)) remove_file(it->path(), fs_error);
        fs_error.clear();
    }
    return true;
}

} // namespace xbox_save_files
