#pragma once
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "helpers/fatx/fatx.h"
#include "helpers/int.h"
#include "helpers/sha1.h"

// Xbox 360 content as the system software keeps it: a disc's title (its default.xex), STFS packages
// (CON, LIVE, PIRS: profiles, downloads, title updates), and the title updates and downloadable content
// on a drive's data partition, where the system finds them: a title update's default.xexp is loaded over
// the title's default.xex when the title starts, downloadable content is mounted when the title asks for
// it. Nothing here patches a title.
//
// Sources (documentation only): Free60's STFS, XEX and XDVDFS pages. An STFS package is a header (its
// size at 340h; the content ID at 32Ch, the SHA-1 of the header from 344h to that size rounded up to
// 4 KiB; the content type, media ID, version, base version and title ID from 344h; the volume
// descriptor at 379h; display and title names in UTF-16), then 4 KiB blocks from that rounded size.
// A read-only package keeps one hash table a level (0x18-byte entries: a block's SHA-1, its state, the
// next block). Each 0xAA data blocks follow their level-0 table; each 0x70E4 their level-1 table (the
// first after the first group); past that one level-2 table (after the first 0x70E4) heads the level-1
// tables. The descriptor carries the top table's hash. The file table is 40h-byte entries: the name, its
// length and flags (40h contiguous, 80h folder), blocks, first block, parent, size.
namespace xbox360_content {

// A byte reader over a file or an image: offset, out. False when the bytes are not there.
using reader = std::function<bool(u64 offset, std::span<u8> out)>;

// A version as the XEX keeps one: major 4 bits, minor 4, build 16, QFE 8.
[[nodiscard]] std::string version_text(u32 version);

// The execution info of an XEX2 header (optional header 00040006h).
struct execution {
    u32 media_id{};
    u32 version{};
    u32 base_version{};
    u32 title_id{};
    u8 disc_number{};
    u8 disc_count{};
};
[[nodiscard]] bool read_execution(std::span<const u8> header, execution &out, std::string &error);
// The versions an XEX2 patch (a default.xexp) takes a title from and to: its delta patch descriptor
// (optional header 000005FFh: size, target version, source version).
[[nodiscard]] bool read_patch_versions(std::span<const u8> header, u32 &target, u32 &source, std::string &error);

// A disc's title: default.xex in the root of its game partition's XDVDFS volume. `read` reads the
// game partition (an XISO's whole file; a full image's from its game partition's start).
[[nodiscard]] bool read_disc_title(const reader &read, u64 partition_bytes, execution &out, std::string &error);

constexpr u32 CT_marketplace = 0x00000002; // downloadable content
constexpr u32 CT_profile = 0x00010000;
constexpr u32 CT_title_update = 0x000B0000;

struct package_header {
    std::string magic; // "CON ", "LIVE" or "PIRS"
    u32 header_size{};
    sha1::digest content_id{};
    u32 content_type{};
    u32 media_id{};
    u32 version{};
    u32 base_version{};
    u32 title_id{};
    std::string display_name;
    std::string title_name;
};
// The header of an STFS package: its first 8 KiB.
constexpr u32 PACKAGE_HEADER_BYTES = 0x2000;
[[nodiscard]] bool read_package_header(std::span<const u8> head, package_header &out, std::string &error);

struct package_file {
    std::string path;
    u32 size{};
    u32 first_block{};
    u32 blocks{};
    bool contiguous{};
};
// A read-only STFS package (one hash table a level), read through `read`.
struct package {
    package_header header;
    std::vector<package_file> files;

    [[nodiscard]] bool open(reader read, u64 size, std::string &error);
    // A file's first max_bytes (all of it by default).
    [[nodiscard]] bool read_file(const package_file &file, std::vector<u8> &out, std::string &error,
                                 u64 max_bytes = ~0ull) const;
    [[nodiscard]] const package_file *find(std::string_view path) const;
    // The header against its content ID, the descriptor's top hash, and every block's hash down the
    // tables. The signature over the header is the console's to check.
    [[nodiscard]] bool verify(std::string &error) const;

private:
    reader read;
    u64 bytes{};
    u64 base{};
    u32 allocated{};
    [[nodiscard]] u64 data_block(u32 block) const;
    [[nodiscard]] u64 level0_table(u32 block) const;
    [[nodiscard]] u64 level1_table(u32 index) const;
    [[nodiscard]] u64 level2_table() const;
    [[nodiscard]] bool block(u64 backing, std::span<u8> out, std::string &error) const;
    [[nodiscard]] bool next_block(u32 block, u32 &next, std::string &error) const;
};

// What a package of a title's content is: a title update or downloadable content. A title update's also
// the versions its default.xexp patches from and to.
struct content_info {
    u32 content_type{};
    u32 title_id{};
    u32 media_id{};
    std::string display_name;
    std::string title_name;
    sha1::digest content_id{};
    u64 size{};
    std::string file_name;
    u32 source_version{};
    u32 target_version{};
    [[nodiscard]] bool title_update() const { return content_type == CT_title_update; }
    [[nodiscard]] bool downloadable() const { return content_type == CT_marketplace; }
};
// The package described; false (with why) for a kind of content not handled here.
[[nodiscard]] bool describe_content(const package &p, u64 size, std::string_view file_name, content_info &out,
                                    std::string &error);

// Where the system keeps a title's content on the data partition (Partition1, Hdd1:): its title updates
// in Content/0000000000000000/<title ID>/000B0000/ (those it cached from Live in Cache/TU_...), its
// downloadable content in Content/<profile or 0000000000000000>/<title ID>/00000002/.
[[nodiscard]] std::string content_folder(u32 title_id, u32 content_type);
[[nodiscard]] bool is_cached_update_name(std::string_view file_name);

struct installed_content {
    content_info info;
    std::string path; // on the data partition
};
// Every title update and piece of downloadable content on a drive's data partition (a 360 volume,
// fatx::family::xbox360). A file there that is not one is left out and named in `skipped`.
[[nodiscard]] bool list_content(fatx::volume &data, std::vector<installed_content> &out,
                                std::vector<std::string> &skipped, std::string &error);
// A package (checked) put where the system finds it, under its own name: a title update made the title's
// only one (the title's others removed), downloadable content added beside the title's other.
[[nodiscard]] bool install_content(fatx::volume &data, std::span<const u8> bytes, std::string_view file_name,
                                   const fatx::times &stamps, installed_content &out, std::string &error);
[[nodiscard]] bool remove_content(fatx::volume &data, const std::string &path, std::string &error);
// The profile on a drive that was written last (Content/<XUID>/FFFE07D1/00010000/<XUID>, a CON package): its offline
// XUID, the folder's name in hexadecimal; 0 where the drive has none.
[[nodiscard]] u64 last_profile(fatx::volume &data);
// A title's updates taken off the drive (none active then); `removed` counts them.
[[nodiscard]] bool remove_title_updates(fatx::volume &data, u32 title_id, u32 &removed, std::string &error);

} // namespace xbox360_content
