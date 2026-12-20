#include <cstdio>
#include <filesystem>
#include <fstream>

#include "game_content.h"

namespace fs = std::filesystem;

namespace game_content {

namespace {

std::string trimmed(std::string s) {
    const size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    const size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

} // namespace

std::string default_root(const std::string &saves_dir) { return (fs::path(saves_dir) / "Game content").string(); }

std::string folder_name(std::string_view title_name, u32 title_id) {
    std::string name;
    for (const char c : title_name) name += (std::string_view("/\\:*?\"<>|").find(c) != std::string_view::npos || u8(c) < 0x20) ? '_' : c;
    name = trimmed(name);
    while (!name.empty() && (name.back() == '.' || name.back() == ' ')) name.pop_back();
    char id[16];
    std::snprintf(id, sizeof id, "[%08X]", title_id);
    return name.empty() ? std::string(id) : name + " " + id;
}

std::string common_folder(const std::string &root, const std::vector<std::string> &files) {
    std::error_code ec;
    const fs::path base = fs::weakly_canonical(root, ec);
    fs::path common;
    bool first = true;
    for (const std::string &file : files) {
        const fs::path folder = fs::weakly_canonical(file, ec).parent_path();
        if (first) {
            common = folder;
            first = false;
            continue;
        }
        fs::path shared;
        for (auto a = common.begin(), b = folder.begin(); a != common.end() && b != folder.end() && *a == *b; ++a, ++b)
            shared /= *a;
        common = shared;
    }
    const fs::path relative = common.lexically_relative(base);
    if (first || relative.empty() || relative == "." || *relative.begin() == "..") return base.string();
    return common.string();
}

namespace {

// The folder whose choices_file applies to a game: the nearest at or above its folder within the library.
fs::path choices_folder(const std::string &root, const std::string &game_folder) {
    std::error_code ec;
    const fs::path base = fs::weakly_canonical(root, ec);
    for (fs::path at = fs::weakly_canonical(game_folder, ec);; at = at.parent_path()) {
        if (fs::exists(at / choices_file, ec)) return at;
        const fs::path relative = at.lexically_relative(base);
        if (relative.empty() || relative == "." || *relative.begin() == ".." || at == at.parent_path()) break;
    }
    return game_folder;
}

} // namespace

choices read_choices(const std::string &root, const std::string &game_folder) {
    choices out;
    std::ifstream in(choices_folder(root, game_folder) / choices_file);
    std::string line;
    while (std::getline(in, line)) {
        line = trimmed(line);
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = trimmed(line.substr(0, eq)), value = trimmed(line.substr(eq + 1));
        if (key == "update") {
            out.update_chosen = true;
            out.update = value == "none" ? std::string() : value;
        } else if (key == "off" && !value.empty()) {
            out.off.insert(value);
        }
    }
    return out;
}

bool write_choices(const std::string &root, const std::string &game_folder, const choices &chosen, std::string &error) {
    const fs::path folder = choices_folder(root, game_folder);
    const fs::path path = folder / choices_file, partial = folder / ".emusyne.txt.partial";
    {
        std::ofstream out(partial, std::ios::trunc);
        out << "# Emusyne: this game's title updates and downloadable content are the files in this folder.\n"
               "# Copy the folder to another computer's game content library to take them along.\n"
               "# update: the title update put on the console's drive when the game starts (none: no update).\n"
               "# off: downloadable content kept off the drive (one line each).\n";
        if (chosen.update_chosen) out << "update = " << (chosen.update.empty() ? "none" : chosen.update) << "\n";
        for (const std::string &name : chosen.off) out << "off = " << name << "\n";
        if (!out) {
            error = path.string() + " could not be written";
            return false;
        }
    }
    std::error_code ec;
    fs::rename(partial, path, ec);
    if (ec) {
        error = path.string() + " could not be written";
        return false;
    }
    return true;
}

} // namespace game_content
