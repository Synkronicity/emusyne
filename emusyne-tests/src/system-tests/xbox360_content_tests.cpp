// Xbox 360 titles in packages (arcade titles, demos): a package made here, with no game in it and no signature, read, told from
// other files, put on a drive in memory and on a drive's image, listed and taken off again; and the games lists' scan of a folder.
// What the console makes of a real one is not tested here (it checks Microsoft's signature, which nothing here can make).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "app_settings.h"
#include "emusyne_build_config.h"
#include "full_sys.h"
#include "helpers/fatx/fatx.h"
#include "helpers/fatx/xbox360_content.h"
#include "helpers/sha1.h"
#include "launch_extension.h"
#include "miniz.h"
#include "zip_entry.h"
#include "library_scan.h"
#include "qcow2_host.h"
#include "helpers/hardware_catalog.h"
#include "xbox360_game_content.h"
#if defined(__linux__)
#include <sys/stat.h>
#endif

// The scan's own needs of the GUI: no saved machines here, and a path kept as it is.
std::string AppSettings::usage_path(const char *path) { return path ? path : ""; }
bool read_machine_bundle(const char *, machine_bundle_manifest &) { return false; }

namespace fs = std::filesystem;
namespace gc = xbox360_game_content;
using namespace xbox360_content;

namespace {
int failures = 0;
void check(bool ok, const std::string &what) {
    if (ok) return;
    ++failures;
    std::printf("FAIL: %s\n", what.c_str());
}

void put32(std::vector<u8> &b, size_t at, u32 v) {
    for (u32 i = 0; i < 4; ++i) b[at + i] = static_cast<u8>(v >> (24 - 8 * i));
}
void put_text(std::vector<u8> &b, size_t at, std::string_view text) {
    for (size_t i = 0; i < text.size(); ++i) b[at + 2 * i + 1] = static_cast<u8>(text[i]);
}

struct wanted_package {
    const char *magic{"LIVE"};
    u32 title{0x58410000};
    u32 type{CT_arcade};
    std::string name{"A Test Title"};
    std::vector<std::pair<u64, u32>> licenses; // ID, bits
    u32 blocks{200};                           // data blocks at least: over 170, two levels of hash tables
    const char *file{"default.xex"};
};

// An executable's header with its execution info, and nothing to run.
std::vector<u8> executable(u32 title) {
    std::vector<u8> x(0x2000);
    std::memcpy(x.data(), "XEX2", 4);
    put32(x, 0x14, 1);
    put32(x, 0x18, 0x00040006), put32(x, 0x1C, 0x100);
    put32(x, 0x100, 0x11223344), put32(x, 0x104, 0x00000203), put32(x, 0x10C, title);
    return x;
}

// A read-only package (one hash table a level), its hashes right.
std::vector<u8> make_package(const wanted_package &want) {
    constexpr u32 B = 0x1000, GROUP = 0xAA, BASE = 0xB000;
    std::vector<u8> x = executable(want.title);
    x.resize(size_t{want.blocks} * B, 0x5A);
    const u32 count = 1 + static_cast<u32>(x.size() / B);
    std::vector<u8> table(B);
    std::memcpy(table.data(), want.file, std::strlen(want.file));
    table[0x28] = static_cast<u8>(0x40 | std::strlen(want.file));
    for (const u32 at : {0x29u, 0x2Cu})
        for (u32 i = 0; i < 3; ++i) table[at + i] = static_cast<u8>((count - 1) >> (8 * i));
    table[0x2F] = 1;
    table[0x32] = table[0x33] = 0xFF;
    put32(table, 0x34, static_cast<u32>(x.size()));
    const auto place = [&](u32 n) { return size_t{BASE} + size_t{n + n / GROUP + 1 + (n >= GROUP ? 1 : 0)} * B; };
    std::vector<u8> p(place(count - 1) + B);
    std::vector<u8> ones(B), top;
    for (u32 first = 0; first < count; first += GROUP) {
        std::vector<u8> hashes(B);
        for (u32 n = first; n < std::min(count, first + GROUP); ++n) {
            const u8 *const from = n ? x.data() + size_t{n - 1} * B : table.data();
            std::memcpy(p.data() + place(n), from, B);
            const sha1::digest d = sha1::hash({from, B});
            std::memcpy(&hashes[0x18 * (n - first)], d.data(), 20);
            hashes[0x18 * (n - first) + 20] = 0x80;
        }
        std::memcpy(p.data() + place(first) - B, hashes.data(), B);
        const sha1::digest d = sha1::hash(hashes);
        std::memcpy(&ones[0x18 * (first / GROUP)], d.data(), 20);
        top = hashes;
    }
    if (count > GROUP) {
        std::memcpy(p.data() + place(GROUP) - 2 * B, ones.data(), B);
        top = ones;
    }
    std::memcpy(p.data(), want.magic, 4);
    for (size_t i = 0; i < want.licenses.size(); ++i) {
        put32(p, 0x22C + 16 * i, static_cast<u32>(want.licenses[i].first >> 32));
        put32(p, 0x230 + 16 * i, static_cast<u32>(want.licenses[i].first));
        put32(p, 0x234 + 16 * i, want.licenses[i].second);
    }
    put32(p, 0x340, 0xAD0E), put32(p, 0x344, want.type), put32(p, 0x348, 2), put32(p, 0x360, want.title);
    p[0x379] = 0x24, p[0x37B] = 1, p[0x37C] = 1;
    const sha1::digest d = sha1::hash(top);
    std::memcpy(&p[0x381], d.data(), 20);
    put32(p, 0x395, count);
    put_text(p, 0x411, want.name), put_text(p, 0x1691, want.name);
    const sha1::digest id = sha1::hash({p.data() + 0x344, BASE - 0x344});
    std::memcpy(&p[0x32C], id.data(), 20);
    return p;
}

bool write(const fs::path &path, const std::vector<u8> &bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    return static_cast<bool>(out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size())));
}

package_header header_of(const std::vector<u8> &bytes) {
    package_header h;
    std::string error;
    check(read_package_header(bytes, h, error), "a package's header: " + error);
    return h;
}

constexpr u64 ANYONE = ~0ull, A_CONSOLE = 0xF000000000000001ull, A_PROFILE = 0x0009000000000001ull;

void headers_and_licenses() {
    const package_header h = header_of(make_package({.licenses = {{ANYONE, 1}}}));
    check(h.magic == "LIVE" && h.content_type == CT_arcade && h.title_id == 0x58410000 && h.display_name == "A Test Title", "the header's fields");
    package_header named;
    named.display_name = "Hydro Thunder", named.title_name = "Hydro Thunder Hurricane", named.content_type = CT_arcade;
    check(named.name() == "Hydro Thunder Hurricane", "an arcade game goes by its title's name");
    named.content_type = CT_demo;
    check(named.name() == "Hydro Thunder", "a demo by its package's");
    named.display_name.clear();
    check(named.name() == "Hydro Thunder Hurricane", "one without a name of its own by its title's");
    const auto of = [](std::vector<std::pair<u64, u32>> licenses) { return header_of(make_package({.licenses = std::move(licenses)})).licenses; };
    license_summary l = of({{ANYONE, 1}});
    check(l.anyone_full && l.anyone_opens && !l.someone_full, "licensed in full to anyone");
    l = of({{ANYONE, 0}});
    check(!l.anyone_full && l.anyone_opens && !l.someone_full, "a trial for anyone");
    l = of({{ANYONE, 0}, {A_CONSOLE, 1}, {A_PROFILE, 1}});
    check(!l.anyone_full && l.anyone_opens && l.someone_full, "a trial, in full for a console and a profile");
    l = of({{A_CONSOLE, 1}});
    check(!l.anyone_full && !l.anyone_opens && l.someone_full, "for one console alone");
    l = of({{0, 0}, {ANYONE, 1}});
    check(!l.anyone_full && !l.anyone_opens && !l.someone_full, "an ID of 0 ends the table");
}

void on_a_drive() {
    std::vector<u8> bytes(32u << 20);
    fatx::memory_io disk(bytes);
    fatx::format_options options;
    options.kind = fatx::family::xbox360;
    std::string error;
    fatx::volume data;
    check(fatx::format(disk, 0, bytes.size(), options, error) && data.open(disk, 0, bytes.size(), fatx::hdd_sector_bytes), "a drive in memory");
    const fatx::times stamps{1, 1, 1};
    const std::vector<u8> arcade = make_package({.licenses = {{ANYONE, 0}}}), demo = make_package({.title = 0x4D530001, .type = CT_demo, .name = "A Demo", .blocks = 20});
    installed_content put;
    check(install_content(data, arcade, "1234ABCD", stamps, put, error), "an arcade title installed: " + error);
    check(put.path == "Content/0000000000000000/58410000/000D0000/1234ABCD" && put.info.title() && !put.info.title_update(), "where the system looks: " + put.path);
    check(install_content(data, demo, "demo", stamps, put, error) && put.path == "Content/0000000000000000/4D530001/00080000/demo", "a demo installed");
    // A name FATX does not take: the content ID's, as Xbox Live names them.
    check(install_content(data, make_package({.title = 0x58410002}), "A name that is far too long for the drive of the console", stamps, put, error), error);
    check(put.info.file_name.size() == 42 && put.info.file_name.ends_with("58") && put.info.file_name == put.path.substr(put.path.rfind('/') + 1),
          "a name of the system's kind: " + put.info.file_name);
    std::vector<installed_content> found;
    std::vector<std::string> skipped;
    check(list_content(data, found, skipped, error) && found.size() == 3 && skipped.empty(), "the three listed");
    for (const installed_content &c : found) check(c.info.title(), c.path + " listed as a title");
    fatx::entry e;
    std::vector<u8> back(arcade.size());
    check(data.stat("Content/0000000000000000/58410000/000D0000/1234ABCD", e) && e.size == arcade.size() && data.read_at(e, 0, back) && back == arcade,
          "its bytes as they were");
    for (const installed_content &c : found) check(remove_content(data, c.path, error), "taken off: " + error);
    check(list_content(data, found, skipped, error) && found.empty(), "none left");
    // Refused: a byte of the title's changed, and a package with no default.xex.
    std::vector<u8> broken = arcade;
    broken[broken.size() - 1] ^= 1;
    check(!install_content(data, broken, "x", stamps, put, error), "a damaged package refused");
    check(!install_content(data, make_package({.file = "other.xex"}), "x", stamps, put, error) && error.find("default.xex") != std::string::npos,
          "a title without its executable refused");
    check(data.check().clean(), "the volume sound");
}

void told_by_contents(const fs::path &dir) {
    const fs::path named = dir / "Dr. Test", plain = dir / "584100000000";
    check(write(named, make_package({.name = "Doctor", .licenses = {{ANYONE, 1}}})) && write(plain, make_package({.magic = "CON ", .type = CT_demo})), "two files");
    gc::title_package t;
    check(gc::read_title_package(named.string(), t) && t.name == "Doctor" && t.title_id == 0x58410000 && t.licenses.anyone_full && !t.console_signed, "a title told");
    check(gc::read_title_package(plain.string(), t) && t.content_type == CT_demo && t.console_signed, "a demo, signed by a console");
    check(launch_extension(named) == TITLE_EXTENSION && launch_extension(plain) == TITLE_EXTENSION, "both by the slot's extension");
    execution x;
    std::string error;
    check(gc::disc_title(named.string(), x, error) && x.title_id == 0x58410000 && x.media_id == 0x11223344, "its executable's title and media: " + error);
    // What is none: an update's package, a file of another size, one that only starts alike.
    std::vector<u8> bytes = make_package({.type = CT_title_update});
    write(dir / "update", bytes);
    bytes = make_package({});
    bytes.push_back(0);
    write(dir / "odd", bytes);
    std::vector<u8> text(0xC000, ' ');
    std::memcpy(text.data(), "LIVE", 4);
    write(dir / "notes.txt", text);
    for (const char *name : {"update", "odd", "notes.txt", "none"}) check(!gc::read_title_package((dir / name).string(), t), std::string(name) + " is no title");
    check(launch_extension(dir / "notes.txt") == ".txt", "another file keeps its extension");
}

// The frontend's part before a start: the package on the drive once, under the name it is started by.
void before_a_start(const fs::path &dir) {
    const fs::path image = dir / "drive.img", game = dir / "games" / "My Game";
    write(game, make_package({.licenses = {{ANYONE, 1}}}));
    { // the image's data partition alone: the opener below opens it
        std::vector<u8> bytes(32u << 20);
        fatx::memory_io disk(bytes);
        fatx::format_options options;
        options.kind = fatx::family::xbox360;
        std::string error;
        check(fatx::format(disk, 0, bytes.size(), options, error) && write(image, bytes), "a drive's image");
    }
    const auto open = [&](std::string &error) {
        auto drive = std::make_unique<gc::opened_drive>();
        auto raw = std::make_unique<gc::raw_file_io>();
        if (!raw->open(image.string(), true, error)) return std::unique_ptr<gc::opened_drive>{};
        drive->raw = raw.get(), drive->io = std::move(raw);
        if (!drive->data.open(*drive->io, 0, drive->io->size(), fatx::hdd_sector_bytes)) return std::unique_ptr<gc::opened_drive>{};
        return drive;
    };
    const auto listed = [&] {
        std::vector<installed_content> found;
        std::vector<std::string> skipped;
        std::string error;
        const auto drive = open(error);
        check(drive && list_content(drive->data, found, skipped, error), "the drive listed: " + error);
        return found;
    };
    std::vector<std::string> done;
    std::string error;
    check(gc::sync_for_disc(open, game.string(), "", done, error) && done.size() == 1, "put on the drive: " + error);
    std::vector<installed_content> found = listed();
    check(found.size() == 1 && found[0].info.file_name == "My Game", "there, under its file's name");
    check(gc::sync_for_disc(open, game.string(), (dir / "library").string(), done, error) && done.empty(), "nothing to do again");
    // Its file renamed: the copy on the drive follows.
    const fs::path renamed = dir / "games" / "Another name";
    fs::rename(game, renamed);
    check(gc::sync_for_disc(open, renamed.string(), "", done, error) && done.size() == 2, "the copy moved with its name");
    found = listed();
    check(found.size() == 1 && found[0].info.file_name == "Another name", "one copy, under the new name");
    // A damaged file is said, not passed over.
    std::vector<u8> broken = make_package({.title = 0x58410009});
    broken[0x20000] ^= 1;
    write(dir / "games" / "Broken", broken);
    check(!gc::sync_for_disc(open, (dir / "games" / "Broken").string(), "", done, error) && !error.empty(), "a damaged package refused");
    check(listed().size() == 1, "and not put on the drive");
    // Not the content library's: a game's folder there holds its updates and DLC.
    gc::library_item item;
    check(!gc::add_to_library((dir / "library").string(), make_package({}), "x", item, error) && error.find("games folder") != std::string::npos, "no title in the library");
}

void zip_up(const fs::path &to, const std::vector<std::pair<std::string, std::vector<u8>>> &files, mz_uint level) {
    mz_zip_archive zip{};
    bool ok = mz_zip_writer_init_heap(&zip, 0, 0);
    for (const auto &[name, bytes] : files) ok = ok && mz_zip_writer_add_mem(&zip, name.c_str(), bytes.data(), bytes.size(), level);
    void *made = nullptr;
    size_t size = 0;
    ok = ok && mz_zip_writer_finalize_heap_archive(&zip, &made, &size);
    if (ok) ok = write(to, std::vector<u8>(static_cast<u8 *>(made), static_cast<u8 *>(made) + size));
    mz_free(made);
    mz_zip_writer_end(&zip);
    check(ok, to.filename().string() + " made");
}

// A package in a zip, its folders and all, is the same title as the file: told, described and installed from where it lies.
void in_a_zip(const fs::path &dir) {
    fs::create_directories(dir);
    std::vector<u8> game = make_package({.name = "Zipped", .licenses = {{ANYONE, 1}}, .blocks = 6000}); // 24 MB: several of the reader's kept states
    const std::vector<u8> notes(0xC000, 'x'), update = make_package({.type = CT_title_update});
    const std::string inside = "My Game/58410000/000D0000/0123456789ABCDEF";
    const fs::path plain = dir / "0123456789ABCDEF", packed = dir / "packed.zip", stored = dir / "stored.ZIP", none = dir / "none.zip";
    write(plain, game);
    zip_up(packed, {{"notes.txt", notes}, {"My Game/update", update}, {inside, game}}, MZ_BEST_SPEED);
    zip_up(stored, {{inside, game}}, MZ_NO_COMPRESSION);
    zip_up(none, {{"notes.txt", notes}, {"update", update}}, MZ_BEST_SPEED);
    write(dir / "broken.zip", notes);
    gc::title_package t;
    for (const fs::path &zip : {packed, stored}) {
        const std::string name = zip.filename().string();
        check(gc::read_title_package(zip.string(), t) && t.name == "Zipped" && t.file_name == "0123456789ABCDEF" && t.bytes == game.size(), name + " told");
        check(launch_extension(zip) == TITLE_EXTENSION, name + " taken by the slot");
        execution x;
        std::string error;
        check(gc::disc_title(zip.string(), x, error) && x.media_id == 0x11223344, name + ", its executable: " + error);
        multi_file_set media;
        check(gc::add_title_package(media, zip.string()) && !media.files[0].reference_only && media.files[0].buf.size == PACKAGE_HEADER_BYTES &&
                  std::string(media.files[0].name) == "0123456789ABCDEF" && !std::memcmp(media.files[0].buf.ptr, game.data(), PACKAGE_HEADER_BYTES),
              name + ", the slot's media: the header");
        // Read anywhere, forwards and back.
        std::vector<zip_entry::listed> files;
        zip_entry::file f;
        check(zip_entry::list(zip.string(), files) && files.back().path == inside && f.open(zip.string(), files.back().index) && f.size() == game.size(), name + " opened");
        u64 seed = 1;
        bool same = true;
        for (int i = 0; i < 400 && same; ++i) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            const u64 at = (seed >> 20) % game.size(), n = std::min<u64>(game.size() - at, (seed >> 8) % (i % 8 ? 9000 : 200000));
            std::vector<u8> out(static_cast<size_t>(n));
            same = f.read(at, out) && !std::memcmp(out.data(), game.data() + at, out.size());
        }
        u8 one[2];
        check(same, name + ", read anywhere");
        check(f.read(game.size() - 1, {one, 1}) && one[0] == game.back() && !f.read(game.size() - 1, {one, 2}), name + ", to its end and not past it");
    }
    for (const fs::path &zip : {none, dir / "broken.zip"})
        check(!gc::read_title_package(zip.string(), t) && launch_extension(zip) == ".zip", zip.filename().string() + " is no title");
#if EMUSYNE_HAS_CORE(xbox360)
    const std::string image = (dir / "Xbox360.qcow2").string();
    std::string error;
    check(gc::create_drive(image, 39070080ull * 512, error), "a drive made: " + error);
    const auto install = [&](const fs::path &from) {
        installed_title out;
        const auto drive = gc::open_drive_for_titles(image, true, error);
        if (!drive) return install_result::failed;
        const install_result r = gc::install_title_package(*drive, image, from.string(), {}, out, error);
        std::vector<u8> is;
        check(drive->data.read(out.content.path, is) && is == game, from.filename().string() + " on the drive, its bytes as they were");
        std::string why;
        check(gc::close_drive(*drive, why), "the drive closed: " + why);
        return r;
    };
    check(install(packed) == install_result::installed, "installed from a zip: " + error);
    check(install(stored) == install_result::there_already && install(plain) == install_result::there_already, "the same game from elsewhere is there already");
#endif
}

// A player's drive: one made here, games put on it piece by piece, a copy called off or without room, one taken off; the volume
// sound after each, and the image's file no larger for what is not on it.
void a_players_drive(const fs::path &dir) {
#if EMUSYNE_HAS_CORE(xbox360)
    fs::create_directories(dir);
    const std::string image = (dir / "Xbox360.qcow2").string();
    constexpr u64 BYTES = 39070080ull * 512;
    std::string error;
    check(gc::create_drive(image, BYTES, error), "a 20 GB drive made: " + error);
    check(gc::drive_image_bytes(image) == BYTES, "its size told from its header");
    check(!gc::create_drive(image, BYTES, error) && fs::exists(image), "one that is there is not made over");
    const auto summary = [&] {
        gc::drive_summary s;
        std::string why;
        const auto drive = gc::open_drive_for_titles(image, false, why);
        check(drive && gc::summarize_drive(*drive, s, why), "the drive read: " + why);
        if (drive) check(drive->data.check().clean(), "the volume sound");
        return s;
    };
    const u64 empty = summary().free_bytes, empty_file = fs::file_size(image);
    const fs::path game = dir / "games" / "Large", demo = dir / "games" / "Demo";
    write(game, make_package({.name = "Large Game", .licenses = {{ANYONE, 1}}, .blocks = 6000})); // 23 MB, in pieces of 1 MB
    write(demo, make_package({.title = 0x4D530001, .type = CT_demo, .name = "A Demo", .blocks = 20}));
    struct heard {
        u64 checked{}, copied{}, calls{};
    };
    const auto install = [&](const fs::path &from, u64 stop_at, heard &h) {
        installed_title out;
        error.clear();
        const auto drive = gc::open_drive_for_titles(image, true, error);
        if (!drive) return install_result::failed;
        const install_result r = gc::install_title_package(*drive, image, from.string(), [&](install_step step, u64 done, u64 total) {
            check(done <= total && total == fs::file_size(from), "what is told of a copy");
            (step == install_step::copying ? h.copied : h.checked) = done;
            ++h.calls;
            return !(stop_at && step == install_step::copying && done >= stop_at);
        }, out, error);
        std::string why;
        check(r == install_result::installed || r == install_result::there_already ? gc::close_drive(*drive, why) : gc::close_and_shrink(*drive, why),
              "the drive closed: " + why);
        return r;
    };
    // Called off in the middle of the copy.
    heard h;
    check(install(game, 8u << 20, h) == install_result::called_off && h.copied >= (8u << 20) && h.copied < fs::file_size(game), "a copy called off");
    gc::drive_summary s = summary();
    check(s.titles.empty() && s.free_bytes == empty, "nothing of it on the drive");
    check(fs::file_size(image) < empty_file + (4u << 20), "nor in the image's file: " + std::to_string(fs::file_size(image)));
    // To its end, and once more.
    h = {};
    check(install(game, 0, h) == install_result::installed && h.copied == fs::file_size(game) && h.checked && h.calls > 20, "a game installed: " + error);
    check(install(demo, 0, h) == install_result::installed, "and a demo: " + error);
    h = {};
    check(install(game, 0, h) == install_result::there_already && !h.copied, "one that is there is kept");
    s = summary();
    check(s.titles.size() == 2 && s.titles[0].info.display_name == "A Demo" && s.titles[1].info.display_name == "Large Game" && s.bytes == BYTES, "both there, by name");
    check(s.free_bytes < empty - fs::file_size(game), "and their room taken");
    {
        const auto drive = gc::open_drive_for_titles(image, false, error);
        std::ifstream in(game, std::ios::binary);
        const std::vector<u8> was((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<u8> is;
        check(drive && drive->data.read(s.titles[1].path, is) && is == was, "its bytes as they were");
    }
    // Damaged: said, and nothing left of it.
    std::vector<u8> broken = make_package({.title = 0x58410009, .blocks = 6000});
    broken[broken.size() / 2] ^= 1;
    write(dir / "games" / "Broken", broken);
    const u64 before = s.free_bytes;
    check(install(dir / "games" / "Broken", 0, h) == install_result::failed && !error.empty() && summary().free_bytes == before, "a damaged one refused");
    // Taken off again: the room is there, in the drive and on this computer.
    // (A hole in the middle of the image's file: its length is as it was, what it takes on the disk is not.)
    const auto on_disk = [&]() -> u64 {
#if defined(__linux__)
        struct stat st{};
        return stat(image.c_str(), &st) ? 0 : static_cast<u64>(st.st_blocks) * 512;
#else
        return 0;
#endif
    };
    const u64 full_file = on_disk();
    for (const installed_content &c : s.titles) {
        const auto drive = gc::open_drive_for_titles(image, true, error);
        check(drive && remove_content(drive->data, c.path, error) && gc::close_and_shrink(*drive, error), "taken off: " + error);
    }
    s = summary();
    check(s.titles.empty() && s.free_bytes + (1u << 20) > empty, "none left, and their room free");
    check(!full_file || on_disk() + (20u << 20) < full_file, "the image's file takes less again: " + std::to_string(on_disk()) + " of " + std::to_string(full_file));
    // One made and never started from, as the question at a first start leaves it, and a file that is no drive.
    const std::string blank = (dir / "blank.qcow2").string(), other = (dir / "other.qcow2").string();
    check(qcow2_host::create_disk(blank, BYTES, {}, error) && gc::open_drive_for_titles(blank, false, error), "a blank one made ready: " + error);
    const std::vector<u8> text(4096, 'x');
    const disk_piece piece{0x2000, text};
    check(qcow2_host::create_disk(other, BYTES, {&piece, 1}, error) && !gc::open_drive_for_titles(other, false, error) && !error.empty(), "another disk refused");
    // No room: a volume smaller than the game, and nothing written to it.
    std::vector<u8> bytes(16u << 20);
    fatx::memory_io small(bytes);
    fatx::format_options options;
    options.kind = fatx::family::xbox360;
    fatx::volume data;
    check(fatx::format(small, 0, bytes.size(), options, error) && data.open(small, 0, bytes.size(), fatx::hdd_sector_bytes), "a small volume");
    const std::vector<u8> was = bytes, large = make_package({.blocks = 6000});
    installed_title out;
    bool told = false;
    check(install_title(data, [&large](u64 at, std::span<u8> to) {
              if (at > large.size() || to.size() > large.size() - at) return false;
              std::memcpy(to.data(), large.data() + at, to.size());
              return true;
          }, large.size(), "x", {1, 1, 1}, [&](install_step, u64, u64) { return told = true; }, out, error) == install_result::failed &&
              error.find("free") != std::string::npos && !told && bytes == was,
          "no room, said before anything is read: " + error);
#else
    (void)dir;
#endif
}

void in_the_games_list(const fs::path &dir) {
    const fs::path games = dir / "list";
    write(games / "4B4B4B4B4B4B", make_package({.name = "Zebra Arcade", .licenses = {{ANYONE, 1}}}));
    write(games / "sub" / "Mr. Dot", make_package({.type = CT_demo, .name = "Apple Demo", .licenses = {{ANYONE, 0}}}));
    write(games / "xbla" / "Night Game" / "58410000" / "000D0000" / "0123", make_package({.name = "Night Game", .licenses = {{ANYONE, 1}}}));
    zip_up(games / "Packed.zip", {{"Packed/58410001/000D0000/4567", make_package({.title = 0x58410001, .name = "Packed Game"})}}, MZ_BEST_SPEED);
    zip_up(games / "other.zip", {{"readme", {'h', 'i'}}}, MZ_BEST_SPEED);
    write(games / "update", make_package({.type = CT_title_update}));
    write(games / "readme", {'h', 'i'});
    write(games / "Middle.iso", std::vector<u8>(4096));
    // A game's files in a folder: one game, whatever else is in it.
    write(games / "Loose Files" / "Default.XEX", std::vector<u8>(4096));
    write(games / "Loose Files" / "extra.iso", std::vector<u8>(4096));
    write(games / "Loose Files" / "data" / "inside", make_package({.name = "Inside It", .licenses = {{ANYONE, 1}}}));
    write(games / "Loose Files" / "data" / "more" / "default.xex", std::vector<u8>(4096));
    // A set of discs, each in a folder: by the path, as other sets have a "Disk 1" too.
    write(games / "Set of Two" / "Disk 1" / "default.xex", std::vector<u8>(4096));
    write(games / "Set of Two" / "Disk 2" / "default.xex", std::vector<u8>(4096));
    library_request request;
    request.family_id = "xbox360";
    request.folders = {games.string()};
    request.chosen = get_hardware_catalog().find_core_mode(jsm::systems::XBOX360);
    check(request.chosen, "the 360's model");
    if (!request.chosen) return;
    request.modes = {request.chosen};
    std::vector<library_result> results;
    for (int pass = 0; pass < 2; ++pass) { // walked, then from the lists' file
        library_scanner scanner((dir / "lists.txt").string());
        scanner.request(request);
        results.clear();
        for (int i = 0; i < 2000 && results.empty(); ++i) {
            scanner.take(results);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(results.size() >= 1, "a list came");
        if (results.empty()) return;
        const std::vector<library_entry> &list = results.front().games;
        check(list.size() == 8, "four titles, a disc and three games' folders: " + std::to_string(list.size()));
        if (list.size() != 8) return;
        check(list[0].label == "Apple Demo" && list[1].label == "Loose Files" && list[2].label == "Middle" && list[3].label == "Night Game" &&
                  list[4].label == "Packed Game" && list[7].label == "Zebra Arcade", "by the names in the packages, in order");
        check(list[1].path == (games / "Loose Files" / "Default.XEX").string() && list[1].system == jsm::systems::XBOX360, "a folder's program: " + list[1].path);
        check(list[3].detail.ends_with((fs::path("xbla") / "Night Game").string()), "its own folder, not the console's: " + list[3].detail);
        check(list[4].path == (games / "Packed.zip").string() && list[4].system == jsm::systems::XBOX360, "one in a zip: " + list[4].path);
        check(list[0].detail.find("Demo, trial") != std::string::npos && list[0].detail.find("sub") != std::string::npos, list[0].detail);
        check(list[5].label == (fs::path("Set of Two") / "Disk 1").string() && list[6].label == (fs::path("Set of Two") / "Disk 2").string(),
              "a set's discs by their path: " + list[5].label + ", " + list[6].label);
        check(list[5].detail.find("Set of Two") == std::string::npos, "said once: " + list[5].detail);
        check(list[7].detail.find("Arcade, full game") != std::string::npos && list[7].system == jsm::systems::XBOX360 && !list[7].machine, list[7].detail);
    }
}
} // namespace

int main(int argc, char **argv) {
    const fs::path dir = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "xbox360-content-tests";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    headers_and_licenses();
    on_a_drive();
    told_by_contents(dir / "told");
    before_a_start(dir / "start");
    in_a_zip(dir / "zip");
    a_players_drive(dir / "player");
    in_the_games_list(dir);
    fs::remove_all(dir, ec);
    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("xbox360 content: all passed\n");
    return 0;
}
