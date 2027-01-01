// "Protect my saves" (xbox360_save_backups): a 360 drive's saves copied before a run, and put back.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "helpers/fatx/xbox360_content.h"
#include "xbox360_save_backups.h"

namespace fs = std::filesystem;
namespace sb = xbox360_save_backups;

namespace {
int failures = 0;
void check(bool ok, const std::string &what) {
    if (ok) return;
    ++failures;
    std::printf("FAIL: %s\n", what.c_str());
}

const std::string A = "Content/E000000000000001/", B = "Content/E000000000000002/", GAME = "425307E3/00000001/";

// A save's package as far as its name goes: its header, then `fill`.
std::vector<u8> save(const char *game, u8 fill, size_t size = 0xC000) {
    std::vector<u8> x(size, fill);
    std::fill_n(x.begin(), 0x2000, u8{0});
    const auto put32 = [&](size_t at, u32 v) { for (u32 i = 0; i < 4; ++i) x[at + i] = static_cast<u8>(v >> (24 - 8 * i)); };
    std::copy_n("CON ", 4, x.begin());
    put32(0x340, 0x971A), put32(0x344, sb::CT_saved_game), put32(0x360, 0x425307E3);
    for (size_t i = 0; game[i]; ++i) x[0x1691 + 2 * i + 1] = static_cast<u8>(game[i]);
    return x;
}

// A console's own package, two tables a level: `blocks` data blocks, each other table's second copy in use; one block not in use.
std::vector<u8> whole_save(const char *game, u32 blocks, u8 fill) {
    constexpr u32 B = 0x1000, GROUP = 0xAA, LEVEL1 = 0x70E4, BASE = 0xA000;
    const auto place = [](u32 n) { return n + 2 * (n / GROUP + 1 + (n >= GROUP ? n / LEVEL1 + 1 : 0)); };
    std::vector<u8> x = save(game, 0, BASE + (place(blocks - 1) + 1) * B);
    const auto put32 = [&](size_t at, u32 v) { for (u32 i = 0; i < 4; ++i) x[at + i] = static_cast<u8>(v >> (24 - 8 * i)); };
    const auto hash = [&](u32 at, size_t to) { const sha1::digest d = sha1::hash({x.data() + BASE + at * B, B}); std::copy(d.begin(), d.end(), x.begin() + static_cast<std::ptrdiff_t>(to)); };
    const u32 groups = (blocks + GROUP - 1) / GROUP;
    u32 top = place(0) - 2;
    if (groups > 1) top = place(GROUP) - 4 + 1; // (its second copy)
    for (u32 n = 0; n < blocks; ++n) {
        const u32 at = place(n), g = n / GROUP, table = place(g * GROUP) - 2 + (groups > 1 && g % 2 ? 1 : 0), entry = BASE + table * B + 0x18 * (n % GROUP);
        for (u32 i = 0; i < B; ++i) x[BASE + at * B + i] = static_cast<u8>(fill + n + i / 7);
        hash(at, entry);
        x[entry + 0x14] = 0x80;
        if (n == 3) x[entry + 0x14] = 0, x[entry] ^= 1; // (freed: what its hash is says nothing)
        if (n == 5) std::fill_n(x.begin() + entry, 20, u8{0}); // (set aside, never written)
    }
    for (u32 g = 0; groups > 1 && g < groups; ++g) {
        hash(place(g * GROUP) - 2 + (g % 2 ? 1 : 0), BASE + top * B + 0x18 * g);
        if (g % 2) x[BASE + top * B + 0x18 * g + 0x14] = 0x40;
        if (g == 1 && groups > 3) { // (all its blocks freed since: its table is not the one the entry means any more)
            x[BASE + top * B + 0x18 * g + 0x14] = 0xC0, x[BASE + top * B + 0x18 * g + 0x15] = 0x55;
            x[BASE + top * B + 0x18 * g] ^= 1;
        }
    }
    x[0x379] = 0x24, x[0x37B] = groups > 1 ? 2 : 0;
    hash(top, 0x379 + 8);
    put32(0x379 + 0x1C, blocks);
    const sha1::digest id = sha1::hash({x.data() + 0x344, BASE - 0x344});
    std::copy(id.begin(), id.end(), x.begin() + 0x32C);
    return x;
}
bool whole(const std::vector<u8> &x, std::string &error) {
    return xbox360_content::check_package([&](u64 at, std::span<u8> out) {
        if (at + out.size() > x.size()) return false;
        std::copy_n(x.begin() + static_cast<std::ptrdiff_t>(at), out.size(), out.begin());
        return true;
    }, x.size(), error);
}
} // namespace

int main(int argc, char **argv) {
    const fs::path dir = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "xbox360-save-backups-tests";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const std::string root = (dir / "Save backups").string();
    std::vector<u8> bytes(64u << 20);
    fatx::memory_io disk(bytes);
    fatx::format_options options;
    options.kind = fatx::family::xbox360;
    fatx::volume data;
    std::string error;
    check(fatx::format(disk, 0, bytes.size(), options, error) && data.open(disk, 0, bytes.size(), fatx::hdd_sector_bytes), "a drive: " + error);
    std::vector<std::string> done;
    std::time_t now = 1798761600;
    const auto put = [&](const std::string &path, const std::vector<u8> &what, u32 written) {
        check(data.make_directories(path.substr(0, path.rfind('/')), {1, 1, 1}) && data.write_file(path, what, {1, written, written}), path + ": " + data.error());
    };
    const auto back_up = [&] { now += 60; return sb::back_up(data, root, now, done, error); };
    check(back_up() && done.empty() && sb::list(root).empty(), "a new drive has nothing to copy: " + error);

    const std::vector<u8> first = save("Dishonored", 1), second = save("Dishonored", 2), other = save("Dishonored", 3), profile(0x1000, 9);
    put(A + GAME + "AutoSave0", first, 100);
    put(A + GAME + "OPTIONS", other, 90);
    put(B + GAME + "AutoSave0", other, 95);
    put(A + "FFFE07D1/00010000/E000000000000001", profile, 100);
    put("Content/0000000000000000/58410000/000D0000/game", profile, 1);
    check(back_up() && done.size() == 3, "two profiles' saves and a profile: " + std::to_string(done.size()) + " " + error);
    check(back_up() && done.empty(), "nothing changed, nothing copied");
    std::vector<sb::backup> all = sb::list(root, 0x425307E3);
    check(all.size() == 2 && all[0].game == "Dishonored" && sb::list(root).size() == 3, "listed by the game, named by it");
    check(fs::exists(dir / "Save backups" / "Dishonored [425307E3]"), "in a folder of its name");

    // Written again with what it held: no new backup. Then changed, and one added.
    put(A + GAME + "AutoSave0", first, 104);
    check(back_up() && done.empty(), "the same bytes written again");
    put(A + GAME + "AutoSave0", second, 200);
    put(A + GAME + "AutoSave1", second, 201);
    check(back_up() && done.size() == 1, "a changed set copied, the others not");
    const auto of_a = [&] {
        std::vector<sb::backup> mine;
        for (sb::backup &b : sb::list(root, 0x425307E3)) if (b.profile == 0xE000000000000001) mine.push_back(std::move(b));
        return mine;
    };
    std::vector<sb::backup> mine = of_a();
    check(mine.size() == 2 && mine[0].files.size() == 3 && mine[1].files.size() == 2 && mine[0].when > mine[1].when, "the newest first");
    if (mine.size() != 2) return 1;
    check(sb::on_drive_written(data, mine[1]) == 201 && mine[1].last_written() == 100, "the drive's are newer, and it can be told");

    // The older put back: as it was then, the newer kept as a backup.
    put(A + GAME + "AutoSave0", other, 300); // (since the last backup)
    now += 60;
    check(sb::restore(data, mine[1], root, now, error), "put back: " + error);
    std::vector<u8> is;
    check(data.read(A + GAME + "AutoSave0", is) && is == first, "the older save is on the drive");
    fatx::entry e;
    check(!data.stat(A + GAME + "AutoSave1", e) && data.stat(A + GAME + "OPTIONS", e), "a later save gone, one of that time there");
    check(data.stat(A + GAME + "AutoSave0", e) && e.stamps.written == 100, "with its own time");
    check(data.read(B + GAME + "AutoSave0", is) && is == other, "another profile's left alone");
    check(data.check().clean(), "the volume sound");
    mine = of_a();
    check(mine.size() == 3 && mine[0].last_written() == 300, "what was there before is the newest backup");
    now += 60;
    check(sb::restore(data, mine[0], root, now, error) && data.read(A + GAME + "AutoSave0", is) && is == other && data.stat(A + GAME + "AutoSave1", e), "and comes back: " + error);

    // A damaged backup changes nothing; one cut off is not one.
    fs::path spoiled;
    for (const fs::directory_entry &f : fs::directory_iterator(mine[2].folder)) if (f.path().filename().string().starts_with("01")) spoiled = f.path();
    { std::fstream f(spoiled, std::ios::in | std::ios::out | std::ios::binary); f.seekp(0x3000); f.put(77); }
    check(!sb::restore(data, mine[2], root, now, error) && error.find("damaged") != std::string::npos && data.read(A + GAME + "AutoSave0", is) && is == other, "a damaged backup refused, the drive as it was");
    fs::create_directories(dir / "Save backups" / "Dishonored [425307E3]" / "2030-01-01 00.00.00");
    fs::create_directories(dir / "Save backups" / "Dishonored [425307E3]" / "2030-01-01 00.00.01.partial");
    check(of_a().size() == 3 || of_a().size() == 4, "folders that are no whole backup are passed over");
    check(of_a()[0].when < "2030", "and not the newest");

    // The newest ten of a set stay.
    for (u32 i = 0; i < 14; ++i) put(A + GAME + "AutoSave0", save("Dishonored", static_cast<u8>(20 + i)), 400 + i), check(back_up() && done.size() == 1, "one more: " + error);
    mine = of_a();
    check(mine.size() == sb::KEPT && mine[0].last_written() == 413 && sb::list(root).size() == sb::KEPT + 2, "ten of this set, the others' kept: " + std::to_string(mine.size()));

    // While a game plays: only a save that is whole is copied, and these push out none of those made before a run.
    for (const u32 blocks : {1u, 40u, 170u, 171u, 600u}) {
        std::vector<u8> x = whole_save("Dishonored", blocks, 5);
        check(whole(x, error), std::to_string(blocks) + " blocks whole: " + error);
        x[x.size() - 9] ^= 1;
        check(!whole(x, error), std::to_string(blocks) + " blocks with a byte changed are not");
        x[x.size() - 9] ^= 1, x.resize(x.size() - 0x1000);
        check(!whole(x, error), std::to_string(blocks) + " blocks cut off are not");
    }
    const auto playing = [&](u32 &unsettled) { now += 60; return sb::back_up(data, root, now, done, error, sb::moment::while_playing, &unsettled); };
    u32 unsettled = 0;
    check(data.remove(A + GAME + "OPTIONS") && data.remove(A + GAME + "AutoSave1"), "one save alone");
    put(A + GAME + "AutoSave0", save("Dishonored", 77), 500);
    check(playing(unsettled) && done.empty() && unsettled == 1, "one in the middle of being written is left: " + error);
    for (u32 i = 0; i < 15; ++i) {
        put(A + GAME + "AutoSave0", whole_save("Dishonored", 200 + i, static_cast<u8>(i)), 600 + i);
        check(playing(unsettled) && done.size() == 1 && !unsettled, "save " + std::to_string(i + 1) + " of a session copied: " + error);
    }
    mine = of_a();
    const auto count = [&](sb::moment m) { return static_cast<size_t>(std::count_if(mine.begin(), mine.end(), [&](const sb::backup &b) { return b.made == m; })); };
    check(count(sb::moment::while_playing) == sb::KEPT && count(sb::moment::before_a_run) == sb::KEPT, "ten of each kept");
    check(mine[0].whole && mine[0].last_written() == 614 && sb::on_drive_whole(data, mine[0], error), "the newest is the fifteenth, whole");
    // Cut off in its sixteenth: the fifteenth comes back.
    std::vector<u8> cut = whole_save("Dishonored", 220, 99);
    std::fill(cut.begin() + 0x40000, cut.end(), u8{0});
    put(A + GAME + "AutoSave0", cut, 700);
    check(!sb::on_drive_whole(data, mine[0], error) && playing(unsettled) && unsettled == 1, "the sixteenth is not whole");
    check(sb::restore(data, mine[0], root, now, error) && data.read(A + GAME + "AutoSave0", is) && is == whole_save("Dishonored", 214, 14), "back to the fifteenth: " + error);
    check(of_a()[0].last_written() == 700 && !of_a()[0].whole, "the spoiled one kept too, and known for it");

    // Damaged ones, run after run, do not push out the newest whole one.
    now += 60;
    check(back_up() && of_a()[0].whole, "the whole save backed up before a run: " + error);
    const std::string good = of_a()[0].folder;
    for (u32 i = 0; i < 12; ++i) {
        cut[0x50000] = static_cast<u8>(i + 1);
        put(A + GAME + "AutoSave0", cut, 800 + i);
        check(back_up() && !of_a()[0].whole, "a damaged one: " + error);
    }
    mine = of_a();
    check(count(sb::moment::before_a_run) == sb::KEPT + 1 && fs::exists(good), "the whole one is still there: " + std::to_string(count(sb::moment::before_a_run)));

    // Where no backup can be written it is said, and the drive is untouched.
    { std::ofstream(dir / "file") << "x"; }
    check(!sb::back_up(data, (dir / "file" / "x").string(), now, done, error) && !error.empty(), "no folder for them: said");
    fs::remove_all(dir, ec);
    if (!failures) std::printf("xbox360 save backups: all passed\n");
    return failures != 0;
}
