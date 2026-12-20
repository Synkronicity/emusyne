#include <cstring>
#include <filesystem>
#include <fstream>

#include "emusyne_build_config.h"
#include "helpers/fatx/xbox_saves.h"
#include "helpers/fatx/xpr_icon.h"
#include "helpers/qcow2/qcow2_image.h"
#include "qcow2_host.h"
#include "xbox_save_files.h"

#include "support.h"

namespace fatx_test {

namespace {

std::vector<u8> utf16(const std::string &text) {
    std::vector<u8> out{0xFF, 0xFE};
    for (const char c : text) {
        out.push_back(static_cast<u8>(c));
        out.push_back(0);
    }
    return out;
}

std::vector<u8> pattern(u64 size, u8 seed) {
    std::vector<u8> out(size);
    for (u64 n = 0; n < size; ++n) out[n] = static_cast<u8>(seed * 31 + n * 7 + (n >> 8));
    return out;
}

fatx::times stamps(u32 day, u32 second) {
    const u32 t = fatx::encode_time({2026, 10, day, 12, 0, second});
    return {t, t + 1, t + 2};
}

// The icon decoder comes with the Xbox's texture formats (xpr_icon.cpp): a build without the Xbox or the PC has none.
constexpr bool icon_decoder = EMUSYNE_HAS_CORE(xbox) || EMUSYNE_HAS_CORE(pc);

void put32(std::vector<u8> &out, size_t at, u32 v) {
    for (u32 n = 0; n < 4; ++n) out[at + n] = static_cast<u8>(v >> (8 * n));
}

// An XPR0 icon file as the Xbox's are laid out: a 2 KiB header (the texture's resource, the end mark),
// then level 0 of a texture of color format `color`, log2 width and height `side_bits`.
std::vector<u8> xpr(u32 color, u32 side_bits, const std::vector<u8> &texels) {
    std::vector<u8> out(0x800, 0xAD);
    std::memcpy(out.data(), "XPR0", 4);
    put32(out, 4, static_cast<u32>(0x800 + texels.size()));
    put32(out, 8, 0x800);
    put32(out, 12, 0x00040001); // a texture
    put32(out, 16, 0);
    put32(out, 20, 0);
    put32(out, 24, 0x29 | color << 8 | 1 << 16 | side_bits << 20 | side_bits << 24);
    put32(out, 28, 0);
    put32(out, 32, 0xFFFFFFFF);
    out.insert(out.end(), texels.begin(), texels.end());
    return out;
}

// A 64x64 DXT1 icon of one color (each block's two colors R5G6B5 0xF800, red; every index 0).
std::vector<u8> red_icon() {
    std::vector<u8> blocks;
    for (u32 n = 0; n < 16 * 16; ++n) blocks.insert(blocks.end(), {0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0});
    return xpr(0x0C, 6, blocks);
}

// A disk's E: as the kernel lays saves out: two titles, three saves, title data, a save with a subfolder.
void populate(fatx::volume &v) {
    check(v.make_directories("UDATA/45530011", stamps(12, 10)) && v.make_directories("TDATA/45530011", stamps(12, 12)) &&
              v.make_directories("UDATA/5451000d", stamps(12, 14)),
          "populate: title folders");
    check(v.write_file("UDATA/45530011/TitleMeta.xbx", utf16("TitleName=Whiplash\r\n"), stamps(12, 10), fatx::A_system) &&
              v.write_file("UDATA/45530011/TitleImage.xbx", red_icon(), stamps(12, 10), fatx::A_system) &&
              v.write_file("UDATA/45530011/SaveImage.xbx", pattern(4096, 2), stamps(12, 10), fatx::A_system),
          "populate: Whiplash's title files");
    check(v.make_directory("UDATA/45530011/42A12B6CE2D5", stamps(12, 38)) &&
              v.write_file("UDATA/45530011/42A12B6CE2D5/SaveMeta.xbx", utf16("Name=Player Data\r\n"), stamps(12, 38)) &&
              v.write_file("UDATA/45530011/42A12B6CE2D5/game00.dat", pattern(53760, 3), stamps(12, 52)) &&
              v.write_file("UDATA/45530011/42A12B6CE2D5/signatures.dat", pattern(512, 4), stamps(12, 52)),
          "populate: Whiplash's save");
    check(v.make_directory("UDATA/45530011/0123456789AB", stamps(13, 2)) &&
              v.write_file("UDATA/45530011/0123456789AB/SaveMeta.xbx", utf16("Name=Second\r\n"), stamps(13, 2)) &&
              v.make_directory("UDATA/45530011/0123456789AB/sub", stamps(13, 4)) &&
              v.write_file("UDATA/45530011/0123456789AB/sub/deep.bin", pattern(20000, 5), stamps(13, 6)) &&
              v.write_file("UDATA/45530011/0123456789AB/empty", {}, stamps(13, 8)),
          "populate: a second save");
    check(v.write_file("TDATA/45530011/cache.bin", pattern(3000, 6), stamps(12, 20)), "populate: title data");
    check(v.write_file("UDATA/5451000d/TitleMeta.xbx", utf16("TitleName=WWE RAW2\r\n"), stamps(12, 14)) &&
              v.make_directory("UDATA/5451000d/02871B605091", stamps(12, 50)) &&
              v.write_file("UDATA/5451000d/02871B605091/SaveMeta.xbx", utf16("Name=Player Settings\r\n"), stamps(12, 50)) &&
              v.write_file("UDATA/5451000d/02871B605091/raw2user.xsv", pattern(347508, 7), stamps(12, 50)),
          "populate: Raw 2's save");
}

// Every item below dir, by path in upper case.
std::map<std::string, tree_item> tree_of(fatx::volume &v, const std::string &dir) {
    std::vector<tree_item> items;
    check(read_tree(v, dir, items), "read the tree below " + dir + ": " + v.error());
    std::map<std::string, tree_item> out;
    for (tree_item &item : items) {
        std::string key = item.path;
        for (char &c : key)
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
        out[key] = std::move(item);
    }
    return out;
}

// What a save folder holds on two volumes, the same: names, bytes, attributes and times.
bool same_save(fatx::volume &a, const std::string &a_path, fatx::volume &b, const std::string &b_path,
               const std::string &label) {
    fatx::entry ea, eb;
    bool good = check(a.stat(a_path, ea) && b.stat(b_path, eb), label + ": both are there");
    good &= check(ea.stamps.created == eb.stamps.created && ea.stamps.written == eb.stamps.written &&
                      ea.stamps.accessed == eb.stamps.accessed,
                  label + ": the folder's times");
    const auto ta = tree_of(a, a_path), tb = tree_of(b, b_path);
    good &= check(ta.size() == tb.size(), label + ": " + std::to_string(ta.size()) + " items, " + std::to_string(tb.size()));
    auto ib = tb.begin();
    for (auto ia = ta.begin(); ia != ta.end() && ib != tb.end(); ++ia, ++ib) {
        const tree_item &x = ia->second, &y = ib->second;
        good &= check(x.e.name == y.e.name && x.e.attributes == y.e.attributes && x.bytes == y.bytes &&
                          x.e.stamps.created == y.e.stamps.created && x.e.stamps.written == y.e.stamps.written &&
                          x.e.stamps.accessed == y.e.stamps.accessed,
                      label + ": " + x.path + " matches " + y.path);
    }
    return good;
}

void icons() {
    xbox_saves::icon image;
    check(!icon_decoder || xbox_saves::decode_xpr_icon(red_icon(), image) && image.width == 64 && image.height == 64 &&
              image.rgba[0] == 255 && image.rgba[1] == 0 && image.rgba[2] == 0 && image.rgba[3] == 255 &&
              image.rgba[(63 * 64 + 63) * 4] == 255,
          "a 64x64 DXT1 icon decodes, red");
    // A swizzled A8R8G8B8 4x4: texel (1, 0) is the second in memory, (0, 1) the third.
    std::vector<u8> texels(4 * 4 * 4, 0);
    const auto texel = [&](u32 index, u8 r, u8 g, u8 b) {
        texels[index * 4 + 0] = b;
        texels[index * 4 + 1] = g;
        texels[index * 4 + 2] = r;
        texels[index * 4 + 3] = 255;
    };
    texel(1, 10, 20, 30);
    texel(2, 40, 50, 60);
    check(!icon_decoder || xbox_saves::decode_xpr_icon(xpr(0x06, 2, texels), image) && image.width == 4 &&
              image.rgba[1 * 4 + 0] == 10 && image.rgba[1 * 4 + 2] == 30 && image.rgba[4 * 4 + 0] == 40 &&
              image.rgba[4 * 4 + 1] == 50,
          "a swizzled A8R8G8B8 icon decodes in place");
    // Refused: cut short, past its own size, a data offset past the end, not a texture, a format not
    // decoded (I8 has no palette), a linear size on a swizzled format, too large.
    std::vector<u8> bad = red_icon();
    bad.resize(bad.size() - 1);
    check(!xbox_saves::decode_xpr_icon(bad, image) && !image.valid(), "a file cut short");
    bad = red_icon();
    put32(bad, 4, 0x900);
    check(!xbox_saves::decode_xpr_icon(bad, image), "a total size short of the texels");
    bad = red_icon();
    put32(bad, 16, 0x10);
    check(!xbox_saves::decode_xpr_icon(bad, image), "a data offset past the end");
    bad = red_icon();
    put32(bad, 8, 0x7FFFFFFF);
    check(!xbox_saves::decode_xpr_icon(bad, image), "a header past the end");
    bad = red_icon();
    put32(bad, 12, 0x00010001);
    check(!xbox_saves::decode_xpr_icon(bad, image), "not a texture");
    check(!xbox_saves::decode_xpr_icon(xpr(0x0B, 2, std::vector<u8>(16, 0)), image), "I8 without a palette");
    check(!xbox_saves::decode_xpr_icon(xpr(0xEE, 2, std::vector<u8>(64, 0)), image), "an unknown format");
    bad = red_icon();
    put32(bad, 28, 63 | 63 << 12 | 3 << 24);
    check(!xbox_saves::decode_xpr_icon(bad, image), "a linear size on DXT1");
    check(!xbox_saves::decode_xpr_icon(xpr(0x06, 15, std::vector<u8>(16, 0)), image), "32768 texels a side");
    check(!xbox_saves::decode_xpr_icon(std::vector<u8>{'X', 'P', 'R', '0'}, image), "four bytes");
    // Every byte of the header and the first texels mutated, a few at a time: decoded or refused.
    rng r(5);
    const std::vector<u8> good = red_icon();
    u32 decoded = 0;
    for (u32 n = 0; n < 20000; ++n) {
        std::vector<u8> mutated = good;
        for (u32 k = 1 + r.below(4); k; --k) {
            const u32 at = r.below(4) ? r.below(40) : r.below(static_cast<u32>(mutated.size()));
            mutated[at] = r.below(2) ? static_cast<u8>(r.next()) : static_cast<u8>(r.below(2) ? 0xFF : 0);
        }
        if (r.below(8) == 0) mutated.resize(r.below(static_cast<u32>(mutated.size())));
        if (xbox_saves::decode_xpr_icon(mutated, image)) {
            ++decoded;
            check(image.valid() && image.width <= 1024 && image.height <= 1024, "a decoded mutation's size");
        } else
            check(!image.valid(), "a refused mutation leaves no icon");
    }
    std::printf("fatx saves: %u of 20000 mutated icons decoded\n", decoded);
}

void meta_and_manifests() {
    check(xbox_saves::meta_value(utf16("TitleName=Whiplash\r\n"), "TitleName") == "Whiplash", "TitleName");
    check(xbox_saves::meta_value(utf16("Name=a\r\nTitleName=b"), "Name") == "a", "the first of two lines");
    check(xbox_saves::meta_value(utf16("Name=a\r\n"), "TitleName").empty(), "a missing key");
    std::vector<u8> no_bom = utf16("Name=x");
    no_bom.erase(no_bom.begin(), no_bom.begin() + 2);
    check(xbox_saves::meta_value(no_bom, "Name") == "x", "no byte-order mark");
    const std::vector<u8> accented{0xFF, 0xFE, 'N', 0, '=', 0, 0xE9, 0, 0x3D, 0xD8, 0x00, 0xDE};
    check(xbox_saves::meta_value(accented, "N") == "\xC3\xA9\xF0\x9F\x98\x80", "UTF-16 to UTF-8, with a surrogate pair");
    check(xbox_saves::meta_value(std::vector<u8>{0xFF}, "N").empty(), "one byte");
    check(xbox_saves::sha256_hex(std::vector<u8>{}) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "SHA-256 of nothing");

    xbox_saves::save_set set;
    set.title_id = "45530011";
    set.title_name = "Whiplash";
    set.saves = {{"42A12B6CE2D5", "Player Data"}};
    set.console = "000000000000 1a2b3c4d";
    set.source = "/a disk/with spaces.qcow2";
    set.captured = 1795050000;
    set.reason = "manual";
    set.entries.push_back({true, 0x10, {1, 2, 3}, 0, {}, "UDATA/45530011", {}});
    set.entries.push_back({false, 0x04, {4, 5, 6}, 42, std::string(64, 'a'), "UDATA/45530011/Title Meta.xbx", {}});
    set.entries.push_back({false, 0x00, {7, 8, 0xFFFFFFFF}, 0, {}, "UDATA/45530011/42A12B6CE2D5/empty", {}});
    xbox_saves::save_set back;
    std::string error;
    check(xbox_saves::save_set::parse(set.text() + "future-line something\n", back, error), "parse: " + error);
    check(back.text() == set.text(), "a manifest reads back as it was written");
    check(back.content_id() == set.content_id(), "the same content id");
    back.captured += 100;
    back.source = "elsewhere";
    back.console.clear();
    check(back.content_id() == set.content_id(), "the content id leaves out where and when");
    back.entries[1].stamps.written ^= 1;
    check(back.content_id() != set.content_id(), "the content id covers the times");
    check(set.newest() == 8, "the newest write");
    check(!xbox_saves::save_set::parse("hello\n", back, error), "not a manifest");
    check(!xbox_saves::save_set::parse("emusyne-xbox-save 1\ntitle 45530011\nf 00 1 2 3 x y z\n", back, error),
          "a damaged entry line");
    check(!xbox_saves::save_set::parse("emusyne-xbox-save 1\ntitle nope\n", back, error), "a bad title id");
}

void gather_and_apply() {
    memory_volume source(u64(4) << 20, 512, 32);
    populate(source.v);
    std::vector<xbox_saves::title_info> titles;
    std::string error;
    check(xbox_saves::list_titles(source.v, titles, error) && titles.size() == 2, "two titles listed: " + error);
    if (titles.size() == 2) {
        // By name: "WWE RAW2" sorts before "Whiplash".
        const xbox_saves::title_info &raw2 = titles[0], &whiplash = titles[1];
        check(whiplash.name == "Whiplash" && whiplash.saves.size() == 2 && whiplash.title_data &&
                  whiplash.title_data_bytes == 3000,
              "Whiplash: two saves and title data");
        check(whiplash.saves.size() == 2 && whiplash.saves[0].id == "0123456789AB" && whiplash.saves[0].name == "Second" &&
                  whiplash.saves[0].files == 3 && whiplash.saves[0].bytes == 20000 + 28,
              "saves newest first, with their sizes");
        check(raw2.name == "WWE RAW2" && raw2.saves.size() == 1 && raw2.saves[0].name == "Player Settings" &&
                  !raw2.title_data,
              "Raw 2");
        check(!whiplash.image.valid() && !whiplash.saves[0].image.valid(), "no icons unless asked");
    }
    check(xbox_saves::list_titles(source.v, titles, error, true) && titles.size() == 2, "list with icons");
    if (titles.size() == 2) {
        const xbox_saves::title_info &raw2 = titles[0], &whiplash = titles[1];
        // Whiplash's SaveImage.xbx is no icon file: its saves fall back to the title's icon.
        check(!icon_decoder || whiplash.image.valid() && whiplash.image.width == 64 && whiplash.saves.size() == 2 &&
                  whiplash.saves[0].image.valid() && whiplash.saves[0].image.rgba == whiplash.image.rgba,
              "a title's icon, and a save falling back to it");
        check(!raw2.image.valid() && !raw2.saves[0].image.valid(), "no icon files, no icons");
    }
    xbox_saves::gather_request request;
    request.title_id = "45530011";
    request.save_ids = {"42a12b6ce2d5"};
    xbox_saves::save_set set;
    std::map<std::string, std::vector<u8>> files;
    check(xbox_saves::gather(source.v, request, set,
                             [&](const xbox_saves::set_entry &e, std::span<const u8> bytes) {
                                 files[e.path] = {bytes.begin(), bytes.end()};
                                 return true;
                             },
                             error),
          "gather one save: " + error);
    check(set.title_name == "Whiplash" && set.saves.size() == 1 && set.saves[0].name == "Player Data" &&
              set.entries.size() == 8 && !set.title_data,
          "the set: the title folder, three title files, the save folder and its three files");
    const xbox_saves::file_source from_map = [&](const xbox_saves::set_entry &e, std::vector<u8> &bytes, std::string &) {
        const auto it = files.find(e.path);
        if (it == files.end()) return false;
        bytes = it->second;
        return true;
    };
    const u32 now = fatx::encode_time({2026, 11, 18, 9, 0, 0});
    memory_volume target(u64(4) << 20, 512, 32);
    xbox_saves::apply_result result;
    check(xbox_saves::apply(target.v, set, from_map, xbox_saves::ES_refuse, now, result, error), "apply: " + error);
    check(result.check.clean() && result.saves_written.size() == 1 && result.existing.empty(), "applied clean");
    same_save(source.v, "UDATA/45530011/42A12B6CE2D5", target.v, "UDATA/45530011/42A12B6CE2D5", "applied save");
    for (const char *name : {"TitleMeta.xbx", "TitleImage.xbx", "SaveImage.xbx"}) {
        fatx::entry a, b;
        std::vector<u8> x, y;
        const std::string path = std::string("UDATA/45530011/") + name;
        check(source.v.stat(path, a) && target.v.stat(path, b) && source.v.read(path, x) && target.v.read(path, y) &&
                  x == y && a.attributes == b.attributes && a.stamps.written == b.stamps.written,
              std::string("the title's ") + name);
    }
    fatx::entry title_dir, udata;
    check(target.v.stat("UDATA/45530011", title_dir) && title_dir.stamps.written == stamps(12, 10).written,
          "the title folder keeps its times");
    check(target.v.stat("UDATA", udata) && udata.stamps.written == now, "UDATA is made now");
    // Again: refused, then replaced, then kept beside.
    check(!xbox_saves::apply(target.v, set, from_map, xbox_saves::ES_refuse, now, result, error) &&
              result.existing.size() == 1,
          "a save there already is refused");
    check(target.v.write_file("UDATA/45530011/42A12B6CE2D5/stale.bin", pattern(100, 9), stamps(14, 0)), "a stale file");
    check(xbox_saves::apply(target.v, set, from_map, xbox_saves::ES_replace, now, result, error) && result.check.clean(),
          "replace: " + error);
    same_save(source.v, "UDATA/45530011/42A12B6CE2D5", target.v, "UDATA/45530011/42A12B6CE2D5", "replaced save");
    check(xbox_saves::apply(target.v, set, from_map, xbox_saves::ES_keep_both, now, result, error) &&
              result.check.clean() && result.saves_written.size() == 1 && result.saves_written[0] != "42A12B6CE2D5" &&
              result.saves_written[0].size() == 12,
          "keep both: " + error);
    if (result.saves_written.size() == 1)
        same_save(source.v, "UDATA/45530011/42A12B6CE2D5", target.v, "UDATA/45530011/" + result.saves_written[0],
                  "kept beside");
    std::vector<xbox_saves::title_info> after;
    check(xbox_saves::list_titles(target.v, after, error) && after.size() == 1 && after[0].saves.size() == 2,
          "two copies of the save");
    // The whole title, with its title data; a file whose bytes do not match is refused.
    request.save_ids.clear();
    request.title_data = true;
    files.clear();
    check(xbox_saves::gather(source.v, request, set,
                             [&](const xbox_saves::set_entry &e, std::span<const u8> bytes) {
                                 files[e.path] = {bytes.begin(), bytes.end()};
                                 return true;
                             },
                             error) &&
              set.saves.size() == 2 && set.title_data,
          "gather a title: " + error);
    memory_volume whole(u64(4) << 20, 512, 32);
    check(xbox_saves::apply(whole.v, set, from_map, xbox_saves::ES_refuse, now, result, error) && result.check.clean(),
          "apply a title: " + error);
    same_save(source.v, "UDATA/45530011/0123456789AB", whole.v, "UDATA/45530011/0123456789AB", "second save");
    same_save(source.v, "TDATA/45530011", whole.v, "TDATA/45530011", "title data");
    files["UDATA/45530011/42A12B6CE2D5/game00.dat"][5] ^= 1;
    memory_volume damaged(u64(4) << 20, 512, 32);
    check(!xbox_saves::apply(damaged.v, set, from_map, xbox_saves::ES_refuse, now, result, error),
          "a file that is not the manifest's is refused");
    // A set naming a path outside its title's folders is refused before anything is written.
    xbox_saves::save_set stray = set;
    stray.entries.push_back({false, 0, {}, 0, {}, "UDATA/99999999/x", {}});
    memory_volume clean_target(u64(4) << 20, 512, 32);
    check(!xbox_saves::apply(clean_target.v, stray, from_map, xbox_saves::ES_refuse, now, result, error),
          "a path outside the title");
    std::vector<fatx::entry> root;
    check(clean_target.v.list("", root) && root.empty(), "nothing written");
    check(!xbox_saves::gather(source.v, {"45530011", {"NOPE00000000"}, true, false}, set, nullptr, error),
          "gathering a save that is not there");
}

void loose_layouts() {
    memory_volume source(u64(4) << 20, 512, 32);
    populate(source.v);
    std::map<std::string, std::vector<u8>> files;
    std::vector<xbox_saves::loose_file> loose;
    // As a save site zips one: a top folder, the title's files and one save; macOS's litter beside it.
    const auto add = [&](const std::string &zip_path, const std::string &volume_path) {
        std::vector<u8> bytes;
        check(source.v.read(volume_path, bytes), "read " + volume_path);
        files[zip_path] = bytes;
        loose.push_back({zip_path, false, bytes.size(), fatx::encode_time({2025, 1, 2, 3, 4, 6})});
    };
    add("Whiplash save/UDATA/45530011/TitleMeta.xbx", "UDATA/45530011/TitleMeta.xbx");
    add("Whiplash save/UDATA/45530011/42A12B6CE2D5/SaveMeta.xbx", "UDATA/45530011/42A12B6CE2D5/SaveMeta.xbx");
    add("Whiplash save/UDATA/45530011/42A12B6CE2D5/game00.dat", "UDATA/45530011/42A12B6CE2D5/game00.dat");
    loose.push_back({"__MACOSX/Whiplash save/UDATA/45530011/._TitleMeta.xbx", false, 10, 0});
    loose.push_back({"Whiplash save/.DS_Store", false, 10, 0});
    loose.push_back({"readme.txt", false, 10, 0});
    // Another title, its paths starting at the title id.
    add("5451000d/02871B605091/SaveMeta.xbx", "UDATA/5451000d/02871B605091/SaveMeta.xbx");
    add("5451000d/02871B605091/raw2user.xsv", "UDATA/5451000d/02871B605091/raw2user.xsv");
    const xbox_saves::file_source from_map = [&](const xbox_saves::set_entry &e, std::vector<u8> &bytes, std::string &) {
        const auto it = files.find(e.origin);
        if (it == files.end()) return false;
        bytes = it->second;
        return true;
    };
    std::vector<xbox_saves::save_set> sets;
    std::string error;
    const u32 now = fatx::encode_time({2026, 11, 18, 9, 0, 0});
    check(xbox_saves::sets_from_files(loose, from_map, now, sets, error) && sets.size() == 2, "two sets: " + error);
    for (const xbox_saves::save_set &set : sets) {
        const bool whiplash = set.title_id == "45530011";
        check(set.saves.size() == 1 && set.saves[0].name == (whiplash ? "Player Data" : "Player Settings"),
              set.title_id + ": its save and its name");
        if (whiplash) check(set.title_name == "Whiplash", "a title name from TitleMeta.xbx");
        memory_volume target(u64(4) << 20, 512, 32);
        xbox_saves::apply_result result;
        check(xbox_saves::apply(target.v, set, from_map, xbox_saves::ES_refuse, now, result, error) &&
                  result.check.clean(),
              set.title_id + ": apply loose files: " + error);
        const std::string save = whiplash ? "UDATA/45530011/42A12B6CE2D5/game00.dat" : "UDATA/5451000d/02871B605091/raw2user.xsv";
        std::vector<u8> a, b;
        fatx::entry e;
        check(source.v.read(save, a) && target.v.read(save, b) && a == b && target.v.stat(save, e) &&
                  e.stamps.written == fatx::encode_time({2025, 1, 2, 3, 4, 6}),
              set.title_id + ": the file, with the loose file's time");
    }
    loose.clear();
    loose.push_back({"notes/readme.txt", false, 10, 0});
    check(!xbox_saves::sets_from_files(loose, from_map, now, sets, error), "no saves in it");
}

std::string fresh_dir(const std::string &work, const std::string &name) {
    const std::filesystem::path dir = std::filesystem::path(work) / name;
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
    std::filesystem::create_directories(dir, ignored);
    return dir.string();
}

// The blobs below dir: files named by a SHA-256 (macOS keeps "._" files beside them on exFAT).
u64 files_below(const std::string &dir) {
    u64 count = 0;
    std::error_code ignored;
    for (std::filesystem::recursive_directory_iterator it(dir, ignored), end; it != end; it.increment(ignored))
        if (it->is_regular_file(ignored) && it->path().filename().string().size() == 64) ++count;
    return count;
}

void archive(const std::string &work) {
    const std::string folder = fresh_dir(work, "archive");
    memory_volume disk(u64(4) << 20, 512, 32);
    populate(disk.v);
    xbox_save_files::backup_result result;
    std::string error;
    const std::time_t first_time = 1795000000;
    check(xbox_save_files::archive_backup(disk.v, folder, "/disks/a.qcow2", "000000000000 1a2b3c4d", first_time,
                                          "manual", nullptr, result, error),
          "back up: " + error);
    check(result.versions == 4 && result.written == 4, "three saves and one title's data: " + std::to_string(result.written));
    const u64 blobs = files_below(folder + "/blobs");
    check(xbox_save_files::archive_backup(disk.v, folder, "/disks/a.qcow2", "000000000000 1a2b3c4d", first_time + 60,
                                          "manual", nullptr, result, error) &&
              result.written == 0,
          "an unchanged disk adds nothing");
    check(files_below(folder + "/blobs") == blobs, "nor blobs");
    // The save changes: one new version, the old one kept.
    std::vector<u8> old_bytes;
    check(disk.v.read("UDATA/45530011/42A12B6CE2D5/game00.dat", old_bytes), "read the old save");
    check(disk.v.write_file("UDATA/45530011/42A12B6CE2D5/game00.dat", pattern(53760, 99), stamps(20, 0)), "the game saves again");
    check(xbox_save_files::archive_backup(disk.v, folder, "/disks/a.qcow2", "000000000000 1a2b3c4d", first_time + 120,
                                          "manual", nullptr, result, error) &&
              result.written == 1,
          "a changed save adds a version");
    std::vector<xbox_save_files::archived_version> versions;
    check(xbox_save_files::archive_list(folder, versions, error) && versions.size() == 5, "five versions listed");
    const xbox_save_files::archived_version *older = nullptr;
    for (const xbox_save_files::archived_version &v : versions)
        if (!v.set.saves.empty() && v.set.saves[0].id == "42A12B6CE2D5" && v.set.newest() == stamps(12, 52).written) older = &v;
    check(versions.size() == 5 && versions[0].set.newest() == stamps(20, 0).written, "newest first by FATX time");
    check(older != nullptr && older->set.captured == first_time && older->set.reason == "manual" &&
              older->set.console == "000000000000 1a2b3c4d" && older->set.source == "/disks/a.qcow2",
          "the older version, with its capture time, reason, console and source");
    if (!older) return;
    // The older version back: refused, then replacing the newer.
    xbox_saves::apply_result applied;
    xbox_save_files::resign_outcome outcome;
    check(!xbox_save_files::archive_restore(disk.v, folder, older->manifest, xbox_saves::ES_refuse, first_time, "",
                                            nullptr, applied, outcome, error),
          "a restore over the save there is refused");
    check(xbox_save_files::archive_restore(disk.v, folder, older->manifest, xbox_saves::ES_replace, first_time, "",
                                           nullptr, applied, outcome, error) &&
              applied.check.clean(),
          "restore: " + error);
    std::vector<u8> now_bytes;
    fatx::entry e;
    check(disk.v.read("UDATA/45530011/42A12B6CE2D5/game00.dat", now_bytes) && now_bytes == old_bytes &&
              disk.v.stat("UDATA/45530011/42A12B6CE2D5/game00.dat", e) && e.stamps.written == stamps(12, 52).written,
          "the old save is back, with its time");
    // A damaged blob is refused.
    const std::string manifest = older->manifest;
    xbox_saves::save_set set;
    {
        std::ifstream in(manifest);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        check(xbox_saves::save_set::parse(text, set, error), "read the manifest");
    }
    std::string game_hash;
    for (const xbox_saves::set_entry &entry : set.entries)
        if (entry.path.ends_with("game00.dat")) game_hash = entry.sha256;
    const std::string blob = folder + "/blobs/" + game_hash.substr(0, 2) + "/" + game_hash;
    {
        std::fstream f(blob, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(10);
        f.put('\x55');
    }
    memory_volume other(u64(4) << 20, 512, 32);
    check(!xbox_save_files::archive_restore(other.v, folder, manifest, xbox_saves::ES_refuse, first_time, "", nullptr,
                                            applied, outcome, error),
          "a damaged blob is refused");
    // Deleting the newer version frees its blob; the older one's stay.
    const u64 before = files_below(folder + "/blobs");
    check(xbox_save_files::archive_delete(folder, versions[0].manifest, error), "delete a version: " + error);
    check(files_below(folder + "/blobs") == before - 1, "the deleted version's own blob goes");
    check(!xbox_save_files::archive_delete(folder, work + "/elsewhere.txt", error), "a file outside the archive");
    check(xbox_save_files::archive_list(folder, versions, error) && versions.size() == 4, "four versions left");
}

void zips(const std::string &work) {
    const std::string folder = fresh_dir(work, "zips");
    memory_volume disk(u64(4) << 20, 512, 32);
    populate(disk.v);
    std::string error;
    xbox_saves::save_set exported;
    const std::string one = folder + "/one.zip";
    check(xbox_save_files::export_zip(disk.v, {"45530011", {"42A12B6CE2D5"}, true, false}, one, "/disks/a.qcow2",
                                      "000000000000 1a2b3c4d", 1795000000, nullptr, exported, error),
          "export a save: " + error);
    check(std::filesystem::path(xbox_save_files::export_path(folder, exported)) ==
              std::filesystem::path(folder) / "Whiplash - Player Data.zip",
          "an export's name: " + xbox_save_files::export_path(folder, exported));
    check(!xbox_save_files::export_zip(disk.v, {"45530011", {"42A12B6CE2D5"}, true, false}, one, "", "", 1795000000,
                                       nullptr, exported, error),
          "an export never writes over a file");
    xbox_save_files::import_package package;
    check(xbox_save_files::open_import(one, 1795000000, package, error) && package.manifest && package.sets.size() == 1,
          "open the export: " + error);
    if (package.sets.size() == 1) {
        check(package.sets[0].console == "000000000000 1a2b3c4d" &&
                  !xbox_save_files::other_console(package.sets[0], "000000000000 1a2b3c4d") &&
                  xbox_save_files::other_console(package.sets[0], "000000000000 99999999") &&
                  xbox_save_files::other_console(package.sets[0], ""),
              "the console it came from");
        memory_volume target(u64(4) << 20, 512, 32);
        xbox_saves::apply_result result;
        xbox_save_files::resign_outcome outcome;
        check(xbox_save_files::import_set(target.v, package, package.sets[0], xbox_saves::ES_refuse, 1795000000,
                                          "", nullptr, result, outcome, error) &&
                  result.check.clean(),
              "import the export: " + error);
        same_save(disk.v, "UDATA/45530011/42A12B6CE2D5", target.v, "UDATA/45530011/42A12B6CE2D5", "zip round trip");
    }
    // A title with its data, unpacked to a folder without the manifest (another tool's), imported from there.
    xbox_saves::save_set title;
    const std::string all = folder + "/all.zip";
    check(xbox_save_files::export_zip(disk.v, {"45530011", {}, true, true}, all, "", "", 1795000000, nullptr, title,
                                      error) &&
              title.saves.size() == 2 && title.title_data,
          "export a title with its data: " + error);
    check(xbox_save_files::open_import(all, 1795000000, package, error) && package.sets.size() == 1, "reopen it");
    const std::string unpacked = fresh_dir(work, "unpacked");
    for (const xbox_saves::set_entry &e : package.sets[0].entries) {
        const std::filesystem::path path = std::filesystem::path(unpacked) / "My saves" / e.path;
        std::error_code ignored;
        if (e.directory) {
            std::filesystem::create_directories(path, ignored);
            continue;
        }
        std::filesystem::create_directories(path.parent_path(), ignored);
        std::vector<u8> bytes;
        check(package.read(e, bytes, error), "read " + e.path);
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(bytes.data()),
                                                    static_cast<std::streamsize>(bytes.size()));
    }
    xbox_save_files::import_package loose;
    check(xbox_save_files::open_import(unpacked, 1795000000, loose, error) && !loose.manifest && loose.sets.size() == 1 &&
              loose.sets[0].saves.size() == 2 && loose.sets[0].title_data && loose.sets[0].title_name == "Whiplash",
          "a folder without a manifest: " + error);
    if (loose.sets.size() == 1) {
        memory_volume target(u64(4) << 20, 512, 32);
        xbox_saves::apply_result result;
        xbox_save_files::resign_outcome outcome;
        check(xbox_save_files::import_set(target.v, loose, loose.sets[0], xbox_saves::ES_refuse, 1795000000, "",
                                          nullptr, result, outcome, error) &&
                  result.check.clean(),
              "import the folder: " + error);
        std::vector<u8> a, b;
        check(disk.v.read("UDATA/45530011/0123456789AB/sub/deep.bin", a) &&
                  target.v.read("UDATA/45530011/0123456789AB/sub/deep.bin", b) && a == b,
              "a file from the folder");
        check(disk.v.read("TDATA/45530011/cache.bin", a) && target.v.read("TDATA/45530011/cache.bin", b) && a == b,
              "title data from the folder");
    }
    // Not a zip; a zip of something else.
    const std::string junk = folder + "/junk.zip";
    std::ofstream(junk, std::ios::binary) << "not a zip at all";
    check(!xbox_save_files::open_import(junk, 1795000000, package, error), "a file that is not a zip");
}

// The kernel's own saves, from the fixture disk, exported and imported into a new disk's E:.
void fixture_round_trip(const std::string &work, const std::string &fixture) {
    std::error_code exists_error;
    if (fixture.empty() || !std::filesystem::exists(fixture, exists_error)) {
        std::printf("fatx saves: no fixture disk: its round trip is skipped\n");
        return;
    }
    std::string error;
    std::unique_ptr<qcow2::file_io> file = qcow2_host::open_file(fixture, false, error, true);
    qcow2::image image;
    if (!check(file && image.open(std::move(file), fixture, qcow2_host::options(), error), "open the fixture: " + error))
        return;
    fatx::qcow2_io io(image);
    fatx::volume e;
    if (!check(e.open_partition(io, 'E'), "open E:")) return;
    const std::string folder = fresh_dir(work, "fixture");
    const std::string zip = folder + "/whiplash.zip";
    xbox_saves::save_set set;
    check(xbox_save_files::export_zip(e, {"45530011", {"42A12B6CE2D5"}, true, false}, zip, fixture, "", 1795000000,
                                      nullptr, set, error),
          "export Whiplash's save: " + error);
    fatx::piece_io disk(u64(8) << 30);
    fatx::format_options options;
    options.zeroed = true;
    const fatx::partition *p = fatx::find_partition('E');
    check(fatx::format(disk, p->offset, p->size, options, error), "format E:");
    fatx::volume target;
    check(target.open_partition(disk, 'E') && target.make_directory("UDATA", {1, 1, 1}), "a new E:");
    xbox_save_files::import_package package;
    check(xbox_save_files::open_import(zip, 1795000000, package, error) && package.sets.size() == 1, "open the zip");
    xbox_saves::apply_result result;
    xbox_save_files::resign_outcome outcome;
    check(package.sets.size() == 1 &&
              xbox_save_files::import_set(target, package, package.sets[0], xbox_saves::ES_refuse, 1795000000, "",
                                          nullptr, result, outcome, error) &&
              result.check.clean(),
          "import Whiplash's save: " + error);
    same_save(e, "UDATA/45530011/42A12B6CE2D5", target, "UDATA/45530011/42A12B6CE2D5", "the kernel's save");
}

} // namespace

int run_saves(const std::string &work, const std::string &fixture) {
    std::error_code ignored;
    std::filesystem::create_directories(work, ignored);
    meta_and_manifests();
    icons();
    gather_and_apply();
    loose_layouts();
    archive(work);
    zips(work);
    fixture_round_trip(work, fixture);
    return finish("saves");
}

} // namespace fatx_test
