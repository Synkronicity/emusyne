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
// (CON, LIVE, PIRS: profiles, downloads, title updates, arcade titles), and the title updates, downloadable
// content and titles on a drive's data partition, where the system finds them: a title update's default.xexp
// is loaded over the title's default.xex when the title starts, downloadable content is mounted when the
// title asks for it, an arcade title is its package, started from the default.xex in it. Nothing here patches
// a title.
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
constexpr u32 CT_demo = 0x00080000;        // a game's demo
constexpr u32 CT_title_update = 0x000B0000;
constexpr u32 CT_arcade = 0x000D0000;      // an Xbox Live Arcade title
// A title of its own in a package: no disc, the system starts the package's default.xex.
[[nodiscard]] constexpr bool is_title_type(u32 content_type) { return content_type == CT_arcade || content_type == CT_demo; }
// The extension such a package goes by where files are told apart by theirs (the 360's disc slot takes it): a real one
// mostly has none, or what follows a dot in its name.
constexpr const char *TITLE_EXTENSION = ".xbla";

// Who a package's licenses are for: its header's table at 22Ch, 16 of an ID (64 bits), the license bits and flags (32
// each), an ID of 0 the end. As the 17559 XAM reads them when a package is opened (0x8167F8F8, 0x8167F6E0): every license
// that applies adds its bits to those the title is given, and where none applies the package is not opened at all. An ID of
// all ones applies to anyone; 0009h above, a profile's online ID, while it is signed in (to Live too with flag bit 0);
// F000h above, a console's ID, on that console; E000h, D000h, C000h and B000h above, rights of the system's own. What the
// bits mean is the title's affair: an arcade title is the full game with bit 0, its trial without. Only told here.
struct license_summary {
    bool anyone_full{};    // whoever plays has the full title
    bool anyone_opens{};   // whoever plays can start it (a trial, where not full for them)
    bool someone_full{};   // the full title for a console, a profile or a right named
    // In words, "the full game for anyone", ...; and in few, for a list: "full game", ...
    [[nodiscard]] const char *text() const;
    [[nodiscard]] const char *short_text() const;
};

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
    license_summary licenses;
    // What the package goes by in lists. An arcade game's is its title's: the package's own may be a short or a store's one
    // ("Hydro Thunder" for Hydro Thunder Hurricane, "LUMINES LIVE! - Base Pack"). A demo's own says that it is one.
    [[nodiscard]] const std::string &name() const {
        return display_name.empty() || (content_type == CT_arcade && !title_name.empty()) ? title_name : display_name;
    }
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

// Whether a package is whole, of either kind: the read-only one (a download's), or a console's own (a saved game's, a profile's), which
// keeps two of each hash table and says in the one above which is in use. The header against its content ID, the top table against the
// descriptor, and every block in use against its hash. A save cut off in the middle does not pass.
[[nodiscard]] bool check_package(const reader &read, u64 size, std::string &error);

// What a package of a title's content is: a title update, downloadable content, or the title itself. A title
// update's also the versions its default.xexp patches from and to.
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
    license_summary licenses;
    [[nodiscard]] bool title_update() const { return content_type == CT_title_update; }
    [[nodiscard]] bool downloadable() const { return content_type == CT_marketplace; }
    [[nodiscard]] bool title() const { return is_title_type(content_type); }
};
// The package described; false (with why) for a kind of content not handled here.
[[nodiscard]] bool describe_content(const package &p, u64 size, std::string_view file_name, content_info &out,
                                    std::string &error);

// Where the system keeps a title's content on the data partition (Partition1, Hdd1:): its title updates
// in Content/0000000000000000/<title ID>/000B0000/ (those it cached from Live in Cache/TU_...), its
// downloadable content in Content/<profile or 0000000000000000>/<title ID>/00000002/, an arcade title in
// Content/0000000000000000/<title ID>/000D0000/.
[[nodiscard]] std::string content_folder(u32 title_id, u32 content_type);
// The name a package goes by on the drive: its file's, or, where FATX does not take that one (over 42 letters, or
// one of them not allowed), its content ID and the title ID's first byte in hexadecimal, as Xbox Live names them.
[[nodiscard]] std::string drive_name(const sha1::digest &content_id, u32 title_id, std::string_view file_name);
[[nodiscard]] bool is_cached_update_name(std::string_view file_name);

struct installed_content {
    content_info info;
    std::string path; // on the data partition
};
// Every title update, title and piece of downloadable content on a drive's data partition (a 360 volume,
// fatx::family::xbox360). A file there that is not one is left out and named in `skipped`.
[[nodiscard]] bool list_content(fatx::volume &data, std::vector<installed_content> &out,
                                std::vector<std::string> &skipped, std::string &error);
// A package (checked) put where the system finds it, under its own name: a title update made the title's
// only one (the title's others removed), downloadable content added beside the title's other, as a title is.
[[nodiscard]] bool install_content(fatx::volume &data, std::span<const u8> bytes, std::string_view file_name,
                                   const fatx::times &stamps, installed_content &out, std::string &error);
// A title's package (is_title_type) put on the drive from where it is read, a piece at a time, as some are 2 GB: its hashes
// checked first, then its bytes copied. `tell` hears how far that is, and false from it calls the copy off. One on the drive
// already with the same content ID is kept as it is; another copy of it under another name goes once this one is there. Nothing
// is left of a copy that failed or was called off.
enum class install_result : u8 { installed, there_already, called_off, failed };
enum class install_step : u8 { checking, copying };
using install_progress = std::function<bool(install_step step, u64 done, u64 total)>;
struct installed_title {
    installed_content content;
    std::vector<std::string> replaced; // the other copies that went
};
[[nodiscard]] install_result install_title(fatx::volume &data, const reader &source, u64 size, std::string_view file_name,
                                           const fatx::times &stamps, const install_progress &tell, installed_title &out,
                                           std::string &error);
[[nodiscard]] bool remove_content(fatx::volume &data, const std::string &path, std::string &error);
// The profiles on a drive (Content/<XUID>/FFFE07D1/00010000/<XUID>, CON packages) by their offline XUIDs, the folders' names in
// hexadecimal, the one written last first.
[[nodiscard]] std::vector<u64> profiles(fatx::volume &data);
// The profiles made for players 2 to 4, who had none (core::make_profiles_call), by their number: an offline XUID (its top four
// bits 1110) no console gives, "EMUSY" in it.
inline constexpr u64 PLAYER_PROFILE = 0xe0454d5553590000ull;
[[nodiscard]] constexpr bool is_players_profile(u64 xuid) { return (xuid & ~u64{15}) == PLAYER_PROFILE && (xuid & 15) > 1; }
// The one for player 1, signed in at the start: that written last, of those not made for another player; 0 where the drive has none.
[[nodiscard]] u64 own_profile(const std::vector<u64> &all);
[[nodiscard]] inline u64 last_profile(fatx::volume &data) { return own_profile(profiles(data)); }
// A title's updates taken off the drive (none active then); `removed` counts them.
[[nodiscard]] bool remove_title_updates(fatx::volume &data, u32 title_id, u32 &removed, std::string &error);

} // namespace xbox360_content
