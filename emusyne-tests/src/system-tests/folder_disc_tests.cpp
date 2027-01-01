// A game's folder as a disc (emusyne-frontend/src/folder_disc.cpp): every file found by name as the console's file system finds it, a
// search down each directory's tree, and its bytes those of the file, at any place and across files.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "folder_disc.h"
#include "helpers/disc_layout.h"
#include "helpers/simplebuf.h"

namespace fs = std::filesystem;

namespace {
int failures = 0;

void check(bool ok, const std::string &what) {
    if (ok) return;
    ++failures;
    std::printf("FAILED: %s\n", what.c_str());
}

u32 le32(const u8 *p) { return u32{p[0]} | u32{p[1]} << 8 | u32{p[2]} << 16 | u32{p[3]} << 24; }
u32 le16(const u8 *p) { return u32{p[0]} | u32{p[1]} << 8; }

int compare(std::string a, std::string b) {
    for (char &c : a) c = static_cast<char>(std::toupper(c));
    for (char &c : b) c = static_cast<char>(std::toupper(c));
    return a.compare(b);
}

struct found {
    u32 sector{}, bytes{};
    bool directory{}, there{};
};

// One name looked for in a directory's table.
found look(const disc_image &disc, u32 sector, u32 bytes, const std::string &name) {
    std::vector<u8> t(bytes);
    if (!bytes || !disc.read(u64{sector} * 2048, t.data(), bytes)) return {};
    for (u32 at = 0, steps = 0; steps < 64; ++steps) {
        if (at + 14 > bytes || at % 2048 + 14 + t[at + 13] > 2048) return {};
        const u8 *e = &t[at];
        const int way = compare(name, std::string(reinterpret_cast<const char *>(e + 14), e[13]));
        if (!way) return {le32(e + 4), le32(e + 8), (e[12] & 0x10) != 0, true};
        const u32 next = le16(way < 0 ? e : e + 2);
        if (!next || next == 0xffff) return {};
        at = next * 4;
    }
    return {};
}

found look_path(const disc_image &disc, const std::string &path) {
    std::vector<u8> d(2048);
    if (!disc.read(32 * 2048, d.data(), d.size()) || std::memcmp(d.data(), "MICROSOFT*XBOX*MEDIA", 20) || std::memcmp(&d[0x7ec], "MICROSOFT*XBOX*MEDIA", 20)) return {};
    found at{le32(&d[0x14]), le32(&d[0x18]), true, true};
    for (size_t from = 0; from <= path.size();) {
        const size_t to = std::min(path.find('/', from), path.size());
        at = look(disc, at.sector, at.bytes, path.substr(from, to - from));
        if (!at.there) return {};
        from = to + 1;
    }
    return at;
}

std::vector<u8> bytes_of(u32 seed, size_t n) {
    std::vector<u8> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = static_cast<u8>((seed = seed * 1103515245 + 12345) >> 16);
    return v;
}

void write(const fs::path &path, const std::vector<u8> &bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}
} // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() / "emusyne-folder-disc-test";
    fs::remove_all(dir);
    std::map<std::string, std::vector<u8>> files{{"default.xex", bytes_of(1, 70000)}, {"nxeart", bytes_of(2, 2048)}, {"Empty.txt", {}},
                                                 {"Media/a_b.bin", bytes_of(3, 1)}, {"Media/aZ.bin", bytes_of(4, 2049)},
                                                 {"media2/Deep/er/last.dat", bytes_of(5, 300000)}};
    // More names than one sector of a table holds, and more files than are kept open.
    for (u32 n = 0; n < 700; ++n) files["Media/many/A file with a rather long name, number " + std::to_string(n * 7919 % 700) + ".dat"] = bytes_of(100 + n, 10 + n);
    for (const auto &[name, bytes] : files) write(dir / name, bytes);
    write(dir / ".DS_Store", bytes_of(9, 100));
    fs::create_directories(dir / "nothing in it");

    std::string error;
    auto disc = open_folder_disc(dir, error);
    check(disc != nullptr, "the folder opens: " + error);
    if (disc) {
        check(disc->size() % 2048 == 0 && !std::strcmp(disc->kind(), "folder"), "whole sectors");
        for (const auto &[name, bytes] : files) {
            const found f = look_path(*disc, name);
            check(f.there && !f.directory && f.bytes == bytes.size(), name + " found");
            std::vector<u8> got(f.bytes);
            check(f.there && (got.empty() || disc->read(u64{f.sector} * 2048, got.data(), got.size())) && got == bytes, name + " read");
        }
        check(look_path(*disc, "DEFAULT.XEX").there && look_path(*disc, "MEDIA/A_B.BIN").there, "capitals make no difference");
        check(look_path(*disc, "nothing in it").there && !look_path(*disc, "nothing in it").bytes, "an empty folder");
        check(!look_path(*disc, ".DS_Store").there && !look_path(*disc, "Media/none").there, "what is not there");
        // The whole disc at once and in odd pieces: the same bytes, zeros after each file's end.
        std::vector<u8> whole(static_cast<size_t>(disc->size())), pieces(whole.size());
        check(disc->read(0, whole.data(), whole.size()), "the whole disc");
        bool all = true;
        for (size_t at = 0, n = 1; at < pieces.size(); at += n, n = n * 5 % 7919 + 1) all &= disc->read(at, &pieces[at], n = std::min(n, pieces.size() - at));
        check(all && whole == pieces, "read in pieces");
        // And as the machine has it, one piece of memory.
        simplebuf8 mapped;
        const bool is_mapped = disc->layout() && mapped.map_layout(*disc->layout(), error);
        check(is_mapped, "mapped: " + error);
        if (!is_mapped) return 1;
        // Its files come as they are needed: by two threads at once here, in pieces that cross from one file into the next.
        const auto read_through = [&](size_t from, size_t step) {
            bool same = true;
            for (size_t at = from; at < whole.size(); at += step) {
                const size_t n = std::min<size_t>(50000, whole.size() - at);
                same &= mapped.need(at, n) && !std::memcmp(mapped.ptr + at, whole.data() + at, n);
            }
            return same;
        };
        bool other = false;
        std::thread second([&] { other = read_through(0, 40000); });
        const bool first = read_through(0, 30000);
        second.join();
        check(first && other, "read by two threads, its files opened meanwhile");
        check(mapped.need(0, mapped.sz) && mapped.need(mapped.sz, 0) && !mapped.need(mapped.sz - 1, 2), "all of it, nothing, and past its end");
        check(mapped.sz == whole.size() && !std::memcmp(mapped.ptr, whole.data(), whole.size()), "the mapped disc is the one that is read");
        mapped.forget(0, mapped.sz);
        check(!std::memcmp(mapped.ptr, whole.data(), whole.size()), "still, once its pages were let go");
        simplebuf8 taken;
        taken.steal(mapped);
        check(!mapped.ptr && taken.sz == whole.size() && !std::memcmp(taken.ptr, whole.data(), whole.size()), "and in other hands");
        taken.release();
        const found x = look_path(*disc, "default.xex");
        check(!whole[size_t{x.sector} * 2048 + x.bytes] && !disc->read(disc->size() - 1, whole.data(), 2), "nothing past an end");
    }
    disc.reset(); // (Windows deletes no folder whose files are open.)
#ifdef _WIN32
    // A file that is gone when it is first needed: its own bytes cannot be read, those of the others can. (Renamed while the disc is
    // mapped, which Windows refuses for a file that is open: none is before it is needed.)
    if (const auto fresh = open_folder_disc(dir, error)) {
        simplebuf8 rest;
        const found gone = look_path(*fresh, "media2/Deep/er/last.dat"), there = look_path(*fresh, "default.xex");
        const u64 at = u64{gone.sector} * 2048, good = u64{there.sector} * 2048;
        const auto is = [&](u64 from, const std::vector<u8> &bytes) { return rest.need(from, bytes.size()) && !std::memcmp(rest.ptr + from, bytes.data(), bytes.size()); };
        check(rest.map_layout(*fresh->layout(), error) && is(good, files["default.xex"]), "one file of it");
        fs::rename(dir / "media2/Deep/er/last.dat", dir / "media2/Deep/er/away.dat");
        check(!rest.need(at + 5, 1) && !rest.need(0, rest.sz) && is(good, files["default.xex"]), "a file that is gone");
        fs::rename(dir / "media2/Deep/er/away.dat", dir / "media2/Deep/er/last.dat");
        check(is(at, files["media2/Deep/er/last.dat"]), "and is there again");
        check(rest.next_file(at) >= at + gone.bytes && rest.next_file(at) < rest.sz && rest.next_file(rest.sz - 1) == rest.sz, "where the next file begins");
    }
#endif
    check(game_files_folder(dir) == dir && game_files_folder(dir / "default.xex") == dir, "the folder, or the program in it");
    check(game_files_folder(dir / "nxeart").empty() && game_files_folder(dir / "Media").empty(), "another file, a folder without a program");
    // Its name among the others: two games' second discs are two names.
    const fs::path games = dir.parent_path() / "games";
    const std::vector<std::string> one{games.string()};
    check(folder_game_name(games / "MGS5" / "Disk 1", one) == "MGS5/Disk 1" && folder_game_name(games / "MGS5" / "Disk 2", one) == "MGS5/Disk 2", "a disc of a set");
    check(folder_game_name(games / "Blue Dragon" / "Disk 1" / "", {games.string() + "/"}) == "Blue Dragon/Disk 1", "with separators at the ends");
    check(folder_game_name(games / "Halo 3", one) == "Halo 3" && folder_game_name(games / "Halo 3", {}) == "Halo 3", "a game by itself, and with no games folder");
    check(folder_game_name(games / "MGS5" / "Disk 1", {(games / "MGS5").string(), games.string()}) == "MGS5/Disk 1", "the outermost games folder's");
    check(folder_game_name(games / "Halo 3", {(games / "Halo 3").string(), (dir / "elsewhere").string()}) == "Halo 3", "one that is a games folder itself");
    check(folder_game_name(games / "MGS5 b" / "Disk 1", {(games / "MGS5").string()}) == "Disk 1", "a folder whose name only begins so");
#ifdef _WIN32
    check(folder_game_name("D:\\Games\\MGS5\\Disk 1", {"d:/games"}) == "MGS5/Disk 1" && folder_game_name("d:/games/MGS5/Disk 1", {"D:\\GAMES\\"}) == "MGS5/Disk 1" &&
              folder_game_name("d:/MGS5/Disk 1", {"D:\\"}) == "MGS5/Disk 1" && folder_game_name("E:/games/MGS5/Disk 1", {"d:/games"}) == "Disk 1",
          "a drive's letter and a folder in capitals or not, either separator");
#endif
    write(dir / "Caf\xc3\xa9.txt", {1});
    check(!open_folder_disc(dir, error) && !error.empty(), "a name no disc can hold is refused");
    fs::remove_all(dir);
    std::printf(failures ? "folder disc: %d failed\n" : "folder disc: all passed\n", failures);
    return failures ? 1 : 0;
}
