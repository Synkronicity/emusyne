#pragma once
#include <ctime>
#include <string>
#include <vector>

#include "helpers/fatx/fatx.h"
#include "helpers/int.h"
#include "helpers/sha1.h"

// "Protect my saves": copies of the saves on an Xbox 360's hard drive, kept beside it as ordinary files, for a save a crash or a game
// spoiled. A game's saves are one set for each profile (Content/<profile>/<title ID>/00000001), a profile itself another
// (Content/<profile>/FFFE07D1/00010000). Before a game runs, each set that is not as in its newest backup is copied:
//   <root>/<game> [<title ID>]/<date and time>/backup.txt and the files, numbered as it lists them
// The drive is only read for that. A backup is whole or not there: it is made under another name, its list last, then renamed.
namespace xbox360_save_backups {

constexpr u32 CT_saved_game = 0x00000001;
constexpr size_t KEPT = 10; // backups of a set, of those made before a run and of those made while playing; the oldest go, but for the newest whole one

// Before a run everything is copied as it is. While a game plays, a set is copied once it has saved, and only where every file of it is
// whole by its own hashes (xbox360_content::check_package): one in the middle of being written is left for the next look.
enum class moment : u8 { before_a_run, while_playing };

struct saved_file {
    std::string name;
    u32 size{};
    fatx::times stamps;
    sha1::digest hash{};
};
struct backup {
    std::string folder; // where it is
    std::string game;
    u32 title_id{};
    u32 kind{};         // CT_saved_game, or xbox360_content::CT_profile
    u64 profile{};
    std::string when;   // "2027-01-01 15.26.08", this computer's time: the folder's name
    moment made{};
    bool whole{};       // its files' hashes held as it was made
    std::vector<saved_file> files;
    [[nodiscard]] u64 bytes() const;
    [[nodiscard]] u32 last_written() const; // the newest file's time on the drive (a FATX one)
};

// Every set of saves on the drive that changed since its newest backup, copied. `done` says what, a line each. False with `error`
// where one could not be: the others are made all the same. `unsettled`: sets left out as not whole, while playing.
[[nodiscard]] bool back_up(fatx::volume &data, const std::string &root, std::time_t now, std::vector<std::string> &done, std::string &error,
                           moment made = moment::before_a_run, u32 *unsettled = nullptr);

// The backups there are, the newest first: of one title, or of all (title 0).
[[nodiscard]] std::vector<backup> list(const std::string &root, u32 title_id = 0);

// When the saves on the drive that a backup would replace were written last; 0 where there are none. Later than the backup's
// last_written(): newer saves, for the player to say whether they go.
[[nodiscard]] u32 on_drive_written(fatx::volume &data, const backup &of);

// Whether that set on the drive is whole by its files' own hashes; `error` says what is not.
[[nodiscard]] bool on_drive_whole(fatx::volume &data, const backup &of, std::string &error);

// A backup put back: the drive's set as it was then. What is on the drive now is backed up first, and nothing is written before the
// backup's own files are found whole.
[[nodiscard]] bool restore(fatx::volume &data, const backup &from, const std::string &root, std::time_t now, std::string &error);

} // namespace xbox360_save_backups
