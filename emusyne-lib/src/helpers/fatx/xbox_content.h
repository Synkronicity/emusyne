#pragma once
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "helpers/int.h"
#include "helpers/sha1.h"

#include "fatx.h"
#include "xbox_save_signing.h"

// An Xbox game's downloadable content and title updates on the hard disk's E:, as the Xbox Live library in
// a game puts them: TDATA\<title id>\$c\<offer id>\ for content (the offer ID as 16 lowercase hex digits,
// "f:\$c\%016I64x\" in Halo 2's copy of the library) and TDATA\<title id>\$u\ for an update (copies passed
// around name it u, uRF, uPAL, uNTSC or a game's own, as Halo 2's u803). Each folder holds the files and
// ContentMeta.xbx, which describes and signs them:
//     +00h  20 bytes  signature: HMAC-SHA1 under the console's content key of the bytes from +14h to the header's
//                     end (+18h); the key is HMAC-SHA1 under the console's HDD key (XboxHDKey, export 323) of
//                     the title ID's four bytes (little-endian) (Halo 2: 0x2D2919, checked at 0x2D2AEC)
//     +14h  "XCSF"
//     +18h  u32  the header's size (88h)
//     +24h  u32  title ID (the key's; the game may name another)
//     +34h  u32, u32  the text's offset and size: UTF-16LE "[Default]\r\nName=..." and a section a language
//     +3Ch  20 bytes  SHA-1 of the text
//     +50h  u32, u32  the file table's offset and size
//     +58h  20 bytes  SHA-1 of the file table
// The file table: the count of files, a word, the tree's offset from the table's start; a SHA-1 of each file's
// bytes by its index; then a binary tree of the files by name (each entry 4-aligned: left and right as byte
// offsets from the tree's start, 0 for none; a word; the name's length; the size, 64 bits and 32; the index;
// the name). The layout is as one of Halo 2's packages holds it; the words not named here are kept as they are.
// A folder moved to another console is called damaged there until its ContentMeta.xbx is signed again with
// that console's key; the files themselves are not signed.
namespace xbox_content {

constexpr u32 META_MAGIC = 0x46534358; // "XCSF"
constexpr u32 META_HEADER_BYTES = 0x88;
constexpr std::string_view meta_name = "ContentMeta.xbx";

struct content_file {
    std::string name;
    u64 size{};
    u32 index{};
    sha1::digest hash{};
};

struct content_meta {
    u32 header_bytes{};
    u32 title_id{};
    std::string name; // the [Default] section's Name
    std::vector<content_file> files;
    sha1::digest signature{};
    // What stays the same however the folder is signed: SHA-1 of the bytes after the signature.
    sha1::digest content_id{};
};

// Read and checked against itself (the text's and the file table's hashes).
[[nodiscard]] bool read_meta(std::span<const u8> bytes, content_meta &out, std::string &error);

// The key a console signs a title's content with.
[[nodiscard]] sha1::digest content_key(const xbox_saves::key16 &hdd_key, u32 title_id);
// The signature a console's ContentMeta.xbx carries (the bytes must hold a whole header).
[[nodiscard]] sha1::digest meta_signature(std::span<const u8> meta, const xbox_saves::key16 &hdd_key);
[[nodiscard]] bool signed_for(std::span<const u8> meta, const xbox_saves::key16 &hdd_key);
// Signed again for the console with this HDD key.
[[nodiscard]] bool sign(std::vector<u8> &meta, const xbox_saves::key16 &hdd_key, std::string &error);

// A file's bytes against the hash ContentMeta.xbx keeps for it.
[[nodiscard]] bool file_matches(const content_file &file, std::span<const u8> bytes);

// Where content lives: "TDATA/<title id>/$c/<offer id>", "TDATA/<title id>/$u" (or another update folder).
[[nodiscard]] std::string title_folder(u32 title_id);
[[nodiscard]] bool is_offer_id(std::string_view name);
// An update's folder, as Xbox Live writes it ($u) or as copies name it (u, uRF, u803, ...).
[[nodiscard]] bool is_update_folder(std::string_view name);

// Content found on E:.
struct installed_content {
    content_meta meta;
    std::string folder; // TDATA/<title id>/$c/<offer id>, ...
    bool update{};
    bool signed_here{}; // signed for the console whose HDD key was given
};
// Every folder holding ContentMeta.xbx under each title's $c and update folders. Folders whose
// ContentMeta.xbx does not read are named in `skipped`.
[[nodiscard]] bool list_installed(fatx::volume &e, const xbox_saves::key16 *hdd_key, std::vector<installed_content> &out,
                                  std::vector<std::string> &skipped, std::string &error);

// A content folder's files, ContentMeta.xbx among them, written to `folder` on E: (what was there first
// removed), ContentMeta.xbx signed for the console with this HDD key. `read` gives a file's bytes by its name.
using file_reader = std::function<bool(const std::string &name, std::vector<u8> &bytes, std::string &error)>;
[[nodiscard]] bool install(fatx::volume &e, const std::string &folder, const std::vector<std::string> &names,
                           const file_reader &read, const xbox_saves::key16 &hdd_key, const fatx::times &stamps,
                           std::string &error);
[[nodiscard]] bool remove(fatx::volume &e, const std::string &folder, std::string &error);

} // namespace xbox_content
