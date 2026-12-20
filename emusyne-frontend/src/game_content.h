#pragma once
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "helpers/int.h"

// The game content library: a folder of games' title updates and downloadable content, one folder a game
// (the Xbox's and the Xbox 360's alike), each whole in itself. A game's folder can be copied to another
// computer's library, renamed or put inside another folder there and still work: what a file is comes
// from the file itself (its header), never from where it is or what it is called, and the game's choices
// (which update is on, which downloads are off) are kept in the game's folder, in choices_file. When a game
// starts, its console's drive is brought in line with its folder.
namespace game_content {

constexpr const char *choices_file = "emusyne.txt";

// The library's default place: "Game content" in the saves folder.
[[nodiscard]] std::string default_root(const std::string &saves_dir);

// The folder a game's content gets when the library has none of it yet: "<name> [<title ID>]", with the
// characters no file system takes replaced.
[[nodiscard]] std::string folder_name(std::string_view title_name, u32 title_id);

// A game's folder: the deepest folder in the library holding all of the game's files (the library itself
// when one is at its top), however deep the game's own folder was put.
[[nodiscard]] std::string common_folder(const std::string &root, const std::vector<std::string> &files);

// A game's choices, from choices_file in its folder (none there: the newest update, every download on).
//     update = <file name of the update, as in the folder>   or   update = none
//     off = <file or folder name of a download left off>     (one line each)
struct choices {
    bool update_chosen{};
    std::string update; // empty with update_chosen: no update
    std::set<std::string> off;
};
// Read from the nearest choices_file at or above the game's folder within the library; written there (or in
// the game's folder when there is none).
[[nodiscard]] choices read_choices(const std::string &root, const std::string &game_folder);
[[nodiscard]] bool write_choices(const std::string &root, const std::string &game_folder, const choices &chosen,
                                 std::string &error);

} // namespace game_content
