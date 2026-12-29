#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "helpers/fatx/fatx.h"
#include "helpers/fatx/xbox_save_signing.h"
#include "helpers/fatx/xbox_saves.h"
#include "helpers/machine_nvram.h"
#include "qcow2_host.h"
#include "system/xbox/xbox_eeprom.h"
#include "system/xbox/xbox_new_machine.h"
#include "xbox_save_files.h"

namespace {

u64 checks = 0, failures = 0;

bool check(bool good, const std::string &label) {
    ++checks;
    if (!good) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", label.c_str());
    }
    return good;
}

namespace fs = std::filesystem;

std::string text_of(const fs::path &path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char *>(text.data()), text.size());
}

bool write_bytes(const fs::path &path, std::span<const u8> bytes) {
    std::error_code ignored;
    fs::create_directories(path.parent_path(), ignored);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    return out && out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

bool write_text(const fs::path &path, const std::string &text) {
    return write_bytes(path, {reinterpret_cast<const u8 *>(text.data()), text.size()});
}

xbox_saves::key16 key_of(u8 seed) {
    xbox_saves::key16 key{};
    for (u32 n = 0; n < key.size(); ++n) key[n] = static_cast<u8>(seed * 17 + n * 31 + 1);
    return key;
}

// The EEPROM's serial number is twelve characters at 34h; its HDD key is sealed in the protected section.
std::array<u8, 256> eeprom_with(const xbox_saves::key16 &hdd_key, char serial_digit) {
    std::array<u8, 256> eeprom = XBOX::default_eeprom();
    for (u32 n = 0; n < 12; ++n) eeprom[0x34 + n] = static_cast<u8>(serial_digit);
    check(XBOX::set_eeprom_hdd_key(eeprom, hdd_key), "an EEPROM sealed with an HDD key");
    return eeprom;
}

// Protected sections (00h-2Fh) sealed outside Emusyne from the published HMAC states: confounder 0, region 1, and
// HDD key key_of(6) under revision 1.1 to 1.5's key, key_of(7) and key_of(8) under 1.6's.
constexpr std::array<u8, 0x30> sealed_1_1_to_1_5_key_6{
    0xb9, 0x6b, 0xb9, 0xef, 0x13, 0x24, 0x25, 0x91, 0x29, 0x4c, 0x9f, 0x51, 0x73, 0x78, 0x34, 0x78,
    0xdf, 0xc8, 0x2e, 0x68, 0x27, 0x0f, 0x24, 0x91, 0x29, 0x53, 0x5b, 0xbb, 0x9e, 0x60, 0xd7, 0x61,
    0xa1, 0x81, 0x92, 0x9e, 0x12, 0xea, 0x1f, 0xf4, 0xda, 0xe7, 0xe0, 0xe8, 0x7d, 0x0f, 0x32, 0x42};
constexpr std::array<u8, 0x30> sealed_1_6_key_7{
    0x28, 0xbd, 0x46, 0x63, 0xcb, 0x50, 0x3c, 0xea, 0xd8, 0xc1, 0x0d, 0xf4, 0x34, 0x77, 0xfe, 0x37,
    0x78, 0xa6, 0xdd, 0x69, 0x40, 0x10, 0x22, 0x1f, 0x01, 0x4f, 0xee, 0x74, 0xfd, 0x06, 0xa4, 0x24,
    0xc5, 0x8c, 0xa8, 0xec, 0xa8, 0xca, 0xa4, 0xa6, 0x34, 0xe0, 0x3c, 0x13, 0x17, 0x07, 0x52, 0x96};
constexpr std::array<u8, 0x30> sealed_1_6_key_8{
    0x3c, 0xa6, 0xf9, 0x4c, 0xff, 0xd3, 0x7b, 0x7f, 0x2c, 0x24, 0xc1, 0x4d, 0x74, 0xc3, 0x51, 0x79,
    0x00, 0x57, 0xed, 0xaf, 0xeb, 0x78, 0xb3, 0x2d, 0x7a, 0x2b, 0xe4, 0x01, 0x45, 0xd1, 0xb3, 0xa4,
    0x8e, 0xe8, 0x52, 0x5d, 0xba, 0x0f, 0x6c, 0x2e, 0x08, 0x92, 0x2d, 0x0f, 0xe3, 0x2e, 0xe5, 0xd9};

std::array<u8, 256> later_eeprom(const std::array<u8, 0x30> &sealed, char serial_digit) {
    std::array<u8, 256> eeprom = XBOX::default_eeprom();
    std::copy(sealed.begin(), sealed.end(), eeprom.begin());
    for (u32 n = 0; n < 12; ++n) eeprom[0x34 + n] = static_cast<u8>(serial_digit);
    return eeprom;
}

bool write_nvram(const fs::path &path, const std::array<u8, 256> &eeprom) {
    std::array<u8, machine_nvram::file_bytes> record{};
    std::array<u8, 512> kept{};
    std::copy(eeprom.begin(), eeprom.end(), kept.begin());
    machine_nvram::store(record.data(), kept);
    return write_bytes(path, record);
}

std::string toml_quoted(const std::string &path) {
    std::string out = "\"";
    for (const char c : path) {
        if (c == '\\' || c == '"') out += '\\';
        out += c;
    }
    return out + "\"";
}

fs::path fresh(const fs::path &work, const char *name) {
    std::error_code ignored;
    fs::remove_all(work / name, ignored);
    fs::create_directories(work / name, ignored);
    return work / name;
}

void finds_eeproms(const fs::path &work) {
    const std::array<u8, 256> console_a = eeprom_with(key_of(1), '1'), console_b = eeprom_with(key_of(2), '2');
    const std::array<u8, 256> console_c = eeprom_with(key_of(3), '3');
    std::string error;

    const fs::path own = fresh(work, "own");
    check(write_text(own / "A.qcow2", "disk") && write_nvram(own / "A.qcow2.nvram", console_a) &&
              write_bytes(own / "eeprom.bin", console_b),
          "own: files written");
    xbox_save_files::console_eeprom found = xbox_save_files::find_eeprom(text_of(own / "A.qcow2"), {});
    check(found.where == xbox_save_files::EW_nvram && found.bytes == console_a &&
              found.path == text_of(own / "A.qcow2") + ".nvram",
          "own: the NVRAM file's EEPROM");
    check(xbox_save_files::console_of(found) == xbox_save_files::console_of_disk(text_of(own / "A.qcow2")),
          "own: the same console as the disk's own print");

    const fs::path beside = fresh(work, "beside");
    check(write_text(beside / "xbox_hdd.qcow2", "disk") && write_bytes(beside / "eeprom.bin", console_b),
          "beside: files written");
    found = xbox_save_files::find_eeprom(text_of(beside / "xbox_hdd.qcow2"), {});
    check(found.where == xbox_save_files::EW_beside_disk && found.bytes == console_b, "beside: eeprom.bin");

    const fs::path disks = fresh(work, "disks"), xemu = fresh(work, "xemu-data");
    check(write_text(disks / "xemu.qcow2", "disk") && write_bytes(xemu / "mine.bin", console_c) &&
              write_bytes(xemu / "eeprom.bin", console_a),
          "xemu: files written");
    const std::string settings =
        "[general]\r\nshow_welcome = false\r\n\r\n[input]\r\ngamepad_mappings = [\r\n"
        "    { gamepad_id = '0300'},\r\n    [ 1, 2 ],\r\n    ]\r\n\r\n"
        "[ sys . \"files\" ]  # the files\r\nbootrom_path = '/x/mcpx_1.0.bin'\r\n"
        "eeprom_path = 'mine.bin'\r\nhdd_path = " +
        toml_quoted(text_of(disks / ".." / "disks" / "xemu.qcow2")) + "  # the disk\r\n";
    check(write_text(xemu / "xemu.toml", settings), "xemu: settings written");
    found = xbox_save_files::find_eeprom(text_of(disks / "xemu.qcow2"), {text_of(xemu)});
    check(found.where == xbox_save_files::EW_xemu_settings && found.bytes == console_c &&
              fs::path(found.path) == xemu / "mine.bin",
          "xemu: the settings' EEPROM, relative to their folder (" + found.path + ")");

    check(write_text(xemu / "xemu.toml", "[sys.files]\nbootrom_path = '/x/mcpx_1.0.bin'\n"),
          "xemu: settings with no files written");
    found = xbox_save_files::find_eeprom(text_of(disks / "xemu.qcow2"), {text_of(xemu)});
    check(found.where == xbox_save_files::EW_xemu_settings && found.bytes == console_a &&
              fs::path(found.path) == xemu / "eeprom.bin",
          "xemu: the folder's eeprom.bin");

    check(write_text(disks / "other.qcow2", "disk") &&
              write_text(xemu / "xemu.toml", "[sys.files]\neeprom_path = " + toml_quoted(text_of(xemu / "mine.bin")) +
                                                 "\nhdd_path = " + toml_quoted(text_of(disks / "other.qcow2")) + "\n"),
          "xemu: settings for another disk written");
    found = xbox_save_files::find_eeprom(text_of(disks / "xemu.qcow2"), {text_of(xemu)});
    check(found.where == xbox_save_files::EW_none && found.path.empty() &&
              fs::path(found.xemu_other_disk) == xemu / "mine.bin" && xbox_save_files::console_of(found).empty(),
          "xemu: another disk's settings give no EEPROM, offering theirs");
    const xbox_save_files::signing none = xbox_save_files::signing_for(found, {});
    check(!none.console && none.no_eeprom, "xemu: no console to sign for, and no EEPROM");

    const fs::path bare = fresh(work, "bare");
    check(write_text(bare / "lone.qcow2", "disk"), "bare: disk written");
    found = xbox_save_files::find_eeprom(text_of(bare / "lone.qcow2"), {text_of(work / "no-such-folder")});
    check(found.where == xbox_save_files::EW_none && found.xemu_other_disk.empty(), "bare: no EEPROM");

    xbox_save_files::console_eeprom chosen;
    check(xbox_save_files::read_eeprom(text_of(xemu / "mine.bin"), chosen, error) && chosen.bytes == console_c,
          "chosen: an eeprom.bin: " + error);
    check(xbox_save_files::read_eeprom(text_of(own / "A.qcow2.nvram"), chosen, error) && chosen.bytes == console_a,
          "chosen: an NVRAM file: " + error);
    std::array<u8, 256> scrambled = console_b;
    scrambled[0x20] ^= 0x5A;
    check(write_bytes(bare / "scrambled.bin", scrambled) && write_text(bare / "short.bin", "not an EEPROM"),
          "chosen: bad files written");
    check(!xbox_save_files::read_eeprom(text_of(bare / "scrambled.bin"), chosen, error) &&
              error.find("does not open") != std::string::npos,
          "chosen: a damaged EEPROM is refused: " + error);
    check(!xbox_save_files::read_eeprom(text_of(bare / "short.bin"), chosen, error) &&
              error.find("not an Xbox EEPROM") != std::string::npos,
          "chosen: a file of another size is refused: " + error);
    check(!xbox_save_files::read_eeprom(text_of(bare / "missing.bin"), chosen, error), "chosen: a missing file");

    const std::array<u8, 256> console_d = later_eeprom(sealed_1_1_to_1_5_key_6, '6');
    const std::array<u8, 256> console_e = later_eeprom(sealed_1_6_key_7, '7');
    const fs::path later = fresh(work, "later");
    check(write_text(later / "xbox_hdd.qcow2", "disk") && write_bytes(later / "eeprom.bin", console_d) &&
              write_bytes(later / "one-six.bin", console_e) && write_nvram(later / "one-six.nvram", console_e),
          "later: files written");
    found = xbox_save_files::find_eeprom(text_of(later / "xbox_hdd.qcow2"), {});
    xbox_save_files::signing keys = xbox_save_files::signing_for(found, {});
    check(found.where == xbox_save_files::EW_beside_disk && found.bytes == console_d && keys.console &&
              keys.hdd_key == key_of(6),
          "later: a revision 1.1 to 1.5 eeprom.bin beside the disk, and its HDD key");
    check(xbox_save_files::read_eeprom(text_of(later / "one-six.bin"), chosen, error) && chosen.bytes == console_e,
          "later: a revision 1.6 eeprom.bin chosen: " + error);
    chosen.where = xbox_save_files::EW_chosen;
    keys = xbox_save_files::signing_for(chosen, {});
    check(keys.console && keys.hdd_key == key_of(7) && !xbox_save_files::console_of(chosen).empty() &&
              xbox_save_files::console_of(chosen) != xbox_save_files::console_of(found),
          "later: the 1.6 console's HDD key and print");
    for (const u32 at : {0x00u, 0x14u, 0x1cu, 0x2cu}) {
        std::array<u8, 256> damaged = console_e;
        damaged[at] ^= 0x01;
        check(write_bytes(later / "damaged.bin", damaged) &&
                  !xbox_save_files::read_eeprom(text_of(later / "damaged.bin"), chosen, error) &&
                  error.find("does not open") != std::string::npos,
              "later: a damaged 1.6 EEPROM is refused (byte " + std::to_string(at) + "): " + error);
    }
    check(xbox_save_files::nvram_with_hdd_key(text_of(later / "one-six.nvram"), text_of(later / "resealed.nvram"),
                                              key_of(8), error) &&
              xbox_save_files::read_eeprom(text_of(later / "resealed.nvram"), chosen, error) &&
              chosen.bytes == later_eeprom(sealed_1_6_key_8, '7'),
          "later: a 1.6 NVRAM file's HDD key resealed under the 1.6 key: " + error);
}

bool make_disk(const fs::path &path) {
    std::vector<disk_piece> pieces;
    std::string error;
    return check(XBOX::new_disk(XBOX::stamps_at(1795000000), pieces, error) &&
                     qcow2_host::create_disk(text_of(path), XBOX::new_disk_bytes, pieces, error),
                 "a new disk: " + error);
}

// A new disk's C: holds the stand-in dashboard as both dashboards a title looks at, each with a certificate
// version above any dashboard update's, or an Xbox Live title would run its disc's update (Phantasy Star Online).
void new_disk_dashboards() {
    std::vector<disk_piece> pieces;
    std::string error;
    if (!check(XBOX::new_disk(XBOX::stamps_at(1795000000), pieces, error), "dashboards: a new disk: " + error)) return;
    fatx::piece_io disk(XBOX::new_disk_bytes);
    bool written = true;
    for (const disk_piece &piece : pieces) written = written && disk.write(piece.offset, piece.bytes);
    fatx::volume c;
    if (!check(written && c.open_partition(disk, 'C'), "dashboards: C: opens")) return;
    std::vector<u8> dashboard, online;
    check(c.read("xboxdash.xbe", dashboard) && c.read("XODASH/xonlinedash.xbe", online) && dashboard == online,
          "dashboards: xboxdash.xbe and XODASH/xonlinedash.xbe are the same stand-in");
    const auto u32_at = [&](size_t at) {
        return at + 4 <= dashboard.size() ? static_cast<u32>(dashboard[at]) | static_cast<u32>(dashboard[at + 1]) << 8 |
                                                static_cast<u32>(dashboard[at + 2]) << 16 |
                                                static_cast<u32>(dashboard[at + 3]) << 24
                                          : 0u;
    };
    const u64 version_at = static_cast<u64>(u32_at(0x118)) - u32_at(0x104) + 0xac;
    check(dashboard.size() == XBOX::stub_dashboard_bytes && u32_at(version_at) == 0x7fffffffu,
          "dashboards: the certificate version is 7FFFFFFFh");
    bool rest_same = dashboard.size() == XBOX::stub_dashboard_bytes;
    for (size_t n = 0; rest_same && n < dashboard.size(); ++n)
        rest_same = (n >= version_at && n < version_at + 4) || dashboard[n] == XBOX::stub_dashboard[n];
    check(rest_same, "dashboards: the rest is the embedded stand-in, byte for byte");
}

// A disk made before the Xbox Live dashboard (the stub alone as C:\xboxdash.xbe) gets the new layout when it is
// bound; a new disk is left as it is, and so is a C: holding any other dashboard.
void refreshes_old_dashboards() {
    std::vector<disk_piece> pieces;
    std::string error;
    if (!check(XBOX::new_disk(XBOX::stamps_at(1795000000), pieces, error), "refresh: a new disk: " + error)) return;
    const auto disk_with = [&](std::span<const u8> dashboard, bool online) {
        auto disk = std::make_unique<fatx::piece_io>(XBOX::new_disk_bytes);
        bool ok = true;
        for (const disk_piece &piece : pieces) ok = ok && disk->write(piece.offset, piece.bytes);
        fatx::volume c;
        const fatx::times stamp{1, 1, 1};
        ok = ok && c.open_partition(*disk, 'C') && c.write_file("xboxdash.xbe", dashboard, stamp);
        if (ok && !online) ok = c.remove_tree("XODASH");
        ok = ok && c.flush();
        return ok ? std::move(disk) : nullptr;
    };
    const std::span<const u8> stub{XBOX::stub_dashboard, static_cast<size_t>(XBOX::stub_dashboard_bytes)};
    std::vector<u8> stand_in;
    {
        fatx::piece_io fresh(XBOX::new_disk_bytes);
        for (const disk_piece &piece : pieces) (void)fresh.write(piece.offset, piece.bytes);
        fatx::volume c;
        (void)(c.open_partition(fresh, 'C') && c.read("xboxdash.xbe", stand_in));
    }
    std::string note;
    auto old = disk_with(stub, false);
    std::vector<u8> dashboard, online;
    fatx::volume c;
    check(old && XBOX::refresh_stand_in_dashboard(*old, 1795000000, note) && !note.empty() && c.open_partition(*old, 'C') &&
              c.read("xboxdash.xbe", dashboard) && c.read("XODASH/xonlinedash.xbe", online) && dashboard == stand_in &&
              online == stand_in && !c.check().errors,
          "refresh: an old disk gets both dashboards at the new version");
    note = "unset";
    check(old && XBOX::refresh_stand_in_dashboard(*old, 1795000000, note) && note.empty(), "refresh: a refreshed disk is left alone");
    std::vector<u8> console(stub.begin(), stub.end());
    console[0x200] ^= 0xff;
    auto own = disk_with(console, false);
    fatx::volume d;
    fatx::entry folder;
    check(own && XBOX::refresh_stand_in_dashboard(*own, 1795000000, note) && note.empty() && d.open_partition(*own, 'C') &&
              d.read("xboxdash.xbe", dashboard) && dashboard == console && !d.stat("XODASH", folder),
          "refresh: a console's own dashboard is left alone");
}

void refuses_held_disks(const fs::path &work) {
    const fs::path folder = fresh(work, "held");
    const fs::path disk = folder / "held.qcow2";
    if (!make_disk(disk) || !make_disk(folder / "free.qcow2")) return;
    std::error_code link_error;
    fs::create_symlink(disk, folder / "link.qcow2", link_error);
    std::string error;
    xbox_save_files::disk_holder holder = xbox_save_files::DH_none;

    const std::vector<std::string> machine_paths{text_of(disk), text_of(folder / ".." / "held" / "held.qcow2"),
                                                 link_error ? text_of(disk) : text_of(folder / "link.qcow2")};
    for (const std::string &machine : machine_paths) {
        for (const bool writable : {false, true}) {
            const auto opened = xbox_save_files::open_unheld_disk(text_of(disk), machine, writable, holder, error);
            check(!opened && holder == xbox_save_files::DH_machine,
                  "machine: refused, " + std::string(writable ? "written" : "read") + ", the machine's at " + machine);
        }
    }
    const auto free_disk =
        xbox_save_files::open_unheld_disk(text_of(folder / "free.qcow2"), text_of(disk), false, holder, error);
    check(free_disk && holder == xbox_save_files::DH_none, "machine: another disk opens: " + error);

    std::string why;
    std::unique_ptr<qcow2::file_io> held = qcow2_host::open_file(text_of(disk), true, why);
    if (!check(held != nullptr, "program: the disk held: " + why)) return;
    for (const bool writable : {false, true}) {
        const auto opened = xbox_save_files::open_unheld_disk(text_of(disk), {}, writable, holder, error);
        check(!opened && holder == xbox_save_files::DH_other_program,
              "program: refused, " + std::string(writable ? "written" : "read") + " (" + error + ")");
    }
    held.reset();
    const auto later = xbox_save_files::open_unheld_disk(text_of(disk), {}, true, holder, error);
    check(later && holder == xbox_save_files::DH_none, "program: opens once let go: " + error);
}

constexpr const char *game_id = "4e4e0001";
constexpr const char *game_save = "UDATA/4e4e0001/0A0B0C0D0E0F";

std::vector<u8> noise(u64 size, u64 seed) {
    std::vector<u8> out(size);
    u64 state = seed * 0x9E3779B97F4A7C15ull + 1;
    for (u8 &b : out) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        b = static_cast<u8>(state);
    }
    return out;
}

std::vector<u8> utf16(const std::string &text) {
    std::vector<u8> out{0xFF, 0xFE};
    for (const char c : text) {
        out.push_back(static_cast<u8>(c));
        out.push_back(0);
    }
    return out;
}

xbox_saves::key16 title_key() { return key_of(9); }

bool signed_for(fatx::volume &e, const xbox_saves::key16 &console_key) {
    std::vector<u8> bytes;
    if (!e.read(std::string(game_save) + "/game.sav", bytes)) return false;
    const auto found = xbox_saves::find_signatures(bytes, title_key(), &console_key);
    return found.size() == 1 && found[0].kind == xbox_saves::SK_console && found[0].at == 6124;
}

std::function<bool(const std::string &, xbox_saves::key16 &, std::string &)> the_disc() {
    return [](const std::string &id, xbox_saves::key16 &key, std::string &disc) {
        if (id != game_id) return false;
        key = title_key();
        disc = "/discs/Test Game.iso";
        return true;
    };
}

void imports_for_chosen_eeprom(const fs::path &work, const char *name, const std::array<u8, 256> &target_eeprom,
                                const xbox_saves::key16 &target_hdd_key) {
    const std::string prefix = std::string(name) + ": ";
    const fs::path folder = fresh(work, name);
    const std::array<u8, 256> source_eeprom = eeprom_with(key_of(4), '4');
    const xbox_saves::key16 source_key = xbox_saves::console_key(key_of(4), source_eeprom);
    const xbox_saves::key16 target_key = xbox_saves::console_key(target_hdd_key, target_eeprom);
    std::string error;

    std::vector<u8> volume(u64(4) << 20);
    fatx::memory_io io(volume);
    fatx::format_options options;
    options.volume_id = 0x12345678;
    options.sector_bytes = 512;
    options.sectors_per_cluster = 32;
    options.zeroed = true;
    fatx::volume source;
    if (!check(fatx::format(io, 0, volume.size(), options, error) && source.open(io, 0, volume.size(), 512),
               prefix + "a source volume: " + error))
        return;
    const fatx::times t{fatx::encode_time({2026, 11, 19, 10, 0, 0}), fatx::encode_time({2026, 11, 19, 10, 0, 2}),
                        fatx::encode_time({2026, 11, 19, 10, 0, 4})};
    std::vector<u8> game = noise(6144, 21);
    const xbox_saves::file_signature layout{xbox_saves::SK_console, 6124, 0, 6124};
    check(xbox_saves::sign_again(game, {&layout, 1}, title_key(), source_key) && source.make_directories(game_save, t) &&
              source.write_file("UDATA/4e4e0001/TitleMeta.xbx", utf16("TitleName=Test Game\r\n"), t) &&
              source.write_file(std::string(game_save) + "/SaveMeta.xbx", utf16("Name=Slot 1\r\n"), t) &&
              source.write_file(std::string(game_save) + "/game.sav", game, t),
          prefix + "the source's save");
    check(signed_for(source, source_key), prefix + "signed for the source console");
    xbox_save_files::signing source_keys;
    source_keys.console = true;
    source_keys.hdd_key = source_key;
    source_keys.title_key = the_disc();
    xbox_save_files::console_eeprom source_console;
    source_console.where = xbox_save_files::EW_chosen;
    source_console.bytes = source_eeprom;
    const std::string zip = text_of(folder / "game.zip");
    xbox_saves::save_set exported;
    check(xbox_save_files::export_zip(source, {game_id, {}, true, false}, zip, "/disks/source.qcow2",
                                      xbox_save_files::console_of(source_console), 1795000000, &source_keys, exported,
                                      error),
          prefix + "exported: " + error);

    const fs::path disk = folder / "xbox_hdd.qcow2";
    if (!make_disk(disk) || !check(write_bytes(folder / "xemu" / "eeprom.bin", target_eeprom), prefix + "eeprom.bin"))
        return;
    xbox_save_files::console_eeprom picked;
    check(xbox_save_files::read_eeprom(text_of(folder / "xemu" / "eeprom.bin"), picked, error),
          prefix + "the chosen EEPROM: " + error);
    picked.where = xbox_save_files::EW_chosen;
    xbox_save_files::signing target_keys = xbox_save_files::signing_for(picked, {});
    check(target_keys.console && !target_keys.no_eeprom && target_keys.hdd_key == target_key,
          prefix + "the chosen EEPROM's console key");
    target_keys.title_key = the_disc();
    const std::string target_console = xbox_save_files::console_of(picked);
    check(!target_console.empty() && target_console != exported.console, prefix + "another console's print");

    xbox_save_files::import_package package;
    check(xbox_save_files::open_import(zip, 1795000000, package, error) && package.sets.size() == 1,
          prefix + "the zip opens: " + error);
    if (package.sets.size() != 1) return;
    xbox_save_files::disk_holder holder = xbox_save_files::DH_none;
    {
        const auto opened = xbox_save_files::open_unheld_disk(text_of(disk), {}, true, holder, error);
        if (!check(opened != nullptr, prefix + "the disk opens to be written: " + error)) return;
        xbox_saves::apply_result result;
        xbox_save_files::resign_outcome outcome;
        check(xbox_save_files::import_set(opened->e, package, package.sets[0], xbox_saves::ES_refuse, 1795000000,
                                          target_console, &target_keys, result, outcome, error) &&
                  result.check.clean(),
              prefix + "imported: " + error);
        check(outcome.state == xbox_save_files::RS_resigned && outcome.files == 1,
              prefix + "re-signed: " + xbox_save_files::resign_text(outcome));
        check(xbox_save_files::close_disk(*opened, nullptr, error), prefix + "the disk flushed: " + error);
    }
    {
        const auto opened = xbox_save_files::open_unheld_disk(text_of(disk), {}, false, holder, error);
        check(opened && signed_for(opened->e, target_key) && !signed_for(opened->e, source_key),
              prefix + "the disk's save is signed for the chosen EEPROM's console: " + error);
    }
    // The disk's saves by the console that signed them, as an xemu disk is checked before it is played in place: its
    // save verifies with the target console's EEPROM (here as xemu's, beside the disk) and not with the source's.
    if (check(write_bytes(folder / "eeprom.bin", target_eeprom), prefix + "xemu's eeprom.bin beside the disk")) {
        xbox_save_files::save_key_check keys;
        check(xbox_save_files::check_save_keys(text_of(disk), source_console, the_disc(), {}, keys, error) &&
                  keys.xemu == 1 && keys.ours == 0 && keys.unverified == 0 && keys.titles_without_game == 0 &&
                  keys.xemu_eeprom.where == xbox_save_files::EW_beside_disk && keys.xemu_eeprom.bytes == target_eeprom,
              prefix + "a save only xemu's EEPROM verifies: " + error);
        check(xbox_save_files::check_save_keys(text_of(disk), picked, the_disc(), {}, keys, error) && keys.ours == 1 &&
                  keys.xemu == 0,
              prefix + "a save this console's EEPROM verifies: " + error);
        check(xbox_save_files::check_save_keys(text_of(disk), {}, the_disc(), {}, keys, error) && keys.xemu == 1 &&
                  keys.ours == 0,
              prefix + "with no EEPROM of its own, a save xemu's verifies: " + error);
        check(xbox_save_files::check_save_keys(text_of(disk), source_console, {}, {}, keys, error) &&
                  keys.titles_without_game == 1 && keys.xemu == 0,
              prefix + "a game whose disc is not known is counted apart: " + error);
        xbox_save_files::console_eeprom given;
        check(xbox_save_files::nvram_with_eeprom(text_of(disk), target_eeprom, error) &&
                  xbox_save_files::read_eeprom(text_of(disk) + ".nvram", given, error) && given.bytes == target_eeprom,
              prefix + "xemu's EEPROM given to the disk's NVRAM file: " + error);
        std::error_code removed;
        fs::remove(folder / "eeprom.bin", removed);
        fs::remove(fs::path(text_of(disk) + ".nvram"), removed);
    }

    std::vector<u8> blank(u64(4) << 20);
    fatx::memory_io blank_io(blank);
    fatx::volume target;
    if (!check(fatx::format(blank_io, 0, blank.size(), options, error) && target.open(blank_io, 0, blank.size(), 512),
               prefix + "a blank volume: " + error))
        return;
    xbox_save_files::signing unknown = xbox_save_files::signing_for(xbox_save_files::console_eeprom{}, {});
    unknown.title_key = the_disc();
    xbox_saves::apply_result result;
    xbox_save_files::resign_outcome outcome;
    check(xbox_save_files::import_set(target, package, package.sets[0], xbox_saves::ES_refuse, 1795000000, {},
                                      &unknown, result, outcome, error),
          prefix + "imported with no EEPROM: " + error);
    const std::string note = xbox_save_files::resign_text(outcome);
    check(outcome.state == xbox_save_files::RS_no_eeprom && note.find("EEPROM") != std::string::npos &&
              signed_for(target, source_key),
          prefix + "no EEPROM, not re-signed, said so: " + note);
}

// default_eeprom() as every machine without an NVRAM file or eeprom.bin starts from it.
constexpr const char *default_eeprom_sha256 = "268c162dff7bb8b959374395bb306bc3b0fca40fc491bec743742f5551a4aff9";

u32 le32_at(const std::array<u8, 256> &eeprom, u32 at) {
    return u32{eeprom[at]} | u32{eeprom[at + 1]} << 8 | u32{eeprom[at + 2]} << 16 | u32{eeprom[at + 3]} << 24;
}

// A section's checksum: its words summed to 64 bits, the carry folded in, inverted.
u32 section_sum(const std::array<u8, 256> &eeprom, u32 from, u32 to) {
    u64 sum = 0;
    for (u32 at = from; at < to; at += 4) sum += le32_at(eeprom, at);
    return ~static_cast<u32>((sum >> 32) + sum);
}

// A new machine's console identity: valid seal and checksums, twelve digits, Microsoft's OUI, a new one each time;
// the fixed default stays as it was, so runs on a disk without an NVRAM file start alike.
void new_identities(const fs::path &work) {
    const std::array<u8, 256> fixed = XBOX::default_eeprom();
    check(xbox_saves::sha256_hex(fixed) == default_eeprom_sha256, "identity: the default EEPROM is the same as before: " +
                                                                      xbox_saves::sha256_hex(fixed));
    check(XBOX::eeprom_identity_shared(fixed), "identity: the default EEPROM's is shared");
    std::vector<std::array<u8, 256>> made;
    for (u32 n = 0; n < 16; ++n) {
        const std::array<u8, 256> e = XBOX::new_console_eeprom();
        const std::string at = "identity " + std::to_string(n) + ": ";
        xbox_saves::key16 key{};
        u32 region = 0;
        check(XBOX::eeprom_hdd_key(e, key) && XBOX::eeprom_region(e, region) && region == 1,
              at + "the protected section opens, region North America");
        check(std::any_of(key.begin(), key.end(), [](u8 b) { return b != 0; }), at + "a nonzero HDD key");
        check(xbox_saves::console_key(key, e) == key, at + "saves are signed with the HDD key itself");
        check(le32_at(e, 0x30) == section_sum(e, 0x34, 0x60) && le32_at(e, 0x60) == section_sum(e, 0x64, 0xc0),
              at + "the factory and user checksums");
        bool digits = true, zeros = true;
        for (u32 i = 0x34; i < 0x40; ++i) {
            digits = digits && e[i] >= '0' && e[i] <= '9';
            zeros = zeros && e[i] == '0';
        }
        check(digits && !zeros, at + "a serial number of twelve digits");
        check(e[0x40] == 0x00 && e[0x41] == 0x50 && e[0x42] == 0xf2 &&
                  !std::equal(e.begin() + 0x40, e.begin() + 0x46, fixed.begin() + 0x40),
              at + "a MAC address under 00:50:F2, not the default's");
        check(std::any_of(e.begin() + 0x48, e.begin() + 0x58, [](u8 b) { return b != 0; }), at + "an online key");
        check(le32_at(e, 0x58) == le32_at(fixed, 0x58) && std::equal(e.begin() + 0x5c, e.end(), fixed.begin() + 0x5c),
              at + "video standard and user section as the default's");
        check(!XBOX::eeprom_identity_shared(e), at + "not shared");
        for (const std::array<u8, 256> &other : made)
            check(!std::equal(e.begin(), e.begin() + 0x30, other.begin()) &&
                      !std::equal(e.begin() + 0x34, e.begin() + 0x40, other.begin() + 0x34) &&
                      !std::equal(e.begin() + 0x40, e.begin() + 0x46, other.begin() + 0x40) &&
                      !std::equal(e.begin() + 0x48, e.begin() + 0x58, other.begin() + 0x48),
                  at + "unlike the ones before it");
        made.push_back(e);
    }
    // A 1.6 console keeps its key: resealed under 1.6's.
    std::array<u8, 256> later = later_eeprom(sealed_1_6_key_7, '7');
    const XBOX::console_identity id = XBOX::random_console_identity();
    xbox_saves::key16 key{};
    xbox_save_files::console_eeprom read;
    std::string error;
    const fs::path folder = fresh(work, "identity");
    check(XBOX::set_console_identity(later, id) && XBOX::eeprom_hdd_key(later, key) && key == id.hdd_key &&
              write_bytes(folder / "one-six.bin", later) &&
              xbox_save_files::read_eeprom(text_of(folder / "one-six.bin"), read, error) &&
              std::equal(later.begin() + 0x34, later.begin() + 0x40, id.serial.begin()),
          "identity: a 1.6 EEPROM resealed with a new identity: " + error);
    std::array<u8, 256> damaged = XBOX::default_eeprom();
    damaged[0x20] ^= 1;
    check(!XBOX::set_console_identity(damaged, id), "identity: a damaged EEPROM is refused");

    // A new machine's NVRAM file; one already there is kept.
    const std::string disk = text_of(folder / "new.qcow2");
    check(xbox_save_files::new_machine_nvram(disk, error) &&
              xbox_save_files::read_eeprom(disk + ".nvram", read, error) &&
              !xbox_save_files::identity_shared(read.bytes) && !xbox_save_files::identity_shared_of_disk(disk),
          "identity: a new machine's NVRAM file: " + error);
    const std::array<u8, 256> first = read.bytes;
    check(xbox_save_files::new_machine_nvram(disk, error) &&
              xbox_save_files::read_eeprom(disk + ".nvram", read, error) && read.bytes == first,
          "identity: a machine's NVRAM file is kept: " + error);
    check(write_nvram(folder / "old.qcow2.nvram", fixed) &&
              xbox_save_files::identity_shared_of_disk(text_of(folder / "old.qcow2")),
          "identity: an old machine's is shared");
}

// A machine with the shared identity given its own: its saves and title data signed for the old console are signed
// again for the new one; a game whose disc is not found stops it, unless told to go on, and its saves stay as they
// were. The dashboard's title data (FFFE0000), which no disc carries, does not stop it.
void gives_identity(const fs::path &work) {
    const fs::path folder = fresh(work, "give");
    const fs::path disk = folder / "Xbox.qcow2";
    const std::string nvram = text_of(disk) + ".nvram";
    const std::array<u8, 256> old_eeprom = XBOX::default_eeprom();
    if (!make_disk(disk) || !check(write_nvram(nvram, old_eeprom), "give: the shared identity's NVRAM file")) return;
    const xbox_saves::key16 old_key = xbox_saves::console_key({}, old_eeprom);
    std::string error;
    const fatx::times t{fatx::encode_time({2026, 12, 10, 10, 0, 0}), fatx::encode_time({2026, 12, 10, 10, 0, 2}),
                        fatx::encode_time({2026, 12, 10, 10, 0, 4})};
    const std::string other_save = "UDATA/4e4e0002/111111111111";
    std::vector<u8> game = noise(6144, 31);
    const std::vector<u8> other = noise(6144, 32);
    const xbox_saves::file_signature layout{xbox_saves::SK_console, 6124, 0, 6124};
    // Title data signed as Conker's TDATA preferences.bin: over 0-12 at 12, and over 0-1004 at 1004.
    const std::string preferences = "TDATA/4e4e0001/preferences.bin";
    std::vector<u8> prefs = noise(1024, 33);
    const std::array<xbox_saves::file_signature, 2> prefs_layout{
        xbox_saves::file_signature{xbox_saves::SK_console, 12, 0, 12},
        xbox_saves::file_signature{xbox_saves::SK_console, 1004, 0, 1004}};
    const std::vector<u8> dashboard_data = noise(512, 34);
    const auto prefs_signed_for = [&](fatx::volume &e, const xbox_saves::key16 &key) {
        std::vector<u8> bytes;
        if (!e.read(preferences, bytes)) return false;
        const auto found = xbox_saves::find_signatures(bytes, title_key(), &key);
        return std::count_if(found.begin(), found.end(), [](const xbox_saves::file_signature &f) {
                   return f.kind == xbox_saves::SK_console && (f.at == 12 || f.at == 1004);
               }) == 2;
    };
    xbox_save_files::disk_holder holder = xbox_save_files::DH_none;
    {
        const auto opened = xbox_save_files::open_unheld_disk(text_of(disk), {}, true, holder, error);
        if (!check(opened != nullptr, "give: the disk opens: " + error)) return;
        fatx::volume &e = opened->e;
        check(xbox_saves::sign_again(game, {&layout, 1}, title_key(), old_key) && e.make_directories(game_save, t) &&
                  e.write_file("UDATA/4e4e0001/TitleMeta.xbx", utf16("TitleName=Test Game\r\n"), t) &&
                  e.write_file(std::string(game_save) + "/SaveMeta.xbx", utf16("Name=Slot 1\r\n"), t) &&
                  e.write_file(std::string(game_save) + "/game.sav", game, t) && e.make_directories(other_save, t) &&
                  e.write_file("UDATA/4e4e0002/TitleMeta.xbx", utf16("TitleName=Other Game\r\n"), t) &&
                  e.write_file(other_save + "/SaveMeta.xbx", utf16("Name=Slot\r\n"), t) &&
                  e.write_file(other_save + "/other.sav", other, t),
              "give: the saves written");
        check(xbox_saves::sign_again(prefs, prefs_layout, title_key(), old_key) &&
                  e.make_directories("TDATA/4e4e0001", t) && e.write_file(preferences, prefs, t) &&
                  e.make_directories("TDATA/fffe0000", t) &&
                  e.write_file("TDATA/fffe0000/music.db", dashboard_data, t),
              "give: the title data written");
        check(signed_for(e, old_key) && prefs_signed_for(e, old_key), "give: signed for the shared console");
        check(xbox_save_files::close_disk(*opened, nullptr, error), "give: flushed: " + error);
    }
    const std::string archive = text_of(folder / "archive");
    xbox_save_files::identity_change change;
    {
        const auto opened = xbox_save_files::open_unheld_disk(text_of(disk), {}, true, holder, error);
        if (!check(opened != nullptr, "give: the disk opens again: " + error)) return;
        check(!xbox_save_files::give_console_identity(opened->e, text_of(disk), the_disc(), archive, 1796000000, false,
                                                      change, error) &&
                  error.empty() && change.no_disc == std::vector<std::string>{"Other Game"},
              "give: stops for the game with no disc: " + error);
        xbox_save_files::console_eeprom still;
        check(xbox_save_files::read_eeprom(nvram, still, error) && still.bytes == old_eeprom &&
                  signed_for(opened->e, old_key) && prefs_signed_for(opened->e, old_key) &&
                  !fs::exists(nvram + ".old"),
              "give: nothing changed");
        check(xbox_save_files::give_console_identity(opened->e, text_of(disk), the_disc(), archive, 1796000000, true,
                                                     change, error),
              "give: given: " + error);
        check(xbox_save_files::close_disk(*opened, nullptr, error), "give: flushed after: " + error);
    }
    xbox_save_files::console_eeprom now, kept;
    xbox_saves::key16 new_hdd_key{};
    check(xbox_save_files::read_eeprom(nvram, now, error) && !xbox_save_files::identity_shared(now.bytes) &&
              XBOX::eeprom_hdd_key(now.bytes, new_hdd_key) && change.serial == xbox_save_files::serial_of(now.bytes) &&
              std::equal(now.bytes.begin() + 0x58, now.bytes.end(), old_eeprom.begin() + 0x58),
          "give: the NVRAM file's new identity, the rest as it was: " + error);
    check(change.old_nvram == nvram + ".old" && xbox_save_files::read_eeprom(change.old_nvram, kept, error) &&
              kept.bytes == old_eeprom,
          "give: the old NVRAM file kept: " + error);
    check(change.games == 1 && change.files == 2 && change.no_disc == std::vector<std::string>{"Other Game"} &&
              change.backup.versions >= 4,
          "give: one game's save and title data signed again, all backed up (" + std::to_string(change.files) +
              " files, " + std::to_string(change.backup.versions) + " versions)");
    const xbox_saves::key16 new_key = xbox_saves::console_key(new_hdd_key, now.bytes);
    const auto opened = xbox_save_files::open_unheld_disk(text_of(disk), {}, false, holder, error);
    std::vector<u8> other_now, dashboard_now;
    std::vector<xbox_saves::title_info> titles;
    check(opened && signed_for(opened->e, new_key) && !signed_for(opened->e, old_key) &&
              opened->e.read(other_save + "/other.sav", other_now) && other_now == other &&
              xbox_saves::list_titles(opened->e, titles, error) && titles.size() == 3 && opened->e.check().clean(),
          "give: the save verifies under the new key, the other game's is as it was: " + error);
    check(opened && prefs_signed_for(opened->e, new_key) && !prefs_signed_for(opened->e, old_key) &&
              opened->e.read("TDATA/fffe0000/music.db", dashboard_now) && dashboard_now == dashboard_data,
          "give: the title data verifies under the new key, the dashboard's is as it was");
    std::vector<xbox_save_files::archived_version> versions;
    check(xbox_save_files::archive_list(archive, versions, error) && versions.size() >= 2,
          "give: the archive holds the saves as they were: " + error);
}

// Several games' saves in one .zip, each game's in its own folder with its manifest, come back whole.
void exports_many_games(const fs::path &work) {
    const fs::path folder = fresh(work, "many");
    std::string error;
    fatx::format_options options;
    options.volume_id = 0x12345678;
    options.sector_bytes = 512;
    options.sectors_per_cluster = 32;
    options.zeroed = true;
    std::vector<u8> volume(u64(4) << 20);
    fatx::memory_io io(volume);
    fatx::volume source;
    if (!check(fatx::format(io, 0, volume.size(), options, error) && source.open(io, 0, volume.size(), 512),
               "many: a source volume: " + error))
        return;
    const fatx::times t{fatx::encode_time({2026, 11, 22, 10, 0, 0}), fatx::encode_time({2026, 11, 22, 10, 0, 2}),
                        fatx::encode_time({2026, 11, 22, 10, 0, 4})};
    struct game {
        const char *id, *name;
        std::vector<const char *> saves;
    };
    const std::vector<game> games{{"4e4e0001", "Test Game", {"0A0B0C0D0E0F", "0A0B0C0D0E10"}},
                                  {"4e4e0002", "Other: Game", {"111111111111"}}};
    u64 seed = 40;
    for (const game &g : games) {
        const std::string title = std::string("UDATA/") + g.id;
        check(source.make_directories(title, t) &&
                  source.write_file(title + "/TitleMeta.xbx", utf16(std::string("TitleName=") + g.name + "\r\n"), t),
              std::string("many: ") + g.name + "'s title");
        for (const char *save : g.saves)
            check(source.make_directories(title + "/" + save, t) &&
                      source.write_file(title + "/" + save + "/SaveMeta.xbx", utf16("Name=Slot\r\n"), t) &&
                      source.write_file(title + "/" + save + "/game.sav", noise(3000, ++seed), t),
                  std::string("many: save ") + save);
    }
    // Both of the first game's saves, and the second game's.
    std::vector<xbox_saves::gather_request> requests(2);
    requests[0].title_id = games[0].id;
    requests[0].save_ids = {games[0].saves[0], games[0].saves[1]};
    requests[1].title_id = games[1].id;
    requests[1].save_ids = {games[1].saves[0]};
    const std::string zip = text_of(folder / "many.zip");
    std::vector<xbox_saves::save_set> exported;
    check(xbox_save_files::export_zip(source, requests, zip, "/disks/source.qcow2", {}, 1795000000, nullptr, exported,
                                      error) &&
              exported.size() == 2,
          "many: exported: " + error);

    xbox_save_files::import_package package;
    if (!check(xbox_save_files::open_import(zip, 1795000000, package, error) && package.manifest &&
                   package.sets.size() == 2,
               "many: the zip opens as two games: " + error))
        return;
    check(package.sets[0].title_id == games[0].id && package.sets[0].saves.size() == 2 &&
              package.sets[1].title_id == games[1].id && package.sets[1].saves.size() == 1,
          "many: each game's saves");
    check(!package.sets[1].entries.empty() &&
              package.sets[1].entries[0].origin.rfind("Other_ Game (4e4e0002)/UDATA/", 0) == 0,
          "many: the second game's files sit in its folder: " +
              (package.sets[1].entries.empty() ? std::string() : package.sets[1].entries[0].origin));

    std::vector<u8> blank(u64(4) << 20);
    fatx::memory_io blank_io(blank);
    fatx::volume target;
    if (!check(fatx::format(blank_io, 0, blank.size(), options, error) && target.open(blank_io, 0, blank.size(), 512),
               "many: a blank volume: " + error))
        return;
    for (const xbox_saves::save_set &set : package.sets) {
        xbox_saves::apply_result result;
        xbox_save_files::resign_outcome outcome;
        check(xbox_save_files::import_set(target, package, set, xbox_saves::ES_refuse, 1795000000, {}, nullptr, result,
                                          outcome, error) &&
                  result.check.clean(),
              "many: imported " + set.title_id + ": " + error);
    }
    seed = 40;
    for (const game &g : games)
        for (const char *save : g.saves) {
            std::vector<u8> bytes;
            check(target.read(std::string("UDATA/") + g.id + "/" + save + "/game.sav", bytes) &&
                      bytes == noise(3000, ++seed),
                  std::string("many: save ") + save + " came back whole");
        }

    // One game's export keeps its files at the zip's root.
    const std::string one = text_of(folder / "one.zip");
    xbox_saves::save_set single;
    check(xbox_save_files::export_zip(source, requests[1], one, "/disks/source.qcow2", {}, 1795000000, nullptr, single,
                                      error),
          "many: one game exported: " + error);
    xbox_save_files::import_package one_package;
    check(xbox_save_files::open_import(one, 1795000000, one_package, error) && one_package.manifest &&
              one_package.sets.size() == 1 && !one_package.sets[0].entries.empty() &&
              one_package.sets[0].entries[0].origin == one_package.sets[0].entries[0].path,
          "many: one game's files at the root: " + error);
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s DIR\n", argv[0]);
        return 2;
    }
    const fs::path work = fs::absolute(argv[1]); // (a settings file's relative paths are from its own folder)
    std::error_code ignored;
    fs::create_directories(work, ignored);
    finds_eeproms(work);
    new_disk_dashboards();
    refreshes_old_dashboards();
    refuses_held_disks(work);
    imports_for_chosen_eeprom(work, "import", eeprom_with(key_of(5), '5'), key_of(5));
    imports_for_chosen_eeprom(work, "import-1.6", later_eeprom(sealed_1_6_key_7, '7'), key_of(7));
    exports_many_games(work);
    new_identities(work);
    gives_identity(work);
    std::printf("fatx manager: %llu checks, %llu failures\n", static_cast<unsigned long long>(checks),
                static_cast<unsigned long long>(failures));
    return failures ? 1 : 0;
}
