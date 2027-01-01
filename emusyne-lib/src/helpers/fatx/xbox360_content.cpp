#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>

#include "xbox360_content.h"

namespace xbox360_content {

namespace {

constexpr u32 BLOCK = 0x1000;
constexpr u32 GROUP = 0xAA;      // data blocks a level-0 table
constexpr u32 LEVEL1 = 0x70E4;   // data blocks a level-1 table
constexpr u32 HEADER_READ = PACKAGE_HEADER_BYTES;
constexpr u32 MAX_BLOCKS = LEVEL1 * GROUP; // what three levels of tables cover
constexpr u32 XEX_HEADER_READ = 0x10000;
constexpr u32 SECTOR = 2048;

u32 be32(const u8 *p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; }
u32 be24(const u8 *p) { return u32(p[0]) << 16 | u32(p[1]) << 8 | p[2]; }
u16 be16(const u8 *p) { return static_cast<u16>(p[0] << 8 | p[1]); }
u32 le32(const u8 *p) { return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24; }
u32 le24(const u8 *p) { return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16; }
u16 le16(const u8 *p) { return static_cast<u16>(p[0] | p[1] << 8); }

bool fail(std::string &error, std::string why) {
    error = std::move(why);
    return false;
}

std::string hex8(u32 v) {
    char text[16];
    std::snprintf(text, sizeof text, "%08X", v);
    return text;
}

// UTF-16BE to UTF-8, to the first NUL.
std::string utf16be(const u8 *p, size_t bytes) {
    std::string out;
    for (size_t i = 0; i + 1 < bytes; i += 2) {
        const u32 c = u32(p[i]) << 8 | p[i + 1];
        if (!c) break;
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | c >> 6);
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else if (c >= 0xD800 && c < 0xE000) {
            out += '?';
        } else {
            out += static_cast<char>(0xE0 | c >> 12);
            out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return out;
}

bool lower_equal(std::string_view a, std::string_view b) { return fatx::same_name(a, b); }

bool optional_header(std::span<const u8> h, u32 key, u32 &value, std::string &error) {
    if (h.size() < 0x18 || std::memcmp(h.data(), "XEX2", 4)) return fail(error, "not an XEX2 image");
    const u32 count = be32(h.data() + 0x14);
    for (u32 i = 0; i < count; ++i) {
        const u64 at = 0x18 + u64(i) * 8;
        if (at + 8 > h.size()) return fail(error, "the XEX header is cut short");
        if (be32(h.data() + at) == key) {
            value = be32(h.data() + at + 4);
            return true;
        }
    }
    char why[64];
    std::snprintf(why, sizeof why, "the XEX has no optional header %08X", key);
    return fail(error, why);
}

} // namespace

const char *license_summary::text() const {
    if (anyone_full) return "the full game for anyone";
    if (anyone_opens) return someone_full ? "the full game for the console or profile it was bought on, a trial for anyone else" : "a trial";
    return someone_full ? "only for the console or profile it was bought on" : "for nobody the system knows of";
}

const char *license_summary::short_text() const {
    if (anyone_full) return "full game";
    if (anyone_opens) return someone_full ? "trial, full where bought" : "trial";
    return someone_full ? "only where bought" : "no license";
}

std::string version_text(u32 v) {
    char text[32];
    std::snprintf(text, sizeof text, "%u.%u.%u.%u", v >> 28, v >> 24 & 15, v >> 8 & 0xFFFF, v & 0xFF);
    return text;
}

bool read_execution(std::span<const u8> header, execution &out, std::string &error) {
    u32 at = 0;
    if (!optional_header(header, 0x00040006, at, error)) return false;
    if (u64(at) + 0x18 > header.size()) return fail(error, "the XEX's execution info is past its header");
    const u8 *p = header.data() + at;
    out = {be32(p), be32(p + 4), be32(p + 8), be32(p + 12), p[18], p[19]};
    return true;
}

bool read_patch_versions(std::span<const u8> header, u32 &target, u32 &source, std::string &error) {
    u32 at = 0;
    if (!optional_header(header, 0x000005FF, at, error)) return false;
    if (u64(at) + 12 > header.size()) return fail(error, "the XEX's delta patch descriptor is past its header");
    target = be32(header.data() + at + 4);
    source = be32(header.data() + at + 8);
    return true;
}

bool read_disc_title(const reader &read, u64 partition_bytes, execution &out, std::string &error) {
    u8 descriptor[SECTOR];
    if (partition_bytes < 33 * SECTOR || !read(32 * SECTOR, descriptor) ||
        std::memcmp(descriptor, "MICROSOFT*XBOX*MEDIA", 20))
        return fail(error, "no XDVDFS volume (not an Xbox 360 disc?)");
    const u64 root = u64(le32(descriptor + 0x14)) * SECTOR, root_bytes = le32(descriptor + 0x18);
    if (!root_bytes || root_bytes > (1u << 20) || root + root_bytes > partition_bytes)
        return fail(error, "the disc's root directory is not where its descriptor says");
    std::vector<u8> tree(root_bytes);
    if (!read(root, tree)) return fail(error, "the disc's root directory could not be read");
    // Every entry of the tree, whatever its order (left and right offsets in dwords; FFFFh none).
    std::vector<u32> pending{0};
    std::vector<bool> seen(root_bytes / 4 + 1);
    u64 xex = 0, xex_bytes = 0;
    while (!pending.empty() && !xex_bytes) {
        const u32 at = pending.back();
        pending.pop_back();
        if (u64(at) + 14 > root_bytes || seen[at / 4]) continue;
        seen[at / 4] = true;
        const u8 *e = tree.data() + at;
        const u32 n = e[13];
        if (u64(at) + 14 + n > root_bytes) continue;
        if (lower_equal({reinterpret_cast<const char *>(e + 14), n}, "default.xex")) {
            xex = u64(le32(e + 4)) * SECTOR;
            xex_bytes = le32(e + 8);
        }
        for (const u16 next : {le16(e), le16(e + 2)})
            if (next && next != 0xFFFF) pending.push_back(u32(next) * 4);
    }
    if (!xex_bytes) return fail(error, "default.xex is not on the disc");
    if (xex + xex_bytes > partition_bytes) return fail(error, "default.xex runs past the disc's end");
    std::vector<u8> header(std::min<u64>(xex_bytes, XEX_HEADER_READ));
    if (!read(xex, header)) return fail(error, "default.xex could not be read");
    return read_execution(header, out, error);
}

bool read_package_header(std::span<const u8> head, package_header &out, std::string &error) {
    if (head.size() < HEADER_READ) return fail(error, "shorter than an STFS header");
    const std::string magic(reinterpret_cast<const char *>(head.data()), 4);
    if (magic != "CON " && magic != "LIVE" && magic != "PIRS") return fail(error, "not an STFS package (no CON, LIVE or PIRS)");
    out = {};
    out.magic = magic;
    out.header_size = be32(&head[0x340]);
    std::memcpy(out.content_id.data(), &head[0x32C], 20);
    out.content_type = be32(&head[0x344]);
    out.media_id = be32(&head[0x354]);
    out.version = be32(&head[0x358]);
    out.base_version = be32(&head[0x35C]);
    out.title_id = be32(&head[0x360]);
    out.display_name = utf16be(&head[0x411], 0x80);
    out.title_name = utf16be(&head[0x1691], 0x80);
    for (u32 i = 0; i < 16; ++i) {
        const u8 *const entry = &head[0x22C + 0x10 * i];
        const u64 id = u64(be32(entry)) << 32 | be32(entry + 4);
        if (!id) break;
        const bool full = be32(entry + 8) & 1;
        if (id == ~0ull) out.licenses.anyone_opens = true, out.licenses.anyone_full |= full;
        else out.licenses.someone_full |= full;
    }
    if (out.header_size < 0x971A || out.header_size > 0x100000) return fail(error, "its header size is not an STFS header's");
    if (head[0x3A9] != 0) return fail(error, "an SVOD package (games on demand), not STFS");
    return true;
}

// A data block's place among the package's blocks: after the level-0 tables up to its group's, the
// level-1 tables up to its (once past the first group) and the level-2 table (once past the first 0x70E4).
u64 package::data_block(u32 n) const {
    return n + u64(n / GROUP + 1) + (n >= GROUP ? n / LEVEL1 + 1 : 0) + (n >= LEVEL1 ? 1 : 0);
}

// A group's level-0 table comes right before its first block; a level-1 table before the level-0 table
// of its first group (the first, after the first group: before the second group's); the level-2 table
// before the second level-1 table.
u64 package::level0_table(u32 n) const { return data_block(n / GROUP * GROUP) - 1; }

u64 package::level1_table(u32 index) const { return data_block(index ? index * LEVEL1 : GROUP) - 2; }

u64 package::level2_table() const { return data_block(LEVEL1) - 3; }

bool package::block(u64 backing, std::span<u8> out, std::string &error) const {
    if (base + (backing + 1) * BLOCK > bytes || !read(base + backing * BLOCK, out))
        return fail(error, "the package ends before its block " + std::to_string(backing));
    return true;
}

bool package::next_block(u32 n, u32 &next, std::string &error) const {
    u8 entry[0x18];
    const u64 at = base + level0_table(n) * BLOCK + 0x18 * u64(n % GROUP);
    if (at + sizeof entry > bytes || !read(at, entry)) return fail(error, "a hash table could not be read");
    next = be24(entry + 0x15);
    return true;
}

bool package::open(reader r, u64 size, std::string &error) {
    read = std::move(r);
    bytes = size;
    files.clear();
    std::vector<u8> head(HEADER_READ);
    if (size < HEADER_READ || !read(0, head)) return fail(error, "shorter than an STFS header");
    if (!read_package_header(head, header, error)) return false;
    base = (u64(header.header_size) + BLOCK - 1) & ~u64(BLOCK - 1);
    const u8 *vd = &head[0x379];
    if (vd[0] != 0x24) return fail(error, "its volume descriptor is not STFS's");
    if (!(vd[2] & 1)) return fail(error, "a package of two hash tables a level is not read here");
    allocated = be32(vd + 0x1C);
    if (allocated > MAX_BLOCKS) return fail(error, "more blocks than three levels of hash tables cover");
    const u32 table_blocks = le16(vd + 3);
    u32 at = le24(vd + 5);
    std::vector<u8> table;
    for (u32 n = 0; n < table_blocks; ++n) {
        if (at >= allocated) return fail(error, "its file table runs outside the package");
        const size_t had = table.size();
        table.resize(had + BLOCK);
        if (!block(data_block(at), {table.data() + had, BLOCK}, error)) return false;
        if (n + 1 < table_blocks && !next_block(at, at, error)) return false;
    }
    struct raw_entry {
        std::string name;
        u16 parent;
        bool folder;
    };
    std::vector<raw_entry> entries;
    std::vector<package_file> found;
    for (size_t e = 0; e + 0x40 <= table.size(); e += 0x40) {
        const u8 *p = &table[e];
        if (!p[0]) break;
        const u8 flags = p[0x28];
        const u32 length = std::min<u32>(flags & 0x3F, 0x28);
        entries.push_back({std::string(reinterpret_cast<const char *>(p), length), be16(p + 0x32), bool(flags & 0x80)});
        package_file f;
        f.contiguous = flags & 0x40;
        f.blocks = le24(p + 0x29);
        f.first_block = le24(p + 0x2F);
        f.size = be32(p + 0x34);
        found.push_back(f);
    }
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].folder) continue;
        std::string path = entries[i].name;
        u32 parent = entries[i].parent, depth = 0;
        while (parent != 0xFFFF) {
            if (parent >= entries.size() || ++depth > 64) return fail(error, "its file table's folders loop or run out");
            path = entries[parent].name + "/" + path;
            parent = entries[parent].parent;
        }
        found[i].path = path;
        files.push_back(found[i]);
    }
    return true;
}

const package_file *package::find(std::string_view path) const {
    for (const package_file &f : files)
        if (lower_equal(f.path, path)) return &f;
    return nullptr;
}

bool package::read_file(const package_file &file, std::vector<u8> &out, std::string &error, u64 max_bytes) const {
    const u64 want = std::min<u64>(file.size, max_bytes);
    const u64 blocks = (want + BLOCK - 1) / BLOCK;
    if (blocks > file.blocks) return fail(error, file.path + " is larger than its blocks");
    out.resize(blocks * BLOCK);
    u32 at = file.first_block;
    for (u64 n = 0; n < blocks; ++n) {
        if (at >= allocated) return fail(error, file.path + " runs outside the package");
        if (!block(data_block(at), {out.data() + n * BLOCK, BLOCK}, error)) return false;
        if (n + 1 < blocks) {
            if (file.contiguous)
                ++at;
            else if (!next_block(at, at, error))
                return false;
        }
    }
    out.resize(want);
    return true;
}

bool package::verify(std::string &error) const {
    std::vector<u8> head(base - 0x344);
    if (!read(0x344, head) || sha1::hash(head) != header.content_id) return fail(error, "its header does not hash to its content ID");
    u8 vd[0x24];
    if (!read(0x379, vd)) return fail(error, "its volume descriptor could not be read");
    if (!allocated) return true;
    const u32 groups = (allocated + GROUP - 1) / GROUP, ones = (allocated + LEVEL1 - 1) / LEVEL1;
    const u32 levels = allocated <= GROUP ? 1 : allocated <= LEVEL1 ? 2 : 3;
    std::vector<u8> top(BLOCK), table(BLOCK), data(BLOCK);
    const u64 top_backing = levels == 1 ? level0_table(0) : levels == 2 ? level1_table(0) : level2_table();
    if (!block(top_backing, top, error)) return false;
    if (std::memcmp(sha1::hash(top).data(), vd + 8, 20)) return fail(error, "its top hash table does not match its volume descriptor");
    std::vector<u8> level1(BLOCK);
    u32 level1_loaded = ~0u;
    if (levels == 3)
        for (u32 k = 0; k < ones; ++k) {
            if (!block(level1_table(k), level1, error)) return false;
            if (std::memcmp(sha1::hash(level1).data(), &top[0x18 * k], 20))
                return fail(error, "its level-1 table " + std::to_string(k) + " does not match its level-2 entry");
        }
    for (u32 g = 0; g < groups; ++g) {
        const u32 first = g * GROUP;
        if (levels == 1) {
            table = top;
        } else {
            const u32 k = first / LEVEL1;
            if (levels == 2) {
                level1 = top;
            } else if (k != level1_loaded) {
                if (!block(level1_table(k), level1, error)) return false;
                level1_loaded = k;
            }
            if (!block(level0_table(first), table, error)) return false;
            if (std::memcmp(sha1::hash(table).data(), &level1[0x18 * (g % GROUP)], 20))
                return fail(error, "its level-0 table " + std::to_string(g) + " does not match its level-1 entry");
        }
        for (u32 n = first; n < std::min(allocated, first + GROUP); ++n) {
            if (!block(data_block(n), data, error)) return false;
            if (std::memcmp(sha1::hash(data).data(), &table[0x18 * (n - first)], 20))
                return fail(error, "its data block " + std::to_string(n) + " does not match its hash");
        }
    }
    return true;
}

bool check_package(const reader &read, u64 size, std::string &error) {
    std::vector<u8> head(HEADER_READ);
    package_header h;
    if (size < HEADER_READ || !read(0, head)) return fail(error, "shorter than an STFS header");
    if (!read_package_header(head, h, error)) return false;
    const u64 base = (u64(h.header_size) + BLOCK - 1) & ~u64(BLOCK - 1);
    std::vector<u8> rest(base - 0x344);
    if (base > size || !read(0x344, rest) || sha1::hash(rest) != h.content_id) return fail(error, "its header does not hash to its content ID");
    const u8 *const vd = &head[0x379];
    if (vd[0] != 0x24) return fail(error, "its volume descriptor is not STFS's");
    const u32 blocks = be32(vd + 0x1C), copies = vd[2] & 1 ? 1 : 2; // of each table, one after the other
    if (blocks > MAX_BLOCKS) return fail(error, "more blocks than three levels of hash tables cover");
    if (!blocks) return true;
    // A data block's place, after the tables up to its own (package::data_block, each table `copies` blocks).
    const auto place = [&](u32 n) { return n + u64(copies) * (n / GROUP + 1 + (n >= GROUP ? n / LEVEL1 + 1 : 0) + (n >= LEVEL1 ? 1 : 0)); };
    const auto load = [&](u64 at, std::vector<u8> &out) { return base + (at + 1) * BLOCK <= size && read(base + at * BLOCK, out); };
    const auto second = [&](const u8 *entry) { return copies == 2 && entry[0x14] & 0x40 ? 1u : 0u; }; // the table an entry above means
    // A package written anew: what a group of blocks holds says nothing once all of them are free (an entry's bits 15 to 29 count them;
    // its table is not written again), nor a block that was set aside and never written (no hash). As consoles' saves have them.
    const auto all_free = [&](const u8 *entry, u32 of) { return copies == 2 && (be32(entry + 0x14) >> 15 & 0x7FFF) >= of; };
    const auto unwritten = [&](const u8 *entry) { return copies == 2 && std::all_of(entry, entry + 20, [](u8 b) { return !b; }); };
    const auto is = [](const std::vector<u8> &table, const u8 *hash) { return !std::memcmp(sha1::hash(table).data(), hash, 20); };
    const u32 levels = blocks <= GROUP ? 1 : blocks <= LEVEL1 ? 2 : 3;
    std::vector<u8> top(BLOCK), level1(BLOCK), table(BLOCK), data(BLOCK);
    const u64 top_at = levels == 1 ? place(0) - copies : levels == 2 ? place(GROUP) - 2 * copies : place(LEVEL1) - 3 * copies;
    if (!load(top_at + (copies == 2 && vd[2] & 2 ? 1 : 0), top)) return fail(error, "it ends before its top hash table");
    if (!is(top, vd + 8)) return fail(error, "its top hash table does not match its volume descriptor");
    for (u32 first = 0; first < blocks; first += GROUP) {
        const u32 g = first / GROUP;
        if (levels == 1) table = top;
        else {
            if (levels == 2) level1 = top;
            else if (first % LEVEL1 == 0) {
                const u8 *const entry = &top[0x18 * (first / LEVEL1)];
                // (Before the level-0 table of its first group; the first one's, after the first group.)
                if (!load(place(first ? first : GROUP) - 2 * copies + second(entry), level1) || !is(level1, entry))
                    return fail(error, "its level-1 table " + std::to_string(first / LEVEL1) + " does not match its entry");
            }
            const u8 *const entry = &level1[0x18 * (g % GROUP)];
            if (all_free(entry, std::min(GROUP, blocks - first))) continue;
            if (!load(place(first) - copies + second(entry), table) || !is(table, entry))
                return fail(error, "its level-0 table " + std::to_string(g) + " does not match its entry");
        }
        for (u32 n = first; n < std::min(blocks, first + GROUP); ++n) {
            const u8 *const entry = &table[0x18 * (n - first)];
            if ((copies == 2 && !(entry[0x14] & 0x80)) || unwritten(entry)) continue; // not in use
            if (!load(place(n), data) || !is(data, entry)) return fail(error, "its data block " + std::to_string(n) + " does not match its hash");
        }
    }
    return true;
}

bool describe_content(const package &p, u64 size, std::string_view file_name, content_info &out, std::string &error) {
    out = {};
    out.content_type = p.header.content_type;
    out.title_id = p.header.title_id;
    out.media_id = p.header.media_id;
    out.display_name = p.header.display_name;
    out.title_name = p.header.title_name;
    out.content_id = p.header.content_id;
    out.size = size;
    out.file_name = std::string(file_name);
    out.licenses = p.header.licenses;
    if (out.downloadable()) return true;
    if (out.title()) return p.find("default.xex") ? true : fail(error, "the title has no default.xex");
    if (!out.title_update())
        return fail(error, "content type " + hex8(p.header.content_type) +
                               ", not a title update (000B0000), downloadable content (00000002), an arcade title (000D0000) "
                               "or a demo (00080000)");
    // A multi-disc game's update holds a patch a disc, in folders disc001, disc002, ... (Dead Space 2's and
    // Mass Effect 2's: disc001/default.xexp and disc002/default.xexp, the system taking the running
    // disc's); the versions are read from the first.
    const package_file *xexp = p.find("default.xexp");
    if (!xexp)
        for (const package_file &f : p.files)
            if (f.path.size() == 20 && lower_equal(f.path.substr(0, 4), "disc") && lower_equal(f.path.substr(7), "/default.xexp") &&
                (!xexp || f.path < xexp->path))
                xexp = &f;
    if (!xexp) return fail(error, "the title update has no default.xexp (nor discNNN/default.xexp)");
    std::vector<u8> head;
    if (!p.read_file(*xexp, head, error, XEX_HEADER_READ)) return false;
    return read_patch_versions(head, out.target_version, out.source_version, error);
}

std::string content_folder(u32 title_id, u32 content_type) {
    return "Content/0000000000000000/" + hex8(title_id) + "/" + hex8(content_type);
}

std::string drive_name(const sha1::digest &content_id, u32 title_id, std::string_view file_name) {
    if (fatx::valid_name(file_name)) return std::string(file_name);
    std::string name;
    char byte[3];
    for (const u8 b : content_id) std::snprintf(byte, sizeof byte, "%02X", b), name += byte;
    std::snprintf(byte, sizeof byte, "%02X", title_id >> 24);
    return name + byte;
}

bool is_cached_update_name(std::string_view name) { return name.size() > 3 && name.substr(0, 3) == "TU_"; }

namespace {

// A folder's path with the names as they are on the volume, or "" when it isn't there.
bool find_folder(fatx::volume &v, const std::string &path, std::string &out, std::string &error) {
    out.clear();
    std::vector<std::string> names;
    if (!fatx::split_path(path, names)) return fail(error, "\"" + path + "\" is not a FATX path");
    std::string at;
    for (const std::string &name : names) {
        std::vector<fatx::entry> here;
        if (!v.list(at, here)) return fail(error, v.error());
        const auto it = std::find_if(here.begin(), here.end(), [&](const fatx::entry &e) { return fatx::same_name(e.name, name); });
        if (it == here.end() || !it->directory()) return true;
        at += (at.empty() ? "" : "/") + it->name;
    }
    out = at.empty() ? std::string("/") : at;
    return true;
}

bool list_folder(fatx::volume &v, const std::string &path, std::vector<fatx::entry> &out, std::string &error) {
    out.clear();
    std::string there;
    if (!find_folder(v, path, there, error)) return false;
    if (there.empty()) return true;
    if (!v.list(there == "/" ? "" : there, out)) return fail(error, v.error());
    return true;
}

bool describe_on_volume(fatx::volume &v, const std::string &path, const fatx::entry &e, installed_content &out,
                        std::string &error) {
    package p;
    const fatx::entry file = e;
    if (!p.open([&v, file](u64 offset, std::span<u8> bytes) { return v.read_at(file, offset, bytes); }, e.size, error))
        return false;
    out.path = path;
    return describe_content(p, e.size, e.name, out.info, error);
}

void take_folder(fatx::volume &v, const std::string &folder, bool cached_only, std::vector<installed_content> &out,
                 std::vector<std::string> &skipped, std::string &error, bool &ok) {
    std::vector<fatx::entry> files;
    if (!list_folder(v, folder, files, error)) {
        ok = false;
        return;
    }
    for (const fatx::entry &f : files) {
        if (f.directory() || (cached_only && !is_cached_update_name(f.name))) continue;
        installed_content c;
        std::string why;
        if (describe_on_volume(v, folder + "/" + f.name, f, c, why))
            out.push_back(std::move(c));
        else if (!cached_only || f.size)
            skipped.push_back(folder + "/" + f.name + ": " + why);
    }
}

} // namespace

bool list_content(fatx::volume &data, std::vector<installed_content> &out, std::vector<std::string> &skipped,
                  std::string &error) {
    out.clear();
    skipped.clear();
    if (data.kind() != fatx::family::xbox360) return fail(error, "not a 360 volume");
    std::vector<fatx::entry> owners, titles;
    if (!list_folder(data, "Content", owners, error)) return false;
    bool ok = true;
    for (const fatx::entry &owner : owners) {
        if (!owner.directory()) continue;
        if (!list_folder(data, "Content/" + owner.name, titles, error)) return false;
        for (const fatx::entry &title : titles) {
            if (!title.directory()) continue;
            const std::string base = "Content/" + owner.name + "/" + title.name + "/";
            // Title updates and titles are the device's (owner 0000000000000000); downloadable content may be a profile's.
            if (owner.name == "0000000000000000")
                for (const u32 type : {CT_title_update, CT_arcade, CT_demo})
                    take_folder(data, base + hex8(type), false, out, skipped, error, ok);
            take_folder(data, base + hex8(CT_marketplace), false, out, skipped, error, ok);
            if (!ok) return false;
        }
    }
    take_folder(data, "Cache", true, out, skipped, error, ok);
    return ok;
}

bool remove_content(fatx::volume &data, const std::string &path, std::string &error) {
    if (!data.remove(path) || !data.flush()) return fail(error, path + ": " + data.error());
    return true;
}

bool install_content(fatx::volume &data, std::span<const u8> bytes, std::string_view file_name, const fatx::times &stamps,
                     installed_content &out, std::string &error) {
    if (data.kind() != fatx::family::xbox360) return fail(error, "not a 360 volume");
    package p;
    if (!p.open([bytes](u64 offset, std::span<u8> o) {
            if (offset > bytes.size() || o.size() > bytes.size() - offset) return false;
            std::memcpy(o.data(), bytes.data() + offset, o.size());
            return true;
        }, bytes.size(), error) ||
        !p.verify(error) || !describe_content(p, bytes.size(), file_name, out.info, error))
        return false;
    // (A title may come under any name: its file is the player's. An update's and a download's are the system's.)
    if (out.info.title()) file_name = out.info.file_name = drive_name(out.info.content_id, out.info.title_id, file_name);
    if (!fatx::valid_name(file_name)) return fail(error, "\"" + std::string(file_name) + "\" is not a name FATX takes");
    const bool cached = out.info.title_update() && is_cached_update_name(file_name);
    const std::string folder = cached ? "Cache" : content_folder(out.info.title_id, out.info.content_type);
    out.path = folder + "/" + std::string(file_name);
    if (out.info.title_update()) {
        // The title's other updates go: one is active at a time.
        std::vector<installed_content> there;
        std::vector<std::string> skipped;
        if (!list_content(data, there, skipped, error)) return false;
        for (const installed_content &c : there)
            if (c.info.title_update() && c.info.title_id == out.info.title_id && !fatx::same_name(c.path, out.path) &&
                !data.remove(c.path))
                return fail(error, c.path + ": " + data.error());
    }
    if (!data.make_directories(folder, stamps) || !data.write_file(out.path, bytes, stamps) || !data.flush())
        return fail(error, data.error());
    return true;
}

install_result install_title(fatx::volume &data, const reader &source, u64 size, std::string_view file_name,
                             const fatx::times &stamps, const install_progress &tell, installed_title &placed, std::string &error) {
    placed = {};
    installed_content &out = placed.content;
    const auto failed = [&](std::string why) {
        error = std::move(why);
        return install_result::failed;
    };
    if (data.kind() != fatx::family::xbox360) return failed("not a 360 volume");
    // What is read of the package is what there is to tell of its check; a read called off fails, and is told from one that did.
    install_step step = install_step::checking;
    bool off = false, telling = false;
    u64 done = 0;
    const reader read = [&](u64 offset, std::span<u8> bytes) {
        if (!source(offset, bytes)) return false;
        done += bytes.size();
        if (telling && tell && !tell(step, std::min(done, size), size)) off = true;
        return !off;
    };
    package p;
    if (!p.open(read, size, error) || !describe_content(p, size, file_name, out.info, error)) return install_result::failed;
    if (!out.info.title()) return failed("it is not a game of its own");
    const std::string name = out.info.file_name = drive_name(out.info.content_id, out.info.title_id, file_name);
    out.path = content_folder(out.info.title_id, out.info.content_type) + "/" + name;
    std::vector<installed_content> there;
    std::vector<std::string> skipped;
    if (!list_content(data, there, skipped, error)) return install_result::failed;
    bool held = false;
    for (const installed_content &c : there) {
        if (c.info.content_id != out.info.content_id || c.info.content_type != out.info.content_type) continue;
        if (fatx::same_name(c.path, out.path) && c.info.size == size) held = true;
        else if (!fatx::same_name(c.path, out.path)) placed.replaced.push_back(c.path);
    }
    if (!held) {
        // Its clusters, and those its folders may want.
        constexpr u64 FOLDERS = 5;
        const u64 cluster = data.cluster_bytes(), need = ((size + cluster - 1) / cluster + FOLDERS) * cluster;
        if (const u64 free = u64{data.free_clusters()} * cluster; free < need)
            return failed("the hard drive has " + std::to_string(free >> 20) + " MB free, and it needs " + std::to_string((need >> 20) + 1) + " MB");
        telling = true;
        done = 0;
        if (!p.verify(error)) return off ? install_result::called_off : install_result::failed;
        step = install_step::copying;
        done = 0;
        if (!data.write_file_from(out.path, size, read, stamps)) return off ? install_result::called_off : failed(data.error());
    }
    for (const std::string &path : placed.replaced)
        if (!data.remove(path)) return failed(path + ": " + data.error());
    if (!data.flush()) return failed(data.error());
    return held ? install_result::there_already : install_result::installed;
}

bool remove_title_updates(fatx::volume &data, u32 title_id, u32 &removed, std::string &error) {
    removed = 0;
    std::vector<installed_content> there;
    std::vector<std::string> skipped;
    if (!list_content(data, there, skipped, error)) return false;
    for (const installed_content &c : there) {
        if (!c.info.title_update() || c.info.title_id != title_id) continue;
        if (!data.remove(c.path)) return fail(error, c.path + ": " + data.error());
        ++removed;
    }
    if (!data.flush()) return fail(error, data.error());
    return true;
}

std::vector<u64> profiles(fatx::volume &data) {
    std::vector<fatx::entry> folders;
    if (!data.list("Content", folders)) return {};
    std::vector<std::pair<u32, u64>> found; // (when written)
    for (const fatx::entry &folder : folders) {
        if (!folder.directory() || folder.name.size() != 16) continue;
        u64 xuid = 0;
        const auto [end, failed] = std::from_chars(folder.name.data(), folder.name.data() + 16, xuid, 16);
        if (failed != std::errc{} || end != folder.name.data() + 16 || !xuid) continue; // (0: what every profile shares)
        fatx::entry package;
        if (!data.stat("Content/" + folder.name + "/FFFE07D1/00010000/" + folder.name, package) || package.directory() || !package.size) continue;
        found.push_back({package.stamps.written, xuid});
    }
    std::ranges::stable_sort(found, std::greater{}, &std::pair<u32, u64>::first);
    std::vector<u64> out;
    for (const auto &[written, xuid] : found) out.push_back(xuid);
    return out;
}

u64 own_profile(const std::vector<u64> &all) {
    const auto own = std::ranges::find_if_not(all, is_players_profile);
    return own != all.end() ? *own : all.empty() ? 0 : all.front();
}

} // namespace xbox360_content
