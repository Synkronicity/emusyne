#include "xbox360_save_backups.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

#include "game_content.h"
#include "helpers/fatx/xbox360_content.h"
#include "qcow2_host.h"
#include "xbox360_game_content.h"

namespace fs = std::filesystem;

namespace xbox360_save_backups {

namespace {

constexpr char LIST[] = "backup.txt", FIRST_LINE[] = "emusyne xbox 360 saves 1";
constexpr u32 PROFILE_TITLE = 0xFFFE07D1;

bool fail(std::string &error, std::string why) {
    error = std::move(why);
    return false;
}

std::string hex(u64 v, int digits) {
    char text[20];
    std::snprintf(text, sizeof text, "%0*llX", digits, static_cast<unsigned long long>(v));
    return text;
}

bool parse_hex(std::string_view text, u64 &v) {
    const auto [end, failed] = std::from_chars(text.data(), text.data() + text.size(), v, 16);
    return failed == std::errc{} && end == text.data() + text.size() && !text.empty();
}

std::string digest_text(const sha1::digest &d) {
    std::string text;
    for (const u8 b : d) text += hex(b, 2);
    return text;
}

// A backup's file on the computer: its number and the drive's name as far as the computer's file systems take it.
std::string host_name(size_t index, const std::string &name) {
    std::string text = (index < 9 ? "0" : "") + std::to_string(index + 1) + " ";
    for (const char c : name) text += std::string_view("/\\:*?\"<>|").find(c) != std::string_view::npos || static_cast<u8>(c) < 0x20 ? '_' : c;
    while (text.back() == '.' || text.back() == ' ') text.pop_back();
    return text;
}

std::string stamp_text(std::time_t now) {
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char text[32];
    std::strftime(text, sizeof text, "%Y-%m-%d %H.%M.%S", &local);
    return text;
}

std::string folder_on_drive(const backup &b) {
    return "Content/" + hex(b.profile, 16) + "/" + hex(b.title_id, 8) + "/" + hex(b.kind, 8);
}

bool read_list(const fs::path &folder, backup &out) {
    std::ifstream in(folder / LIST, std::ios::binary);
    std::string line;
    if (!std::getline(in, line) || line != FIRST_LINE) return false;
    out = {};
    bool ended = false;
    while (std::getline(in, line)) {
        std::istringstream words(line);
        std::string key, value;
        words >> key;
        u64 v = 0;
        if (key == "game") out.game = line.size() > 5 ? line.substr(5) : "";
        else if (key == "title" && words >> value && parse_hex(value, v)) out.title_id = static_cast<u32>(v);
        else if (key == "kind" && words >> value && parse_hex(value, v)) out.kind = static_cast<u32>(v);
        else if (key == "profile" && words >> value && parse_hex(value, v)) out.profile = v;
        else if (key == "made") out.made = line == "made while playing" ? moment::while_playing : moment::before_a_run;
        else if (key == "whole") out.whole = line == "whole yes";
        else if (key == "file") {
            saved_file f;
            std::string hash;
            if (!(words >> f.size >> f.stamps.created >> f.stamps.written >> f.stamps.accessed >> hash) || hash.size() != 2 * f.hash.size()) return false;
            for (size_t i = 0; i < f.hash.size(); ++i) {
                if (!parse_hex(std::string_view(hash).substr(2 * i, 2), v)) return false;
                f.hash[i] = static_cast<u8>(v);
            }
            words.get();
            std::getline(words, f.name);
            if (!fatx::valid_name(f.name)) return false;
            out.files.push_back(std::move(f));
        } else if (key == "end") ended = true;
    }
    out.folder = folder.string();
    out.when = folder.filename().string();
    return ended && out.title_id && out.profile && !out.files.empty() &&
           (out.kind == CT_saved_game || (out.kind == xbox360_content::CT_profile && out.title_id == PROFILE_TITLE));
}

bool same_set(const backup &a, const backup &b) { return a.title_id == b.title_id && a.kind == b.kind && a.profile == b.profile; }

// The sets on the drive, their files with no hash yet.
bool sets_on_drive(fatx::volume &data, std::vector<backup> &out, std::string &error) {
    out.clear();
    std::vector<fatx::entry> profiles, titles, files;
    if (fatx::entry content; !data.stat("Content", content)) return true; // never used
    if (!data.list("Content", profiles)) return fail(error, data.error());
    for (const fatx::entry &p : profiles) {
        backup set;
        if (!p.directory() || p.name.size() != 16 || !parse_hex(p.name, set.profile) || !set.profile) continue; // (0: what all share)
        if (!data.list("Content/" + p.name, titles)) return fail(error, data.error());
        for (const fatx::entry &t : titles) {
            u64 id = 0;
            if (!t.directory() || t.name.size() != 8 || !parse_hex(t.name, id)) continue;
            set.title_id = static_cast<u32>(id);
            set.kind = set.title_id == PROFILE_TITLE ? xbox360_content::CT_profile : CT_saved_game;
            set.files.clear();
            if (fatx::entry folder; !data.stat(folder_on_drive(set), folder) || !folder.directory()) continue;
            if (!data.list(folder_on_drive(set), files)) return fail(error, data.error());
            for (const fatx::entry &f : files)
                if (!f.directory()) set.files.push_back({f.name, f.size, f.stamps, {}});
            if (!set.files.empty()) out.push_back(set);
        }
    }
    return true;
}

// As the newest backup has it, by what the drive's folder says: nothing read.
bool untouched(const backup &now, const backup &then) {
    return std::equal(now.files.begin(), now.files.end(), then.files.begin(), then.files.end(), [](const saved_file &a, const saved_file &b) {
        return a.name == b.name && a.size == b.size && a.stamps.written == b.stamps.written;
    });
}

bool whole_bytes(const std::vector<u8> &bytes, std::string &error) {
    return xbox360_content::check_package(
        [&bytes](u64 offset, std::span<u8> out) {
            if (offset > bytes.size() || out.size() > bytes.size() - offset) return false;
            std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(offset), out.size(), out.begin());
            return true;
        },
        bytes.size(), error);
}

enum class copied { yes, same, unsettled, failed };
copied copy_set(fatx::volume &data, backup set, const backup *newest, const std::string &root, std::time_t now, std::string &made, std::string &error) {
    const auto fail = [&](std::string &to, std::string why) {
        to = std::move(why);
        return copied::failed;
    };
    set.whole = true;
    std::vector<std::vector<u8>> contents(set.files.size());
    bool same = newest && newest->files.size() == set.files.size();
    for (size_t i = 0; i < set.files.size(); ++i) {
        if (!data.read(folder_on_drive(set) + "/" + set.files[i].name, contents[i])) return fail(error, set.files[i].name + ": " + data.error());
        if (std::string what; !whole_bytes(contents[i], what)) {
            if (set.made == moment::while_playing) return copied::unsettled;
            set.whole = false;
        }
        set.files[i].hash = sha1::hash(contents[i]);
        same = same && newest->files[i].name == set.files[i].name && newest->files[i].hash == set.files[i].hash;
        xbox360_content::package_header header;
        std::string why;
        if (set.game.empty() && set.kind == CT_saved_game && xbox360_content::read_package_header(contents[i], header, why)) set.game = header.title_name;
    }
    if (same) return copied::same; // written again with what it held
    if (set.kind == xbox360_content::CT_profile) set.game = "Profile";
    std::error_code ec;
    const fs::path games = fs::path(root) / game_content::folder_name(set.game, set.title_id);
    fs::create_directories(games, ec);
    if (ec) return fail(error, "its folder could not be made: " + ec.message());
    constexpr u64 MARGIN = u64{64} << 20;
    if (const fs::space_info space = fs::space(games, ec); !ec && space.available < set.bytes() + MARGIN)
        return fail(error, "this computer has only " + std::to_string(space.available >> 20) + " MB free where the backups are");
    fs::path folder = games / stamp_text(now);
    for (int n = 2; fs::exists(folder, ec); ++n) folder = games / (stamp_text(now) + " " + std::to_string(n));
    fs::path partial = folder;
    partial += ".partial";
    fs::remove_all(partial, ec); // (one of this same second that was cut off)
    fs::create_directories(partial, ec);
    std::string list = std::string(FIRST_LINE) + "\ngame " + set.game + "\ntitle " + hex(set.title_id, 8) + "\nkind " + hex(set.kind, 8) + "\nprofile " +
                       hex(set.profile, 16) + "\nmade " + (set.made == moment::while_playing ? "while playing" : "before a run") + "\nwhole " +
                       (set.whole ? "yes" : "no") + "\n";
    bool ok = !ec;
    if (!ok) error = "its folder could not be made: " + ec.message();
    for (size_t i = 0; ok && i < set.files.size(); ++i) {
        const saved_file &f = set.files[i];
        ok = qcow2_host::save_file((partial / host_name(i, f.name)).string(), contents[i], error);
        list += "file " + std::to_string(f.size) + " " + std::to_string(f.stamps.created) + " " + std::to_string(f.stamps.written) + " " +
                std::to_string(f.stamps.accessed) + " " + digest_text(f.hash) + " " + f.name + "\n";
    }
    list += "end\n";
    ok = ok && qcow2_host::save_file((partial / LIST).string(), {reinterpret_cast<const u8 *>(list.data()), list.size()}, error);
    if (ok) {
        fs::rename(partial, folder, ec);
        if (ec) ok = false, error = "it could not be given its name: " + ec.message();
    }
    if (!ok) {
        std::error_code ignored;
        fs::remove_all(partial, ignored); // (made here a moment ago)
        return copied::failed;
    }
    made = (set.game.empty() ? hex(set.title_id, 8) : set.game) + ": " + std::to_string(set.files.size()) + (set.files.size() == 1 ? " file" : " files") + " backed up" +
           (set.whole ? "" : ", not whole by its own hashes");
    return copied::yes;
}

// The oldest of a set beyond KEPT; never its newest whole one, which damaged ones after it would push out.
void prune(const std::string &root, const backup &set) {
    size_t n = 0;
    bool whole_kept = false;
    for (const backup &b : list(root, set.title_id)) {
        if (!same_set(b, set) || b.made != set.made) continue;
        const bool newest_whole = b.whole && !std::exchange(whole_kept, true);
        if (++n <= KEPT || newest_whole) continue;
        std::error_code ec;
        fs::remove_all(b.folder, ec);
    }
}

} // namespace

u64 backup::bytes() const {
    u64 n = 0;
    for (const saved_file &f : files) n += f.size;
    return n;
}

u32 backup::last_written() const {
    u32 newest = 0;
    for (const saved_file &f : files) newest = std::max(newest, f.stamps.written);
    return newest;
}

std::vector<backup> list(const std::string &root, u32 title_id) {
    std::vector<backup> out;
    std::error_code ec;
    for (const fs::directory_entry &game : fs::directory_iterator(root, ec)) {
        std::error_code not_folder;
        if (!game.is_directory(not_folder)) continue;
        if (title_id && game.path().filename().string().find("[" + hex(title_id, 8) + "]") == std::string::npos) continue;
        for (const fs::directory_entry &one : fs::directory_iterator(game.path(), not_folder))
            if (backup b; one.is_directory(not_folder) && one.path().extension() != ".partial" && read_list(one.path(), b) && (!title_id || b.title_id == title_id))
                out.push_back(std::move(b));
    }
    std::sort(out.begin(), out.end(), [](const backup &a, const backup &b) { return a.when != b.when ? a.when > b.when : a.folder < b.folder; });
    return out;
}

bool back_up(fatx::volume &data, const std::string &root, std::time_t now, std::vector<std::string> &done, std::string &error, moment made_at,
             u32 *unsettled) {
    if (unsettled) *unsettled = 0;
    done.clear();
    error.clear();
    std::vector<backup> sets;
    if (data.kind() != fatx::family::xbox360) return fail(error, "not an Xbox 360's hard drive");
    if (!sets_on_drive(data, sets, error)) return false;
    const std::vector<backup> there = list(root);
    bool ok = true;
    for (backup &set : sets) {
        set.made = made_at;
        const auto newest = std::find_if(there.begin(), there.end(), [&](const backup &b) { return same_set(b, set); });
        if (newest != there.end() && untouched(set, *newest)) continue;
        std::string made, why;
        switch (copy_set(data, set, newest == there.end() ? nullptr : &*newest, root, now, made, why)) {
        case copied::yes:
            done.push_back(made);
            prune(root, set);
            break;
        case copied::same: break;
        case copied::unsettled:
            if (unsettled) ++*unsettled;
            break;
        case copied::failed:
            ok = false;
            if (error.empty()) error = why;
            break;
        }
    }
    return ok;
}

u32 on_drive_written(fatx::volume &data, const backup &of) {
    std::vector<backup> sets;
    std::string ignored;
    if (!sets_on_drive(data, sets, ignored)) return 0;
    for (const backup &set : sets)
        if (same_set(set, of)) return set.last_written();
    return 0;
}

bool on_drive_whole(fatx::volume &data, const backup &of, std::string &error) {
    std::vector<fatx::entry> files;
    if (!data.list(folder_on_drive(of), files)) return fail(error, data.error());
    for (const fatx::entry &f : files) {
        if (f.directory()) continue;
        std::vector<u8> bytes;
        if (!data.read(folder_on_drive(of) + "/" + f.name, bytes)) return fail(error, f.name + ": " + data.error());
        if (std::string why; !whole_bytes(bytes, why)) return fail(error, f.name + ": " + why);
    }
    return true;
}

bool restore(fatx::volume &data, const backup &from, const std::string &root, std::time_t now, std::string &error) {
    std::vector<std::vector<u8>> contents(from.files.size());
    for (size_t i = 0; i < from.files.size(); ++i) {
        std::ifstream in(fs::path(from.folder) / host_name(i, from.files[i].name), std::ios::binary);
        contents[i].resize(from.files[i].size);
        if (!in.read(reinterpret_cast<char *>(contents[i].data()), static_cast<std::streamsize>(contents[i].size())) || in.peek() != EOF ||
            sha1::hash(contents[i]) != from.files[i].hash)
            return fail(error, "the backup's " + from.files[i].name + " is damaged or missing");
    }
    std::vector<std::string> done;
    if (std::string why; !back_up(data, root, now, done, why)) return fail(error, "the saves on the drive could not be backed up first: " + why);
    const std::string folder = folder_on_drive(from);
    const fatx::times stamps = xbox360_game_content::now_stamps();
    if (!data.make_directories(folder, stamps)) return fail(error, data.error());
    for (size_t i = 0; i < from.files.size(); ++i)
        if (!data.write_file(folder + "/" + from.files[i].name, contents[i], from.files[i].stamps)) return fail(error, from.files[i].name + ": " + data.error());
    // Saves made since then are not of that time (they are in the backup made above).
    std::vector<fatx::entry> there;
    if (!data.list(folder, there)) return fail(error, data.error());
    for (const fatx::entry &e : there) {
        if (e.directory() || std::any_of(from.files.begin(), from.files.end(), [&](const saved_file &f) { return fatx::same_name(f.name, e.name); })) continue;
        if (!data.remove(folder + "/" + e.name)) return fail(error, e.name + ": " + data.error());
    }
    return data.flush() || fail(error, data.error());
}

} // namespace xbox360_save_backups
