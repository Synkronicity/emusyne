#include "xiso_loader.h"
#include "raw_disc_source.h"
#include "disc_image.h"
#include "folder_disc.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {
constexpr u64 sector_bytes = 2048;
constexpr u64 descriptor_offset = 32 * sector_bytes;
constexpr char signature[] = "MICROSOFT*XBOX*MEDIA";
constexpr size_t signature_bytes = sizeof(signature) - 1;
constexpr size_t trailing_signature = 0x7ec;
// Where the game partition starts: at the front of an XISO, after the video partition in a full
// image: sector 198144 on an Xbox disc (XGD1), 129824 (0xFD90000) on an Xbox 360 disc of the
// first kind (XGD2), 16640 (0x2080000) on the later kind (XGD3).
constexpr u64 partition_offsets[] = {0, 198144 * sector_bytes, 129824 * sector_bytes, 16640 * sector_bytes};

bool has_descriptor(const disc_image &image, u64 partition) {
    if (partition + descriptor_offset + sector_bytes > image.size()) return false;
    char sector[sector_bytes];
    if (!image.read(partition + descriptor_offset, sector, sizeof sector)) return false;
    return !std::memcmp(sector, signature, signature_bytes) &&
           !std::memcmp(sector + trailing_signature, signature, signature_bytes);
}
}

bool xiso_game_partition(const char *path, u64 &offset, u64 &length) {
    std::string error;
    const std::unique_ptr<disc_image> image = open_disc_image(path, error);
    if (!image) return false;
    for (const u64 partition : partition_offsets) {
        if (!has_descriptor(*image, partition)) continue;
        offset = partition;
        length = (image->size() - partition) / sector_bytes * sector_bytes;
        return true;
    }
    return false;
}

std::string xiso_refusal(const char *path) {
    std::string error;
    const std::unique_ptr<disc_image> image = open_disc_image(path, error);
    if (!image) {
        const bool what = !error.rfind("a ", 0) || !error.rfind("not ", 0) || !error.rfind("too ", 0);
        return (what ? "it is " : "") + error;
    }
    for (const u64 partition : partition_offsets)
        if (has_descriptor(*image, partition)) return {};
    return "it holds no Xbox game partition (an XDVDFS volume at its start, or after a full image's video partition)";
}

bool xiso_chd(const char *path) {
    u64 offset{}, length{};
    return chd_contents(path) == chd_holds::dvd && xiso_game_partition(path, offset, length);
}

bool dvd_video_image(const char *path) {
    std::string error;
    const std::unique_ptr<disc_image> image = open_disc_image(path, error);
    if (!image || image->size() < 300 * sector_bytes) return false;
    bool udf = false;
    char sector[sector_bytes];
    for (u64 at = 16; at < 32 && !udf; ++at) {
        if (!image->read(at * sector_bytes, sector, sizeof sector)) return false;
        udf = !std::memcmp(sector + 1, "NSR02", 5) || !std::memcmp(sector + 1, "NSR03", 5);
    }
    if (!udf) return false;
    // The root directory's entries come within the volume's first sectors: VIDEO_TS's name among them.
    std::vector<char> head(static_cast<size_t>(std::min<u64>(image->size(), 1024 * sector_bytes)));
    if (!image->read(0, head.data(), head.size())) return false;
    static constexpr char name[] = "VIDEO_TS";
    return std::search(head.begin(), head.end(), name, name + sizeof name - 1) != head.end();
}

bool mfs_add_xiso_path(multi_file_set *ROMs, const char *path) {
    u64 offset{}, length{};
    if (!xiso_game_partition(path, offset, length) && dvd_video_image(path)) {
        std::string error;
        const std::unique_ptr<disc_image> image = open_disc_image(path, error);
        offset = 0;
        length = image ? image->size() / sector_bytes * sector_bytes : 0;
    }
    if (!length) {
        printf("[XISO] %s is neither an Xbox game disc image nor a DVD-Video one\n", path);
        return false;
    }
    // (A game's folder, by its program: the disc goes by the folder's name.)
    const std::filesystem::path folder = game_files_folder(path), file = folder.empty() ? std::filesystem::path(path) : folder;
    std::string dir = file.parent_path().string();
    if (dir.empty()) dir = ".";

    ROMs->clear();
    cd_track_desc track{};
    track.track_no = 1;
    track.mode = 1;
    track.stored_sector_size = static_cast<u32>(sector_bytes);
    track.data_frames = static_cast<u32>(length / sector_bytes);
    ROMs->disc_toc.push_back(track);
    const std::string name = file.filename().string();
    if (!folder.empty() || compressed_disc_name(path) || file.extension() == ".chd" || file.extension() == ".CHD")
        ROMs->add_image_reference(name.c_str(), dir.c_str(), offset, length);
    else ROMs->add_reference(file.filename().string().c_str(), dir.c_str(), offset, length);
    if (ROMs->files.size() != 1 || !ROMs->files[0].reference_only ||
        !raw_disc_attach(ROMs, path, offset, length, "Xbox DVD")) {
        printf("[XISO] could not open %s\n", path);
        ROMs->clear();
        return false;
    }
    if (std::string error; !folder.empty())
        if (const std::unique_ptr<disc_image> image = open_disc_image(path, error)) ROMs->disc_files = image->layout();
    return true;
}

namespace {
u32 le32(const u8 *p) { return static_cast<u32>(p[0]) | static_cast<u32>(p[1]) << 8 | static_cast<u32>(p[2]) << 16 | static_cast<u32>(p[3]) << 24; }
u16 le16(const u8 *p) { return static_cast<u16>(p[0] | p[1] << 8); }

bool read_at(const disc_image &image, u64 at, void *into, size_t bytes) { return image.read(at, into, bytes); }
}

// The descriptor names the root directory (its sector at 14h, its bytes at 18h). A directory is a
// binary tree of entries, each at a four-byte boundary: the left and right subtrees' offsets in
// four-byte units (16 bits each, zero for none), the file's first sector and its bytes, its
// attributes, its name's length and the name. default.xbe's header gives its base address (104h)
// and its certificate's address (118h); the certificate holds the title id at 08h and the title at 0Ch.
static bool xiso_certificate(const char *path, u8 (&certificate_head)[0x5c]) {
    u64 partition{}, length{};
    if (!xiso_game_partition(path, partition, length)) return false;
    std::string error;
    const std::unique_ptr<disc_image> image = open_disc_image(path, error);
    if (!image) return false;
    const disc_image &file = *image;
    u8 descriptor[sector_bytes];
    if (!read_at(file, partition + descriptor_offset, descriptor, sizeof descriptor)) return false;
    const u64 root_sector = le32(descriptor + 0x14), root_bytes = le32(descriptor + 0x18);
    if (!root_bytes || root_bytes > (1u << 20) || (root_sector + 1) * sector_bytes > length) return false;
    std::vector<u8> root(root_bytes);
    if (!read_at(file, partition + root_sector * sector_bytes, root.data(), root.size())) return false;
    u64 xbe_sector = 0, xbe_bytes = 0;
    std::vector<u32> pending{0};
    for (u32 visited = 0; !pending.empty() && visited < 4096 && !xbe_bytes; ++visited) {
        const u32 at = pending.back();
        pending.pop_back();
        if (at + 14 > root.size()) continue;
        const u8 *entry = root.data() + at;
        const u32 name_bytes = entry[13];
        if (at + 14 + name_bytes > root.size()) continue;
        static constexpr char wanted[] = "default.xbe";
        if (name_bytes == sizeof wanted - 1 &&
            std::equal(entry + 14, entry + 14 + name_bytes, wanted,
                       [](u8 a, char b) { return std::tolower(a) == b; })) {
            xbe_sector = le32(entry + 4);
            xbe_bytes = le32(entry + 8);
            break;
        }
        for (const u16 child : {le16(entry), le16(entry + 2)})
            if (child && child != 0xffff) pending.push_back(static_cast<u32>(child) * 4);
    }
    u8 header[0x11c];
    if (xbe_bytes < sizeof header || xbe_sector * sector_bytes + xbe_bytes > length) return false;
    const u64 xbe = partition + xbe_sector * sector_bytes;
    if (!read_at(file, xbe, header, sizeof header) || std::memcmp(header, "XBEH", 4)) return false;
    const u32 base = le32(header + 0x104), certificate = le32(header + 0x118);
    return certificate >= base && certificate - base + sizeof certificate_head <= xbe_bytes &&
           read_at(file, xbe + (certificate - base), certificate_head, sizeof certificate_head);
}

u32 xiso_title_id(const char *path) {
    u8 certificate[0x5c];
    return xiso_certificate(path, certificate) ? le32(certificate + 0x08) : 0;
}

std::string xiso_title(const char *path) {
    u8 certificate[0x5c];
    if (!xiso_certificate(path, certificate)) return {};
    const u8 *name = certificate + 0x0c;
    constexpr size_t name_bytes = 80;
    std::string title;
    for (size_t n = 0; n < name_bytes; n += 2) {
        u32 code = le16(name + n);
        if (!code) break;
        if (code >= 0xd800 && code < 0xdc00 && n + 2 < name_bytes) { // a surrogate pair
            const u32 low = le16(name + n + 2);
            if (low >= 0xdc00 && low < 0xe000) { code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00); n += 2; }
        }
        if (code < 0x80) title += static_cast<char>(code);
        else if (code < 0x800) { title += static_cast<char>(0xc0 | code >> 6); title += static_cast<char>(0x80 | (code & 0x3f)); }
        else if (code < 0x10000) {
            title += static_cast<char>(0xe0 | code >> 12); title += static_cast<char>(0x80 | ((code >> 6) & 0x3f)); title += static_cast<char>(0x80 | (code & 0x3f));
        } else {
            title += static_cast<char>(0xf0 | code >> 18); title += static_cast<char>(0x80 | ((code >> 12) & 0x3f));
            title += static_cast<char>(0x80 | ((code >> 6) & 0x3f)); title += static_cast<char>(0x80 | (code & 0x3f));
        }
    }
    while (!title.empty() && title.back() == ' ') title.pop_back();
    return title;
}
