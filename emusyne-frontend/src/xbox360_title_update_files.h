#pragma once
#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "helpers/fatx/fatx.h"
#include "helpers/fatx/xbox360_content.h"

// Xbox 360 title updates on the host's side: a drive image's data partition opened from its file, a
// disc's title read from its image, the library of updates kept on the host (each title's, any number,
// one of them installed on the drive at a time), and XboxUnity, where the Aurora dashboard finds them.
namespace xbox360_title_update_files {

// A raw drive image (the hard_disk resource) as a block device.
struct raw_file_io final : fatx::block_io {
    ~raw_file_io() override;
    [[nodiscard]] bool open(const std::string &path, bool writable, std::string &error);
    bool read(u64 offset, std::span<u8> out) override;
    bool write(u64 offset, std::span<const u8> in) override;
    [[nodiscard]] u64 size() const override { return bytes; }
    [[nodiscard]] bool writable() const override { return can_write; }
    [[nodiscard]] bool flush();

    std::FILE *file{};
    u64 bytes{};
    bool can_write{};
};

// A drive image's data partition (Partition1, where content and title updates live), open.
struct opened_drive {
    raw_file_io io;
    fatx::volume data;
};
[[nodiscard]] std::unique_ptr<opened_drive> open_drive(const std::string &path, bool writable, std::string &error);
// Its writes on the disk.
[[nodiscard]] bool close_drive(opened_drive &drive, std::string &error);

// A disc image's title (.iso, an XISO or a full Redump image; .cci, .cso and .zso as the drive reads them).
[[nodiscard]] bool disc_title(const std::string &path, xbox360_content::execution &out, std::string &error);

// A package file checked and described as a title update (its hashes too).
[[nodiscard]] bool read_title_update(const std::string &path, std::vector<u8> &bytes, xbox360_content::title_update &out,
                                     std::string &error);

// The library: <folder>/<title ID>/<content ID>/<the package's own name>.
struct library_update {
    xbox360_content::title_update update;
    std::string path; // the package on the host
};
// The folder, made if missing: "title updates/xbox360" under base.
[[nodiscard]] std::string library_folder(const std::string &base);
[[nodiscard]] bool list_library(const std::string &folder, std::vector<library_update> &out,
                                std::vector<std::string> &skipped);
// A package into the library (checked first); `out` where it went. One already there is kept.
[[nodiscard]] bool add_to_library(const std::string &folder, const std::vector<u8> &bytes, const std::string &file_name,
                                  library_update &out, std::string &error);
[[nodiscard]] bool remove_from_library(const library_update &u, std::string &error);

// XboxUnity (xboxunity.net), the index the Aurora dashboard uses; no account or key is needed to list
// a title's updates or to download one. TitleUpdateInfo.php?titleid=TTTTTTTT answers JSON, by media ID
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

} // namespace xbox360_title_update_files
