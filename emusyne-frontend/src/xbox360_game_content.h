#pragma once
#include <atomic>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "helpers/buf.h"
#include "helpers/disc_reader.h"
#include "helpers/fatx/fatx.h"
#include "helpers/fatx/xbox360_content.h"
#include "helpers/qcow2/qcow2_image.h"

// The Xbox 360's game content on the host's side (game_content.h is the library's plan): a drive image's
// data partition opened from its file, a disc's title read from its image, the library's 360 packages (title
// updates and downloadable content, in a folder a game), a game's drive brought in line with its folder,
// and XboxUnity, where the Aurora dashboard finds title updates.
namespace xbox360_game_content {

// A raw drive image (the hard_disk resource) as a block device: the whole file, or `length` bytes of it from
// `offset` (a machine container's disk; 0: to the file's end).
struct raw_file_io final : fatx::block_io {
    ~raw_file_io() override;
    [[nodiscard]] bool open(const std::string &path, bool writable, std::string &error, u64 offset = 0, u64 length = 0);
    bool read(u64 offset, std::span<u8> out) override;
    bool write(u64 offset, std::span<const u8> in) override;
    [[nodiscard]] u64 size() const override { return bytes; }
    [[nodiscard]] bool writable() const override { return can_write; }
    [[nodiscard]] bool flush();

    std::FILE *file{};
    u64 base{};
    u64 bytes{};
    bool can_write{};
};

// A drive's data partition (Partition1, where content and title updates live), open. The drive is an image file, a
// QCOW2 or a raw one, or the disk a loaded machine holds, reached through that machine's own reader: its file is
// locked, and its tables are in the reader's memory.
struct opened_drive {
    std::shared_ptr<void> owner; // the machine's disk, kept open meanwhile
    disc_reader reader;          // it, when the drive is the machine's
    std::unique_ptr<qcow2::image> image;
    std::unique_ptr<fatx::block_io> io;
    raw_file_io *raw{};          // io, when the file is a raw image
    fatx::volume data;
};
// The drive's blocks alone, no partition opened.
[[nodiscard]] std::unique_ptr<opened_drive> open_image(const std::string &path, bool writable, std::string &error,
                                                     u64 offset = 0, u64 length = 0);
[[nodiscard]] std::unique_ptr<opened_drive> open_drive(const std::string &path, bool writable, std::string &error,
                                                     u64 offset = 0, u64 length = 0);
[[nodiscard]] std::unique_ptr<opened_drive> open_drive(const disc_reader &reader, std::shared_ptr<void> owner,
                                                     std::string &error);
// Its writes on the disk.
[[nodiscard]] bool close_drive(opened_drive &drive, std::string &error);
// The same, the free clusters' space given back to the computer first (a QCOW2's file holds what was ever written to it): after
// something was taken off the drive, or a copy to it was called off.
[[nodiscard]] bool close_and_shrink(opened_drive &drive, std::string &error);

// A hard drive as a player sees it: its size, what is free on it, and the titles installed on it (arcade titles, demos).
struct drive_summary {
    u64 bytes{};      // the drive's
    u64 free_bytes{}; // of the partition games go on
    std::vector<xbox360_content::installed_content> titles; // by name
    u32 other_content{}; // title updates and downloads, for the Updates and DLC page
};
[[nodiscard]] bool summarize_drive(opened_drive &drive, drive_summary &out, std::string &error);
// The size a QCOW2 image's drive has, from its header alone; 0 for a file that is none.
[[nodiscard]] u64 drive_image_bytes(const std::string &path);
// A new drive of `bytes`: a sparse QCOW2 with the empty volumes the console expects on it, so that games can go on it before
// the console has ever started from it.
[[nodiscard]] bool create_drive(const std::string &path, u64 bytes, std::string &error);

// open_drive, for a player's choice of drive: one that was made and never started from gets its empty volumes first.
[[nodiscard]] std::unique_ptr<opened_drive> open_drive_for_titles(const std::string &path, bool writable, std::string &error,
                                                                u64 offset = 0, u64 length = 0);

// A title's package put on a drive (xbox360_content::install_title) from its file, the room for it on this computer looked at
// first where the drive is a file that grows (`drive_path`).
[[nodiscard]] xbox360_content::install_result install_title_package(opened_drive &drive, const std::string &drive_path,
                                                                    const std::string &package_path,
                                                                    const xbox360_content::install_progress &tell,
                                                                    xbox360_content::installed_title &out, std::string &error);

// A title of its own in a package file (an Xbox Live Arcade title, a demo), from the package's header; or in a zip, which is
// read where it lies (zip_entry) and never unpacked. Told by the file's size first (a package is whole 4 KiB blocks), then its
// first bytes, so that a scan of a large folder opens few files.
struct title_package {
    u32 title_id{};
    u32 content_type{};
    std::string name; // the display name
    bool console_signed{}; // a CON package, which the system does not start
    xbox360_content::license_summary licenses;
    std::string file_name; // the package's own, in a zip too
    u64 bytes{};           // its size, unpacked
};
[[nodiscard]] bool read_title_package(const std::string &path, title_package &out);
// Such a file as the disc slot's media: its header is all the machine reads of it, so that one in a zip is its header alone,
// and another goes by reference. False when it is not one.
[[nodiscard]] bool add_title_package(multi_file_set &files, const std::string &path);

// A disc image's title (.iso, an XISO or a full Redump image; .cci, .cso and .zso as the drive reads them), or that of a
// title in a package (its default.xex).
[[nodiscard]] bool disc_title(const std::string &path, xbox360_content::execution &out, std::string &error);

// A package file read, checked (its hashes) and described.
[[nodiscard]] bool read_package(const std::string &path, std::vector<u8> &bytes, xbox360_content::content_info &out,
                                std::string &error);

// The library's 360 content: each package with the game folder it is in.
struct library_item {
    xbox360_content::content_info info;
    std::string path;
    std::string game_folder;
};
// Every 360 title update and download in the library (a few folders deep). Files that are not STFS packages
// are passed over; packages of other kinds are named in `skipped`.
[[nodiscard]] bool list_library(const std::string &root, std::vector<library_item> &out, std::vector<std::string> &skipped);
// The folder a title's content goes in: the game folder already holding some of it, else a new one named
// for the game.
[[nodiscard]] std::string game_folder_for(const std::string &root, const std::vector<library_item> &items, u32 title_id,
                                          const std::string &title_name);
// A package into its game's folder (checked first) under its own name; one already there is kept.
[[nodiscard]] bool add_to_library(const std::string &root, const std::vector<u8> &bytes, const std::string &file_name,
                                  library_item &out, std::string &error);
[[nodiscard]] bool remove_from_library(const library_item &item, std::string &error);

// The content of a title the game's folder puts on the drive: its chosen title update (none chosen: the
// newest; "update = none": none) and its downloads not switched off.
struct wanted {
    const library_item *update{};
    bool update_none{};
    std::vector<const library_item *> downloads;
    std::vector<const library_item *> downloads_off;
};
[[nodiscard]] wanted wanted_for(const std::string &root, const std::vector<library_item> &items, u32 title_id);

// A title's drive brought in line with its game folder: the wanted update on (the title's others off),
// the wanted downloads on, those switched off taken off. Content on the drive the library does not hold is
// left alone. `done` says what changed, a line each.
[[nodiscard]] bool sync_title(fatx::volume &data, const std::string &root, const std::vector<library_item> &items,
                              u32 title_id, const fatx::times &stamps, std::vector<std::string> &done, std::string &error);
// Before a 360 starts: the disc's title brought in line on the drive image. Nothing to do (no drive, no disc,
// nothing of the title in the library) is not a failure. A title in a package goes on the drive itself, where the system
// starts it from (once: it stays there).
[[nodiscard]] bool sync_for_disc(const std::string &drive_path, const std::string &disc_path, const std::string &root,
                                 std::vector<std::string> &done, std::string &error, u64 drive_offset = 0,
                                 u64 drive_length = 0);
// The same on a drive that `open` opens, asked only when the library has something of the disc's title.
using drive_opener = std::function<std::unique_ptr<opened_drive>(std::string &error)>;
[[nodiscard]] bool sync_for_disc(const drive_opener &open, const std::string &disc_path, const std::string &root,
                                 std::vector<std::string> &done, std::string &error);
[[nodiscard]] fatx::times now_stamps();

// XboxUnity (xboxunity.net), the index the Aurora dashboard uses; no account or key is needed to list a
// title's updates or to download one. TitleUpdateInfo.php?titleid=TTTTTTTT answers JSON, by media ID
// ({"Type":1,"MediaIDS":[{"MediaID","Updates":[...]}]}) or as a list each with its own MediaID
// ({"Type":2,"Updates":[...]}); each update its TitleUpdateID, Version (the update's number),
// BaseVersion, Size (KiB), hash (its content ID), UploadDate and Name. TitleUpdate.php?tuid=N answers
// the package, its name in Content-Disposition.
namespace xboxunity {
struct offer {
    u32 media_id{};
    std::string id; // TitleUpdateID
    u32 number{};   // Version
    std::string base_version;
    u64 kib{};
    std::string content_id; // hash, 40 hex digits
    std::string uploaded;
    std::string name;
};
[[nodiscard]] std::string list_url(u32 title_id);
[[nodiscard]] std::string download_url(const std::string &update_id);
// The listing's offers, newest first within each media ID.
[[nodiscard]] bool parse_listing(const std::string &json, std::vector<offer> &out, std::string &error);
// A URL fetched to a file with curl (in a thread of the caller's). Headers (for Content-Disposition)
// to headers_path when one is given. False with `error` on failure or when cancel is set.
[[nodiscard]] bool fetch(const std::string &url, const std::string &path, const std::string &headers_path,
                         const std::atomic<bool> *cancel, std::string &error);
// The file name a response's headers give (Content-Disposition), or "" when none fits FATX.
[[nodiscard]] std::string file_name_from_headers(const std::string &headers_path);
} // namespace xboxunity

} // namespace xbox360_game_content
