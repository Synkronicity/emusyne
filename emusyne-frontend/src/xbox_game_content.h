#pragma once
#include <string>
#include <vector>

#include "helpers/fatx/fatx.h"
#include "helpers/fatx/xbox_content.h"
#include "helpers/fatx/xbox_save_signing.h"
#include "helpers/int.h"

// The Xbox's game content in the game content library (game_content.h is its plan): each game's downloadable
// content and title updates as folders in the game's folder, as they sit in TDATA\<title id>\ on a console:
// a content folder named for its offer ID (16 hex digits), an update folder named as the game looks for it
// ($u, u, uRF, u803, ...), each holding its files and ContentMeta.xbx (xbox_content.h), which says whose it
// is. A game's E: is brought in line with its folder: the chosen update on (or none), content on unless
// switched off, each ContentMeta.xbx signed for that console. Content on E: the library does not hold is
// left alone.
namespace xbox_game_content {

struct library_item {
    xbox_content::content_meta meta;
    std::string folder;      // its folder on this computer
    std::string game_folder; // the game's folder it is in
    // How the game's choices name it: its path from the game's folder ("$u", "$c/26e9a226137e6e75", "1.5/u803").
    std::string choice_name;
    // Where it goes in TDATA\<title id>\: "$c/<offer id>" (lowercase) or the update folder's own name.
    std::string place;
    bool update{};
    std::vector<std::string> files; // the folder's files, ContentMeta.xbx among them
    u64 bytes{};
    i64 written{}; // ContentMeta.xbx's time (the newest update is the one on when none is chosen)
};

// Every Xbox content and update folder in the library (a few folders deep). A folder holding ContentMeta.xbx
// that is neither named for an offer ID nor an update folder, or whose ContentMeta.xbx does not read, is
// named in `skipped`.
[[nodiscard]] bool list_library(const std::string &root, std::vector<library_item> &out, std::vector<std::string> &skipped);

struct wanted {
    const library_item *update{};
    bool update_none{};
    std::vector<const library_item *> content;
    std::vector<const library_item *> content_off;
};
[[nodiscard]] wanted wanted_for(const std::string &root, const std::vector<library_item> &items, u32 title_id);
// The titles the library holds content of.
[[nodiscard]] std::vector<u32> titles_of(const std::vector<library_item> &items);

// A title's E: brought in line with its game folder for the console with this HDD key (XboxHDKey). `done`
// says what changed, a line each.
[[nodiscard]] bool sync_title(fatx::volume &e, const xbox_saves::key16 &hdd_key, const std::string &root,
                              const std::vector<library_item> &items, u32 title_id, const fatx::times &stamps,
                              std::vector<std::string> &done, std::string &error);
// Every title the library holds, as before an Xbox starts.
[[nodiscard]] bool sync_all(fatx::volume &e, const xbox_saves::key16 &hdd_key, const std::string &root,
                            std::vector<std::string> &done, std::string &error);

// Before an Xbox starts: every title the library holds brought in line on the disk (a .qcow2) while nothing
// holds it, signed for the console whose EEPROM is beside it (<disk>.nvram). A library with no Xbox content
// leaves the disk unopened. (xbox_game_content_disk.cpp: the frontend's, with the Xbox core's EEPROM code.)
[[nodiscard]] bool sync_disk(const std::string &disk_path, const std::string &root, std::vector<std::string> &done,
                             std::string &error);

// A content or update folder from elsewhere copied into its game's folder (made, named "<title> [<id>]",
// when the library has none of the game yet). `title_name` names a new one; empty: the title ID alone.
[[nodiscard]] bool add_folder(const std::string &root, const std::string &folder, const std::string &title_name,
                              library_item &out, std::string &error);
// Content on E: copied into the library (as the folder sits on E:), to keep it or take it to another console.
[[nodiscard]] bool keep_from_disk(fatx::volume &e, const xbox_content::installed_content &content, const std::string &root,
                                  const std::string &title_name, library_item &out, std::string &error);
[[nodiscard]] bool remove_from_library(const library_item &item, std::string &error);

// Whether content on E: is this library item (the same ContentMeta.xbx, however it is signed, in its place).
[[nodiscard]] bool is_item(const xbox_content::installed_content &content, const library_item &item);

[[nodiscard]] fatx::times now_stamps();

} // namespace xbox_game_content
