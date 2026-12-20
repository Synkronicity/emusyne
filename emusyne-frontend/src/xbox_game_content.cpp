#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>

#include "game_content.h"
#include "xbox_game_content.h"
#include "xbox_save_files.h"

namespace fs = std::filesystem;

namespace xbox_game_content {

namespace {

bool fail(std::string &error, std::string why) {
    error = std::move(why);
    return false;
}

std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<u8>(c)));
    return s;
}

std::string utf8(const fs::path &p) {
    const std::u8string text = p.u8string();
    return std::string(reinterpret_cast<const char *>(text.data()), text.size());
}

fs::path native(const std::string &path) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t *>(path.data()), path.size()));
}

bool read_host(const fs::path &path, std::vector<u8> &bytes, std::string &error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return fail(error, utf8(path) + " could not be opened");
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    in.seekg(0);
    bytes.resize(static_cast<size_t>(size));
    if (size && !in.read(reinterpret_cast<char *>(bytes.data()), size)) return fail(error, utf8(path) + " could not be read");
    return true;
}

bool write_host(const fs::path &path, std::span<const u8> bytes, std::string &error) {
    const fs::path partial = path.parent_path() / ("." + utf8(path.filename()) + ".partial");
    {
        std::ofstream out(partial, std::ios::binary | std::ios::trunc);
        if (!out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            return fail(error, utf8(path) + " could not be written");
    }
    std::error_code ec;
    fs::rename(partial, path, ec);
    if (ec) return fail(error, utf8(path) + " could not be written");
    return true;
}

// The folder's own name says where it goes on E:.
bool place_of(const std::string &name, std::string &place, bool &update) {
    if (xbox_content::is_offer_id(name)) {
        place = "$c/" + lower(name);
        update = false;
        return true;
    }
    if (xbox_content::is_update_folder(name)) {
        place = name;
        update = true;
        return true;
    }
    return false;
}

// The folder a content folder's game folder is found from: its parent, or above a "$c" folder.
fs::path above(const fs::path &folder) {
    fs::path parent = folder.parent_path();
    const std::string name = lower(utf8(parent.filename()));
    if (name == "$c" || name == "c") parent = parent.parent_path();
    return parent;
}

std::string tdata_path(u32 title_id, const std::string &place) { return xbox_content::title_folder(title_id) + "/" + place; }

bool same_path(const std::string &a, const std::string &b) { return lower(a) == lower(b); }

// The title an E: folder (TDATA/<title id>/...) is of.
bool title_of_folder(const std::string &folder, u32 &title) {
    if (folder.size() < 14 || lower(folder.substr(0, 6)) != "tdata/") return false;
    char *end = nullptr;
    const std::string id = folder.substr(6, 8);
    title = static_cast<u32>(std::strtoul(id.c_str(), &end, 16));
    return end == id.c_str() + 8;
}

// Where a folder of this content goes in the library: the game's folder (made when the library has none of
// it), under the folder's own name; somewhere beside it when that name holds other content already.
bool destination(const std::string &root, const xbox_content::content_meta &meta, const std::string &name,
                 const std::string &title_name, fs::path &out, std::optional<library_item> &already, std::string &error) {
    already.reset();
    std::vector<library_item> items;
    std::vector<std::string> skipped;
    static_cast<void>(list_library(root, items, skipped));
    fs::path game;
    for (const library_item &item : items) {
        if (item.meta.title_id != meta.title_id) continue;
        if (item.meta.content_id == meta.content_id) {
            already = item;
            return true;
        }
        if (game.empty()) game = native(item.game_folder);
    }
    if (game.empty()) game = native(root) / native(game_content::folder_name(title_name, meta.title_id));
    out = game / native(name);
    std::error_code ec;
    for (u32 n = 1; fs::exists(out, ec); ++n) {
        std::string label = meta.name.empty() ? std::string("Content") : meta.name;
        for (char &c : label)
            if (std::string_view("/\\:*?\"<>|").find(c) != std::string_view::npos || u8(c) < 0x20) c = '_';
        out = game / native(n == 1 ? label : label + " " + std::to_string(n)) / native(name);
    }
    fs::create_directories(out, ec);
    if (ec) return fail(error, utf8(out) + " could not be made");
    return true;
}

} // namespace

bool list_library(const std::string &root, std::vector<library_item> &out, std::vector<std::string> &skipped) {
    out.clear();
    skipped.clear();
    std::error_code ec;
    const fs::path base = native(root);
    if (!fs::is_directory(base, ec)) return true;
    for (fs::recursive_directory_iterator it(base, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::string name = utf8(it->path().filename());
        if (!it->is_directory(ec)) continue;
        if (name.starts_with(".")) {
            it.disable_recursion_pending();
            continue;
        }
        if (it.depth() >= 5) it.disable_recursion_pending();
        fs::path meta_path;
        library_item item;
        for (const fs::directory_entry &f : fs::directory_iterator(it->path(), ec)) {
            const std::string file = utf8(f.path().filename());
            if (!f.is_regular_file(ec) || file.starts_with(".") || file == game_content::choices_file) continue;
            if (lower(file) == lower(std::string(xbox_content::meta_name))) meta_path = f.path();
            item.files.push_back(file);
            item.bytes += f.file_size(ec);
        }
        if (meta_path.empty()) continue;
        it.disable_recursion_pending(); // a content folder's files are all at its top
        std::vector<u8> bytes;
        std::string why;
        if (!read_host(meta_path, bytes, why) || !xbox_content::read_meta(bytes, item.meta, why)) {
            skipped.push_back(utf8(it->path()) + ": " + why);
            continue;
        }
        if (!place_of(name, item.place, item.update)) {
            skipped.push_back(utf8(it->path()) + ": an Xbox content folder is named for its offer ID (16 hex digits), "
                                                 "an update folder as the game looks for it ($u, u, u803, ...)");
            continue;
        }
        item.folder = utf8(it->path());
        item.written = static_cast<i64>(fs::last_write_time(meta_path, ec).time_since_epoch().count());
        std::sort(item.files.begin(), item.files.end());
        out.push_back(std::move(item));
    }
    // Each title's folder: the deepest holding all of its folders (above "$c" where they sit in one).
    std::map<u32, std::vector<std::string>> places;
    for (const library_item &item : out) places[item.meta.title_id].push_back(utf8(above(native(item.folder)) / "x"));
    for (library_item &item : out) {
        item.game_folder = game_content::common_folder(root, places[item.meta.title_id]);
        item.choice_name = fs::weakly_canonical(native(item.folder), ec).lexically_relative(native(item.game_folder)).generic_string();
    }
    std::sort(out.begin(), out.end(), [](const library_item &a, const library_item &b) {
        if (a.meta.title_id != b.meta.title_id) return a.meta.title_id < b.meta.title_id;
        if (a.update != b.update) return a.update; // updates first
        if (a.update && a.written != b.written) return a.written > b.written; // the newest first
        return a.choice_name < b.choice_name;
    });
    return true;
}

wanted wanted_for(const std::string &root, const std::vector<library_item> &items, u32 title_id) {
    wanted out;
    std::string folder;
    std::vector<const library_item *> updates;
    for (const library_item &item : items) {
        if (item.meta.title_id != title_id) continue;
        if (folder.empty()) folder = item.game_folder;
        if (item.update) updates.push_back(&item);
    }
    if (folder.empty()) return out;
    const game_content::choices chosen = game_content::read_choices(root, folder);
    if (chosen.update_chosen && chosen.update.empty()) {
        out.update_none = true;
    } else {
        for (const library_item *u : updates) // the newest first
            if (!chosen.update_chosen || u->choice_name == chosen.update) {
                out.update = u;
                break;
            }
        if (!out.update && !updates.empty()) out.update = updates.front(); // the chosen one gone: the newest
    }
    for (const library_item &item : items)
        if (item.meta.title_id == title_id && !item.update)
            (chosen.off.count(item.choice_name) ? out.content_off : out.content).push_back(&item);
    return out;
}

std::vector<u32> titles_of(const std::vector<library_item> &items) {
    std::vector<u32> out;
    for (const library_item &item : items)
        if (std::find(out.begin(), out.end(), item.meta.title_id) == out.end()) out.push_back(item.meta.title_id);
    return out;
}

bool is_item(const xbox_content::installed_content &content, const library_item &item) {
    return content.meta.content_id == item.meta.content_id && same_path(content.folder, tdata_path(item.meta.title_id, item.place));
}

bool sync_title(fatx::volume &e, const xbox_saves::key16 &hdd_key, const std::string &root, const std::vector<library_item> &items,
                u32 title_id, const fatx::times &stamps, std::vector<std::string> &done, std::string &error) {
    const wanted want = wanted_for(root, items, title_id);
    std::vector<xbox_content::installed_content> there;
    std::vector<std::string> skipped;
    if (!xbox_content::list_installed(e, &hdd_key, there, skipped, error)) return false;
    const auto found = [&](const library_item &item) -> const xbox_content::installed_content * {
        for (const xbox_content::installed_content &c : there)
            if (is_item(c, item)) return &c;
        return nullptr;
    };
    std::vector<const library_item *> on;
    if (want.update) on.push_back(want.update);
    on.insert(on.end(), want.content.begin(), want.content.end());
    // What comes off first (room for what goes on).
    for (const library_item &item : items) {
        if (item.meta.title_id != title_id || std::find(on.begin(), on.end(), &item) != on.end() || !found(item)) continue;
        const std::string at = tdata_path(title_id, item.place);
        if (!xbox_content::remove(e, at, error)) return false;
        done.push_back("off E: " + at);
    }
    for (const library_item *item : on) {
        const std::string at = tdata_path(title_id, item->place);
        const xbox_content::installed_content *c = found(*item);
        if (c && c->signed_here) continue;
        if (c) {
            // There, signed for another console: signed again.
            std::vector<u8> meta;
            const std::string path = at + "/" + std::string(xbox_content::meta_name);
            if (!e.read(path, meta)) return fail(error, path + ": " + e.error());
            if (!xbox_content::sign(meta, hdd_key, error)) return false;
            if (!e.write_file(path, meta, stamps)) return fail(error, path + ": " + e.error());
            done.push_back("signed for this console: E: " + at);
            continue;
        }
        const fs::path folder = native(item->folder);
        const auto read = [&folder](const std::string &name, std::vector<u8> &bytes, std::string &why) {
            return read_host(folder / native(name), bytes, why);
        };
        if (!xbox_content::install(e, at, item->files, read, hdd_key, stamps, error)) return false;
        done.push_back("on E: " + at);
    }
    return true;
}

bool sync_all(fatx::volume &e, const xbox_saves::key16 &hdd_key, const std::string &root, std::vector<std::string> &done,
              std::string &error) {
    done.clear();
    std::vector<library_item> items;
    std::vector<std::string> skipped;
    if (root.empty() || !list_library(root, items, skipped)) return true;
    const fatx::times stamps = now_stamps();
    for (const u32 title : titles_of(items))
        if (!sync_title(e, hdd_key, root, items, title, stamps, done, error)) return false;
    return true;
}

bool add_folder(const std::string &root, const std::string &folder, const std::string &title_name, library_item &out,
                std::string &error) {
    const fs::path from = native(folder);
    const std::string name = utf8(from.filename().empty() ? from.parent_path().filename() : from.filename());
    std::vector<u8> bytes;
    xbox_content::content_meta meta;
    std::string place;
    bool update = false;
    if (!read_host(from / native(std::string(xbox_content::meta_name)), bytes, error)) return false;
    if (!xbox_content::read_meta(bytes, meta, error)) return false;
    if (!place_of(name, place, update))
        return fail(error, "\"" + name + "\" is neither an offer ID (16 hex digits) nor an update folder ($u, u...)");
    fs::path to;
    std::optional<library_item> already;
    if (!destination(root, meta, name, title_name, to, already, error)) return false;
    if (already) {
        out = *already;
        return true;
    }
    std::error_code ec;
    for (const fs::directory_entry &f : fs::directory_iterator(from, ec)) {
        const std::string file = utf8(f.path().filename());
        if (!f.is_regular_file(ec) || file.starts_with(".")) continue;
        if (!fatx::valid_name(file)) return fail(error, "\"" + file + "\" is not a name the Xbox's disk takes");
        fs::copy_file(f.path(), to / f.path().filename(), fs::copy_options::overwrite_existing, ec);
        if (ec) return fail(error, utf8(to / f.path().filename()) + " could not be written");
    }
    std::vector<library_item> items;
    std::vector<std::string> skipped;
    static_cast<void>(list_library(root, items, skipped));
    for (const library_item &item : items)
        if (item.meta.content_id == meta.content_id) {
            out = item;
            return true;
        }
    return fail(error, utf8(to) + " is not found in the library after the copy");
}

bool keep_from_disk(fatx::volume &e, const xbox_content::installed_content &content, const std::string &root,
                    const std::string &title_name, library_item &out, std::string &error) {
    const size_t slash = content.folder.rfind('/');
    const std::string name = content.folder.substr(slash + 1);
    fs::path to;
    std::optional<library_item> already;
    if (!destination(root, content.meta, name, title_name, to, already, error)) return false;
    if (already) {
        out = *already;
        return true;
    }
    std::vector<fatx::entry> files;
    if (!e.list(content.folder, files)) return fail(error, content.folder + ": " + e.error());
    std::vector<u8> bytes;
    for (const fatx::entry &f : files) {
        if (f.directory()) continue;
        if (!e.read(content.folder + "/" + f.name, bytes)) return fail(error, content.folder + "/" + f.name + ": " + e.error());
        if (!write_host(to / native(f.name), bytes, error)) return false;
    }
    std::vector<library_item> items;
    std::vector<std::string> skipped;
    static_cast<void>(list_library(root, items, skipped));
    for (const library_item &item : items)
        if (item.meta.content_id == content.meta.content_id) {
            out = item;
            return true;
        }
    return fail(error, utf8(to) + " is not found in the library after the copy");
}

bool remove_from_library(const library_item &item, std::string &error) {
    std::error_code ec;
    fs::remove_all(native(item.folder), ec);
    if (ec) return fail(error, item.folder + " could not be removed");
    return true;
}

fatx::times now_stamps() {
    const u32 stamp = xbox_save_files::fatx_time_of(std::time(nullptr));
    return {stamp, stamp, stamp};
}

} // namespace xbox_game_content
