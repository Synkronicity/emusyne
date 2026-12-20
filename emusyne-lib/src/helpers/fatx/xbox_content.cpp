// An Xbox game's downloadable content and title updates (xbox_content.h).
#include "xbox_content.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <set>

#include "xbox_saves.h"

namespace xbox_content {

namespace {

u32 le32(std::span<const u8> b, size_t at) {
    return u32{b[at]} | u32{b[at + 1]} << 8 | u32{b[at + 2]} << 16 | u32{b[at + 3]} << 24;
}
u16 le16(std::span<const u8> b, size_t at) { return static_cast<u16>(b[at] | b[at + 1] << 8); }

bool fail(std::string &error, std::string why) {
    error = std::move(why);
    return false;
}

bool same_digest(std::span<const u8> a, const sha1::digest &b) { return a.size() == b.size() && !std::memcmp(a.data(), b.data(), b.size()); }

constexpr u32 TREE_ENTRY_BYTES = 22; // left, right, a word, the name's length, size (64), size (32), index

// The file table's tree of names, walked from its root (no entry twice, none outside the table).
bool read_tree(std::span<const u8> table, u32 tree, u32 count, std::vector<content_file> &files, std::string &error) {
    std::vector<u32> stack{0};
    std::set<u32> seen;
    while (!stack.empty()) {
        const u32 at = stack.back();
        stack.pop_back();
        const u64 entry = u64(tree) + at;
        if (!seen.insert(at).second) return fail(error, "its file table's tree loops");
        if (entry + TREE_ENTRY_BYTES > table.size()) return fail(error, "its file table's tree runs past the table");
        const u16 left = le16(table, entry), right = le16(table, entry + 2), name_bytes = le16(table, entry + 6);
        if (entry + TREE_ENTRY_BYTES + name_bytes > table.size()) return fail(error, "a file name runs past the table");
        content_file f;
        f.size = u64(le32(table, entry + 8)) | u64(le32(table, entry + 12)) << 32;
        f.index = le16(table, entry + 20);
        f.name.assign(reinterpret_cast<const char *>(table.data() + entry + TREE_ENTRY_BYTES), name_bytes);
        if (f.index >= count) return fail(error, "a file's index is past the table's count");
        if (!fatx::valid_name(f.name)) return fail(error, "\"" + f.name + "\" is not a FATX name");
        std::memcpy(f.hash.data(), table.data() + 12 + 20 * f.index, f.hash.size());
        files.push_back(std::move(f));
        if (left) stack.push_back(left);
        if (right) stack.push_back(right);
    }
    if (files.size() != count) return fail(error, "its file table names " + std::to_string(files.size()) + " files of " +
                                                      std::to_string(count));
    std::sort(files.begin(), files.end(), [](const content_file &a, const content_file &b) { return a.index < b.index; });
    return true;
}

} // namespace

bool read_meta(std::span<const u8> b, content_meta &out, std::string &error) {
    out = {};
    if (b.size() < META_HEADER_BYTES || le32(b, 0x14) != META_MAGIC) return fail(error, "it is not an Xbox ContentMeta.xbx");
    out.header_bytes = le32(b, 0x18);
    if (out.header_bytes < META_HEADER_BYTES || out.header_bytes > b.size()) return fail(error, "its header's size is wrong");
    out.title_id = le32(b, 0x24);
    const u32 text_at = le32(b, 0x34), text_bytes = le32(b, 0x38), table_at = le32(b, 0x50), table_bytes = le32(b, 0x54);
    if (u64(text_at) + text_bytes > b.size() || u64(table_at) + table_bytes > b.size())
        return fail(error, "its text or file table runs past its end");
    const std::span<const u8> text = b.subspan(text_at, text_bytes), table = b.subspan(table_at, table_bytes);
    if (!same_digest(b.subspan(0x3C, 20), sha1::hash(text))) return fail(error, "its text does not match its hash");
    if (!same_digest(b.subspan(0x58, 20), sha1::hash(table))) return fail(error, "its file table does not match its hash");
    out.name = xbox_saves::meta_value(text, "Name");
    if (table.size() < 12) return fail(error, "its file table is too short");
    const u32 count = le32(table, 0), tree = le32(table, 8);
    if (count > 0x10000 || 12 + u64(count) * 20 > tree || tree > table.size()) return fail(error, "its file table's layout is wrong");
    if (!read_tree(table, tree, count, out.files, error)) return false;
    std::memcpy(out.signature.data(), b.data(), out.signature.size());
    out.content_id = sha1::hash(b.subspan(out.signature.size()));
    return true;
}

sha1::digest content_key(const xbox_saves::key16 &hdd_key, u32 title_id) {
    const std::array<u8, 4> id{u8(title_id), u8(title_id >> 8), u8(title_id >> 16), u8(title_id >> 24)};
    return sha1::hmac(hdd_key, id);
}

sha1::digest meta_signature(std::span<const u8> meta, const xbox_saves::key16 &hdd_key) {
    const u32 header = le32(meta, 0x18);
    return sha1::hmac(content_key(hdd_key, le32(meta, 0x24)), meta.subspan(0x14, header - 0x14));
}

bool signed_for(std::span<const u8> meta, const xbox_saves::key16 &hdd_key) {
    if (meta.size() < META_HEADER_BYTES || le32(meta, 0x14) != META_MAGIC || le32(meta, 0x18) < META_HEADER_BYTES ||
        le32(meta, 0x18) > meta.size())
        return false;
    return same_digest(meta.first(20), meta_signature(meta, hdd_key));
}

bool sign(std::vector<u8> &meta, const xbox_saves::key16 &hdd_key, std::string &error) {
    content_meta read;
    if (!read_meta(meta, read, error)) return false;
    const sha1::digest s = meta_signature(meta, hdd_key);
    std::memcpy(meta.data(), s.data(), s.size());
    return true;
}

bool file_matches(const content_file &file, std::span<const u8> bytes) {
    return bytes.size() == file.size && sha1::hash(bytes) == file.hash;
}

std::string title_folder(u32 title_id) {
    char text[16];
    std::snprintf(text, sizeof text, "%08X", title_id);
    return std::string("TDATA/") + text;
}

bool is_offer_id(std::string_view name) {
    return name.size() == 16 && std::all_of(name.begin(), name.end(), [](char c) { return std::isxdigit(static_cast<u8>(c)); });
}

bool is_update_folder(std::string_view name) {
    if (!name.empty() && name[0] == '$') name.remove_prefix(1);
    return !name.empty() && (name[0] == 'u' || name[0] == 'U') && name.size() <= 8;
}

namespace {

void add_folder(fatx::volume &e, const std::string &folder, bool update, const xbox_saves::key16 *hdd_key,
                std::vector<installed_content> &out, std::vector<std::string> &skipped) {
    std::vector<u8> bytes;
    if (!e.read(folder + "/" + std::string(meta_name), bytes)) return; // a folder of something else
    installed_content c;
    std::string why;
    if (!read_meta(bytes, c.meta, why)) {
        skipped.push_back(folder + ": " + why);
        return;
    }
    c.folder = folder;
    c.update = update;
    c.signed_here = hdd_key && signed_for(bytes, *hdd_key);
    out.push_back(std::move(c));
}

} // namespace

bool list_installed(fatx::volume &e, const xbox_saves::key16 *hdd_key, std::vector<installed_content> &out,
                    std::vector<std::string> &skipped, std::string &error) {
    out.clear();
    skipped.clear();
    fatx::entry top;
    if (!e.stat("TDATA", top) || !top.directory()) return true;
    std::vector<fatx::entry> titles;
    if (!e.list("TDATA", titles)) return fail(error, "TDATA: " + e.error());
    for (const fatx::entry &t : titles) {
        if (!t.directory()) continue;
        const std::string title = "TDATA/" + t.name;
        std::vector<fatx::entry> inside;
        if (!e.list(title, inside)) return fail(error, title + ": " + e.error());
        for (const fatx::entry &place : inside) {
            if (!place.directory()) continue;
            const std::string at = title + "/" + place.name;
            if (is_update_folder(place.name)) {
                add_folder(e, at, true, hdd_key, out, skipped);
            } else if (fatx::same_name(place.name, "$c") || fatx::same_name(place.name, "c")) {
                std::vector<fatx::entry> offers;
                if (!e.list(at, offers)) return fail(error, at + ": " + e.error());
                for (const fatx::entry &offer : offers)
                    if (offer.directory()) add_folder(e, at + "/" + offer.name, false, hdd_key, out, skipped);
            }
        }
    }
    return true;
}

bool install(fatx::volume &e, const std::string &folder, const std::vector<std::string> &names, const file_reader &read,
             const xbox_saves::key16 &hdd_key, const fatx::times &stamps, std::string &error) {
    if (std::none_of(names.begin(), names.end(), [](const std::string &n) { return fatx::same_name(n, meta_name); }))
        return fail(error, "the folder has no " + std::string(meta_name));
    for (const std::string &n : names)
        if (!fatx::valid_name(n)) return fail(error, "\"" + n + "\" is not a name the Xbox's disk takes");
    fatx::entry there;
    if (e.stat(folder, there) && !e.remove_tree(folder)) return fail(error, folder + ": " + e.error());
    if (!e.make_directories(folder, stamps)) return fail(error, folder + ": " + e.error());
    std::vector<u8> bytes;
    for (const std::string &n : names) {
        if (!read(n, bytes, error)) return false;
        if (fatx::same_name(n, meta_name) && !sign(bytes, hdd_key, error)) return false;
        if (bytes.size() > 0xFFFFFFFFull) return fail(error, n + " is larger than FATX holds");
        if (!e.write_file(folder + "/" + n, bytes, stamps)) return fail(error, folder + "/" + n + ": " + e.error());
    }
    return true;
}

bool remove(fatx::volume &e, const std::string &folder, std::string &error) {
    fatx::entry there;
    if (!e.stat(folder, there)) return true;
    if (!e.remove_tree(folder)) return fail(error, folder + ": " + e.error());
    return true;
}

} // namespace xbox_content
