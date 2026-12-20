// An Xbox game's downloadable content and updates (xbox_content.h): ContentMeta.xbx read, checked, signed
// for a console and signed again for another; content folders put on an E: in memory, listed and removed.
#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>
#include <unistd.h>

#include <filesystem>
#include <fstream>

#include "game_content.h"
#include "helpers/fatx/xbox_content.h"
#include "support.h"
#include "xbox_game_content.h"

namespace fatx_test {

namespace {

void put32(std::vector<u8> &b, size_t at, u32 v) {
    for (u32 i = 0; i < 4; ++i) b[at + i] = u8(v >> (8 * i));
}
void put16(std::vector<u8> &b, size_t at, u32 v) { b[at] = u8(v), b[at + 1] = u8(v >> 8); }

std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<u8>(c)));
    return s;
}

struct built_file {
    std::string name;
    std::vector<u8> bytes;
};

// A ContentMeta.xbx laid out as Halo 2's packages are: the header, the text, the file table (count, a word,
// the tree's offset; a hash a file; the tree of names, its root first), signed with `hdd_key`.
std::vector<u8> build_meta(u32 title_id, const std::string &name, const std::vector<built_file> &files,
                           const xbox_saves::key16 &hdd_key) {
    std::vector<u8> out(xbox_content::META_HEADER_BYTES, 0);
    put32(out, 0x14, xbox_content::META_MAGIC);
    put32(out, 0x18, xbox_content::META_HEADER_BYTES);
    put32(out, 0x1C, 1);
    put32(out, 0x20, 1);
    put32(out, 0x24, title_id);
    put32(out, 0x28, 1);
    put32(out, 0x2C, title_id);
    put32(out, 0x30, 1);
    const std::string text = "[Default]\r\nName=" + name + "\r\n";
    std::vector<u8> utf16{0xFF, 0xFE};
    for (const char c : text) utf16.push_back(u8(c)), utf16.push_back(0);
    put32(out, 0x34, static_cast<u32>(out.size()));
    put32(out, 0x38, static_cast<u32>(utf16.size()));
    const sha1::digest text_hash = sha1::hash(utf16);
    std::memcpy(&out[0x3C], text_hash.data(), 20);
    out.insert(out.end(), utf16.begin(), utf16.end());
    while (out.size() % 16) out.push_back(0);

    // The tree: names sorted without case, the middle one the root, laid out root first.
    std::vector<u32> order(files.size());
    for (u32 i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](u32 a, u32 b) { return lower(files[a].name) < lower(files[b].name); });
    std::vector<u8> tree;
    std::function<u32(size_t, size_t)> place = [&](size_t first, size_t end) -> u32 {
        if (first >= end) return 0;
        const size_t middle = (first + end) / 2;
        const u32 at = static_cast<u32>(tree.size());
        const built_file &f = files[order[middle]];
        tree.resize(tree.size() + 22 + f.name.size());
        put16(tree, at + 4, 1);
        put16(tree, at + 6, static_cast<u32>(f.name.size()));
        put32(tree, at + 8, static_cast<u32>(f.bytes.size()));
        put32(tree, at + 16, static_cast<u32>(f.bytes.size()));
        put16(tree, at + 20, order[middle]);
        std::memcpy(&tree[at + 22], f.name.data(), f.name.size());
        while (tree.size() % 4) tree.push_back(0);
        const u32 left = place(first, middle), right = place(middle + 1, end);
        put16(tree, at, left);
        put16(tree, at + 2, right);
        return at;
    };
    place(0, order.size());
    std::vector<u8> table(12, 0);
    put32(table, 0, static_cast<u32>(files.size()));
    put32(table, 8, static_cast<u32>(12 + 20 * files.size()));
    for (const built_file &f : files) {
        const sha1::digest h = sha1::hash(f.bytes);
        table.insert(table.end(), h.begin(), h.end());
    }
    table.insert(table.end(), tree.begin(), tree.end());
    put32(out, 0x50, static_cast<u32>(out.size()));
    put32(out, 0x54, static_cast<u32>(table.size()));
    const sha1::digest table_hash = sha1::hash(table);
    std::memcpy(&out[0x58], table_hash.data(), 20);
    out.insert(out.end(), table.begin(), table.end());
    std::string error;
    check(xbox_content::sign(out, hdd_key, error), "a built ContentMeta.xbx signs: " + error);
    return out;
}

std::vector<u8> filled(size_t size, u8 seed) {
    std::vector<u8> out(size);
    for (size_t n = 0; n < size; ++n) out[n] = static_cast<u8>(seed + n * 13 + (n >> 7));
    return out;
}

void keys_and_meta() {
    xbox_saves::key16 key_a{}, key_b{};
    for (u32 i = 0; i < 16; ++i) key_a[i] = u8(i), key_b[i] = u8(0xA0 + i);
    // HMAC-SHA1 under the HDD key of the title ID's bytes, as Python's hmac gives it for this key.
    const sha1::digest key = xbox_content::content_key(key_a, 0x4D530064);
    static constexpr u8 expected[20]{0xdb, 0x1c, 0xdd, 0xc1, 0x02, 0xb8, 0x34, 0x58, 0xe3, 0x9c,
                                     0xc9, 0xe5, 0x57, 0xfe, 0xa8, 0xc0, 0xc0, 0xfd, 0xaa, 0xa7};
    check(!std::memcmp(key.data(), expected, 20), "a title's content key");

    const std::vector<built_file> files{{"patch.lvl", filled(3000, 1)},
                                        {"containment.map", filled(9000, 2)},
                                        {"ContentImage.xbx", filled(6144, 3)},
                                        {"patch_v3.lvl", filled(1200, 4)},
                                        {"warlock.map", filled(7000, 5)}};
    std::vector<u8> meta = build_meta(0x4D530064, "Bonus Map Pack", files, key_a);
    xbox_content::content_meta read;
    std::string error;
    check(xbox_content::read_meta(meta, read, error), "a ContentMeta.xbx reads: " + error);
    check(read.title_id == 0x4D530064 && read.name == "Bonus Map Pack" && read.files.size() == 5, "its title, name and files");
    bool all = read.files.size() == 5;
    for (const xbox_content::content_file &f : read.files)
        all = all && f.index < files.size() && f.name == files[f.index].name && xbox_content::file_matches(f, files[f.index].bytes);
    check(all, "each file's name, size and hash by its index");
    check(!xbox_content::file_matches(read.files[0], files[1].bytes), "another file's bytes do not match");
    check(xbox_content::signed_for(meta, key_a) && !xbox_content::signed_for(meta, key_b), "signed for its console alone");
    const std::vector<u8> before = meta;
    check(xbox_content::sign(meta, key_b, error) && xbox_content::signed_for(meta, key_b) && !xbox_content::signed_for(meta, key_a),
          "signed again for another console");
    check(std::equal(meta.begin() + 20, meta.end(), before.begin() + 20) && !std::equal(meta.begin(), meta.begin() + 20, before.begin()),
          "only the signature changes");
    xbox_content::content_meta again;
    check(xbox_content::read_meta(meta, again, error) && again.content_id == read.content_id, "its content ID stays");

    std::vector<u8> bad = meta;
    bad[0x90] ^= 1;
    check(!xbox_content::read_meta(bad, again, error) && error.find("text") != std::string::npos, "a changed text is found");
    bad = meta;
    bad.back() ^= 1;
    check(!xbox_content::read_meta(bad, again, error) && error.find("file table") != std::string::npos, "a changed table is found");
    bad = meta;
    bad[0x14] = 'Y';
    check(!xbox_content::read_meta(bad, again, error), "no XCSF, no ContentMeta");
    bad = meta;
    bad[0x30] ^= 1;
    check(!xbox_content::signed_for(bad, key_b), "a changed header word breaks the signature");

    check(xbox_content::is_offer_id("26e9a226137e6e75") && xbox_content::is_offer_id("26E9A226137E6E75") &&
              !xbox_content::is_offer_id("26e9a226137e6e7") && !xbox_content::is_offer_id("26e9a226137e6e7g"),
          "offer IDs");
    check(xbox_content::is_update_folder("$u") && xbox_content::is_update_folder("u803") && xbox_content::is_update_folder("uRF") &&
              !xbox_content::is_update_folder("$c") && !xbox_content::is_update_folder("saves"),
          "update folders");
}

void folders_on_e() {
    xbox_saves::key16 here{};
    for (u32 i = 0; i < 16; ++i) here[i] = u8(0x30 + i);
    xbox_saves::key16 elsewhere{};
    elsewhere[3] = 9;
    memory_volume e(u64(64) << 20, 512, 32);
    const std::vector<built_file> files{{"warlock.map", filled(70000, 7)}, {"ContentImage.xbx", filled(6144, 8)}};
    std::vector<built_file> all = files;
    all.push_back({std::string(xbox_content::meta_name), build_meta(0x4D530064, "Bonus Map Pack", files, elsewhere)});
    const std::vector<built_file> update_files{{"default.xbe", filled(40000, 9)}};
    std::vector<built_file> update = update_files;
    update.push_back({std::string(xbox_content::meta_name), build_meta(0x4D530064, "Update", update_files, elsewhere)});

    const auto reader = [](const std::vector<built_file> &set) {
        return [&set](const std::string &name, std::vector<u8> &bytes, std::string &error) {
            for (const built_file &f : set)
                if (f.name == name) {
                    bytes = f.bytes;
                    return true;
                }
            error = name + " is not in the set";
            return false;
        };
    };
    const auto names = [](const std::vector<built_file> &set) {
        std::vector<std::string> out;
        for (const built_file &f : set) out.push_back(f.name);
        return out;
    };
    const fatx::times stamps{0x5A210000, 0x5A210000, 0x5A210000};
    const std::string offer = xbox_content::title_folder(0x4D530064) + "/$c/26e9a226137e6e75";
    const std::string updates = xbox_content::title_folder(0x4D530064) + "/$u";
    std::string error;
    check(offer == "TDATA/4D530064/$c/26e9a226137e6e75", "a title's content folder");
    check(xbox_content::install(e.v, offer, names(all), reader(all), here, stamps, error), "content installed: " + error);
    check(xbox_content::install(e.v, updates, names(update), reader(update), here, stamps, error), "an update installed: " + error);
    std::vector<xbox_content::installed_content> found;
    std::vector<std::string> skipped;
    check(xbox_content::list_installed(e.v, &here, found, skipped, error) && found.size() == 2 && skipped.empty(),
          "both listed: " + error);
    bool content = false, upd = false;
    for (const xbox_content::installed_content &c : found) {
        if (c.folder == offer) content = !c.update && c.signed_here && c.meta.name == "Bonus Map Pack";
        if (c.folder == updates) upd = c.update && c.signed_here && c.meta.files.size() == 1;
    }
    check(content && upd, "each where it was put, signed for this console");
    std::vector<u8> back;
    check(e.v.read(offer + "/warlock.map", back) && back == files[0].bytes, "its files as they were");
    check(xbox_content::list_installed(e.v, &elsewhere, found, skipped, error) && found.size() == 2 &&
              !found[0].signed_here && !found[1].signed_here,
          "not signed for the console it came from");
    check(xbox_content::install(e.v, offer, names(all), reader(all), here, stamps, error), "installed again over itself");
    check(xbox_content::remove(e.v, offer, error) && xbox_content::list_installed(e.v, &here, found, skipped, error) &&
              found.size() == 1 && found[0].update,
          "content removed, the update kept");
    std::vector<std::string> no_meta{"warlock.map"};
    check(!xbox_content::install(e.v, offer, no_meta, reader(all), here, stamps, error), "a folder without ContentMeta.xbx refused");
    check(e.v.check().clean(), "E: checks clean");
}

namespace fs = std::filesystem;

void write_set(const fs::path &folder, const std::vector<built_file> &set) {
    fs::create_directories(folder);
    for (const built_file &f : set) {
        std::ofstream out(folder / f.name, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(f.bytes.data()), static_cast<std::streamsize>(f.bytes.size()));
    }
}

// The game content library's Xbox folders: found by their ContentMeta.xbx, a game's folder for them, its choices,
// and E: brought in line (on, off, signed again for this console); content kept from E: and added from elsewhere.
void library_folders() {
    namespace gc = xbox_game_content;
    const fs::path work = fs::temp_directory_path() / ("emusyne-xbox-content-" + std::to_string(::getpid()));
    fs::remove_all(work);
    const fs::path root = work / "library";
    xbox_saves::key16 here{}, elsewhere{};
    for (u32 i = 0; i < 16; ++i) here[i] = u8(0x30 + i), elsewhere[i] = u8(0x70 + i);
    const u32 halo2 = 0x4D530064;
    const std::vector<built_file> maps{{"warlock.map", filled(70000, 7)}, {"ContentImage.xbx", filled(6144, 8)}};
    std::vector<built_file> pack = maps;
    pack.push_back({std::string(xbox_content::meta_name), build_meta(halo2, "Bonus Map Pack", maps, elsewhere)});
    const std::vector<built_file> xbe{{"default.xbe", filled(40000, 9)}};
    std::vector<built_file> update = xbe;
    update.push_back({std::string(xbox_content::meta_name), build_meta(halo2, "Update", xbe, elsewhere)});
    const fs::path game = root / "Games" / "Halo 2 [4D530064]";
    write_set(game / "$c" / "26e9a226137e6e75", pack);
    write_set(game / "$u", update);
    write_set(root / "Loose" / "Bonus", pack); // not named for its offer ID

    std::vector<gc::library_item> items;
    std::vector<std::string> skipped;
    check(gc::list_library(root.string(), items, skipped) && items.size() == 2 && skipped.size() == 1, "two folders, one passed over");
    bool shape = items.size() == 2 && items[0].update && !items[1].update;
    if (shape) {
        shape = fs::path(items[0].game_folder) == fs::weakly_canonical(game) && items[0].choice_name == "$u" &&
                items[1].choice_name == "$c/26e9a226137e6e75" && items[1].place == "$c/26e9a226137e6e75" &&
                items[1].files.size() == 3;
    }
    if (!check(shape, "the update first, the game's folder above $c, their names and places"))
        for (const gc::library_item &item : items)
            std::printf("    %s | %s | %s | %s | %zu\n", item.folder.c_str(), item.game_folder.c_str(), item.choice_name.c_str(),
                        item.place.c_str(), item.files.size());

    memory_volume e(u64(64) << 20, 512, 32);
    std::vector<std::string> done;
    std::string error;
    check(gc::sync_all(e.v, here, root.string(), done, error) && done.size() == 2, "both put on E: " + error);
    std::vector<xbox_content::installed_content> there;
    check(xbox_content::list_installed(e.v, &here, there, skipped, error) && there.size() == 2 && there[0].signed_here &&
              there[1].signed_here,
          "signed for this console there");
    check(gc::sync_all(e.v, here, root.string(), done, error) && done.empty(), "nothing to do the second time");

    game_content::choices chosen;
    chosen.off.insert("$c/26e9a226137e6e75");
    check(game_content::write_choices(root.string(), items[0].game_folder, chosen, error), "content switched off");
    check(gc::sync_all(e.v, here, root.string(), done, error) && done.size() == 1 && done[0].starts_with("off E: "),
          "taken off E:");
    chosen = {};
    chosen.update_chosen = true;
    check(game_content::write_choices(root.string(), items[0].game_folder, chosen, error) &&
              gc::sync_all(e.v, here, root.string(), done, error) && done.size() == 2,
          "no update, the content on again");
    check(xbox_content::list_installed(e.v, &here, there, skipped, error) && there.size() == 1 && !there[0].update,
          "the content alone on E:");

    // There, signed for another console: signed again, its files left as they are.
    std::vector<u8> meta;
    check(e.v.read(there[0].folder + "/ContentMeta.xbx", meta), "read it back");
    check(xbox_content::sign(meta, elsewhere, error) && e.v.write_file(there[0].folder + "/ContentMeta.xbx", meta, gc::now_stamps()),
          "signed for elsewhere");
    check(gc::sync_all(e.v, here, root.string(), done, error) && done.size() == 1 && done[0].starts_with("signed for this console"),
          "signed again here");

    // Content on E: the library lacks, kept into it; a folder from elsewhere added.
    const std::vector<built_file> other_maps{{"relic.map", filled(5000, 11)}};
    std::vector<built_file> other = other_maps;
    other.push_back({std::string(xbox_content::meta_name), build_meta(halo2, "Other Pack", other_maps, here)});
    const auto reader = [&other](const std::string &name, std::vector<u8> &bytes, std::string &) {
        for (const built_file &f : other)
            if (f.name == name) bytes = f.bytes;
        return true;
    };
    std::vector<std::string> names;
    for (const built_file &f : other) names.push_back(f.name);
    check(xbox_content::install(e.v, "TDATA/4D530064/$c/0123456789abcdef", names, reader, here, gc::now_stamps(), error),
          "other content on E:");
    check(xbox_content::list_installed(e.v, &here, there, skipped, error) && there.size() == 2, "listed");
    gc::library_item kept;
    const xbox_content::installed_content *loose = nullptr;
    for (const xbox_content::installed_content &c : there)
        if (c.meta.name == "Other Pack") loose = &c;
    check(loose && gc::keep_from_disk(e.v, *loose, root.string(), "Halo 2", kept, error) &&
              fs::path(kept.game_folder) == fs::weakly_canonical(game) && kept.choice_name == "0123456789abcdef",
          "kept into the game's folder: " + error);
    write_set(work / "elsewhere" / "fedcba9876543210", pack);
    gc::library_item added;
    check(gc::add_folder(root.string(), (work / "elsewhere" / "fedcba9876543210").string(), "Halo 2", added, error) &&
              added.meta.content_id == items[1].meta.content_id,
          "the same content added again is the one already there");
    write_set(work / "elsewhere2" / "Pack", other);
    check(!gc::add_folder(root.string(), (work / "elsewhere2" / "Pack").string(), "Halo 2", added, error), "a folder not named for its offer");
    check(e.v.check().clean(), "E: clean after the syncs");
    fs::remove_all(work);
}

} // namespace

void xbox_content_tests() {
    keys_and_meta();
    folders_on_e();
    library_folders();
}

// A ContentMeta.xbx from elsewhere, read and described (no key: its signature is not checked).
int run_content(const std::string &path) {
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) {
        std::fprintf(stderr, "%s: cannot open\n", path.c_str());
        return 1;
    }
    std::vector<u8> bytes;
    u8 buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) bytes.insert(bytes.end(), buf, buf + n);
    std::fclose(f);
    xbox_content::content_meta m;
    std::string error;
    if (!xbox_content::read_meta(bytes, m, error)) {
        std::printf("%s: %s\n", path.c_str(), error.c_str());
        return 1;
    }
    std::printf("title %08X  \"%s\"  header %u bytes  %zu files\n", m.title_id, m.name.c_str(), m.header_bytes, m.files.size());
    for (const xbox_content::content_file &file : m.files)
        std::printf("  %u  %-20s %12llu bytes\n", file.index, file.name.c_str(), static_cast<unsigned long long>(file.size));
    return 0;
}

} // namespace fatx_test
