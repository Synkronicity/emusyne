#pragma once
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "helpers/int.h"

// Patches to an Xbox game's default.xbe, as IPS and BPS files, applied to the game in RAM: the file's changes
// become sites (address, the bytes the release holds, the bytes the patch puts there) through the XBE's section
// table, and the board writes them as the title starts (XBOX::core's title fixes). The disc is never changed, so
// the kernel loads and verifies the image it was signed as; a site holding other bytes is another release.
namespace xbe_patch {

enum class kind { unknown, ips, bps };
[[nodiscard]] kind kind_of(std::span<const u8> patch);

// CRC-32 (the reflected 04C11DB7 polynomial, as zip and BPS use).
[[nodiscard]] u32 crc32(std::span<const u8> bytes, u32 crc = 0);

struct applied {
    bool ok{};
    std::string error; // why not, in plain words
    std::vector<u8> bytes; // the patched file
};
// IPS: "PATCH", then records of a 24-bit big-endian offset, a 16-bit size and that many bytes (size 0: a 16-bit
// count and one byte repeated), up to "EOF" and an optional 24-bit length the file is cut to.
[[nodiscard]] applied apply_ips(std::span<const u8> source, std::span<const u8> patch);
// BPS: "BPS1", the source, target and metadata sizes as variable-length numbers, the metadata, the actions, and
// the CRC-32s of the source, the target and the patch before its own.
[[nodiscard]] applied apply_bps(std::span<const u8> source, std::span<const u8> patch);
[[nodiscard]] applied apply(std::span<const u8> source, std::span<const u8> patch);

struct bps_header {
    bool ok{};
    u64 source_size{}, target_size{};
    u32 source_crc{}, target_crc{};
    std::string metadata;
};
[[nodiscard]] bps_header read_bps_header(std::span<const u8> patch);

// default.xbe's layout, from its image header (XBEH at 0).
struct section {
    u32 flags{}, virtual_address{}, virtual_size{}, raw_address{}, raw_size{};
    std::string name;
    [[nodiscard]] bool preload() const { return flags & 2u; }
};
struct layout {
    bool ok{};
    std::string error;
    u32 base{}, headers_size{}, title_id{};
    u32 section_table{}; // the section headers' file offset
    std::vector<section> sections;
};
[[nodiscard]] layout read_layout(std::span<const u8> xbe);

struct site {
    u32 address{};
    std::vector<u8> was, now;
};
// The RAM sites for turning xbe into patched, or why it cannot be done in RAM: a file of another size, bytes
// outside the image header and the sections' raw data, the header fields the kernel acts on as it loads the
// image (base, sizes, section table, init flags but the 64 MB limit, entry point, kernel thunk), the section table but for its
// digests, or a section the title loads later itself (no preload flag). The signature and the section digests
// the patch changed are left as they are (ignored_bytes): the kernel checked the unchanged image.
struct plan {
    bool ok{};
    std::string error;
    std::vector<site> sites;
    u32 changed_bytes{}, header_bytes{}, ignored_bytes{};
    std::vector<std::string> sections; // the sections it changes, by name
    // It lifts the XBE's 64 MB limit: made for a 128 MB console. That change is left out (this console has 64 MB,
    // as a retail one); the rest applies, and the game may run short of memory.
    bool wants_128mb{};
};
[[nodiscard]] plan plan_sites(std::span<const u8> xbe, std::span<const u8> patched);

// The whole of it: apply the patch to xbe and plan its sites.
[[nodiscard]] plan plan_patch(std::span<const u8> xbe, std::span<const u8> patch);

// A patch file's name that says it draws 16:9 ("16-9", "16x9", "16_9", "16:9", "widescreen"), as the patch
// collections name them.
[[nodiscard]] bool name_says_widescreen(std::string_view file_name);

} // namespace xbe_patch
