#pragma once
#include <array>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "helpers/fatx/fatx.h"
#include "helpers/fatx/xbox_saves.h"
#include "helpers/int.h"
#include "helpers/qcow2/qcow2_image.h"

struct disc_reader;

// The kernel keeps E:'s FAT and directories in memory while it runs.
namespace xbox_save_files {

struct opened_disk {
    std::string path;
    std::unique_ptr<qcow2::image> image;
    std::unique_ptr<fatx::block_io> io;
    fatx::volume e;
    ~opened_disk();
};
// The image is locked as qemu locks one.
std::unique_ptr<opened_disk> open_disk(const std::string &path, bool writable, std::string &error,
                                       bool *in_use = nullptr);
std::unique_ptr<opened_disk> open_reader(const disc_reader &reader, const std::string &path, std::string &error);
bool close_disk(opened_disk &disk, const disc_reader *reader, std::string &error);
bool same_file(const std::string &a, const std::string &b);

enum disk_holder {
    DH_none,
    DH_machine,
    DH_other_program,
};
std::unique_ptr<opened_disk> open_unheld_disk(const std::string &path, const std::string &machine_disk,
                                              bool writable, disk_holder &holder, std::string &error);

// The console a disk's saves are signed on: the EEPROM's serial number and a print of its HDD key.
std::string console_of_disk(const std::string &disk_path);

// A console with no HDD key signs with another key.
struct signing {
    bool console{};
    bool no_eeprom{};
    xbox_saves::key16 hdd_key{};
    // XboxHDKey as the kernel holds it, which content (xbox_content.h) is signed with; hdd_key is what saves
    // sign with (the EEPROM's bytes in its place when it is zero).
    xbox_saves::key16 kernel_hdd_key{};
    std::function<bool(const std::string &title_id, xbox_saves::key16 &key, std::string &disc)> title_key;
};
signing signing_for_disk(const std::string &disk_path, std::vector<std::string> places);
bool nvram_with_hdd_key(const std::string &nvram_path, const std::string &out_path, const xbox_saves::key16 &key,
                        std::string &error);
bool find_title_key(const std::vector<std::string> &places, const std::string &title_id, xbox_saves::key16 &key,
                    std::string &disc);

// A console's EEPROM: 256 bytes, as xemu keeps it (eeprom.bin), or in the NVRAM file Emusyne keeps beside a
// disk (X.qcow2.nvram: "EMNVRM1\0", the count of bytes kept as a little-endian u64, the EEPROM, the CMOS).
enum eeprom_where {
    EW_none,
    EW_nvram,
    EW_beside_disk,
    EW_xemu_settings,
    EW_chosen,
};
struct console_eeprom {
    eeprom_where where{EW_none};
    std::string path;
    std::array<u8, 256> bytes{};
    std::string xemu_other_disk;
};
bool read_eeprom(const std::string &path, console_eeprom &out, std::string &error);
// xemu keeps its settings in xemu.toml, in its data folder or beside the program. Their [sys.files] eeprom_path
// names its EEPROM (when empty, eeprom.bin in that folder) and hdd_path its hard disk.
console_eeprom find_eeprom(const std::string &disk_path, const std::vector<std::string> &xemu_folders);
// xemu's EEPROM for a disk, as find_eeprom looks for it past the disk's own NVRAM file: eeprom.bin beside the disk,
// else the one xemu.toml names (beside the disk or in xemu's data folders) when it plays this disk or names none.
console_eeprom find_xemu_eeprom(const std::string &disk_path, const std::vector<std::string> &xemu_folders);
std::string console_of(const console_eeprom &eeprom);
signing signing_for(const console_eeprom &eeprom, std::vector<std::string> places);
// The title keys of the games in places, each disc read once (find_title_key reads them all for each title).
std::function<bool(const std::string &, xbox_saves::key16 &, std::string &)> indexed_title_keys(std::vector<std::string> places);

// A disk's saves by the console that signed them: a save a game keeps on its console (non-roamable) verifies with
// one console's key alone. Counted by save, for the games title_key knows (indexed_title_keys).
struct save_key_check {
    u32 ours{};        // verify with this machine's EEPROM
    u32 xemu{};        // verify with xemu's alone
    u32 unverified{};  // no file of the save verifies with any key here: another console's, or unsigned
    u32 titles_without_game{};
    console_eeprom xemu_eeprom; // where: EW_none when xemu's EEPROM was not found
};
bool check_save_keys(const std::string &disk_path, const console_eeprom &ours,
                     const std::function<bool(const std::string &, xbox_saves::key16 &, std::string &)> &title_key,
                     const std::vector<std::string> &xemu_folders, save_key_check &out, std::string &error);
// The disk's C:\xboxdash.xbe is xemu's placeholder (XBOX::xemu_placeholder_dashboard); replacing it with the stand-in.
bool xemu_placeholder_on_disk(const std::string &disk_path);
bool replace_xemu_placeholder_on_disk(const std::string &disk_path, std::string &error);
// The disk's NVRAM file with this EEPROM: its other bytes (the CMOS) kept when there is one.
bool nvram_with_eeprom(const std::string &disk_path, const std::array<u8, 256> &eeprom, std::string &error);

// A new machine's NVRAM file beside its disk, its EEPROM with a console identity of its own
// (XBOX::new_console_eeprom). One already there is kept.
bool new_machine_nvram(const std::string &disk_path, std::string &error);
// The EEPROM has the identity every Emusyne Xbox once shared (XBOX::eeprom_identity_shared).
bool identity_shared(const std::array<u8, 256> &eeprom);
// The same, of the EEPROM in the disk's NVRAM file; false when it has none.
bool identity_shared_of_disk(const std::string &disk_path);
// The serial number at 34h.
std::string serial_of(const std::array<u8, 256> &eeprom);

enum resign_state {
    RS_same_console,
    RS_not_needed,
    RS_resigned,
    RS_no_layout,
    RS_no_disc,
    RS_console_unknown,
    RS_no_eeprom,
};
struct resign_outcome {
    resign_state state{RS_same_console};
    u32 files{};
    std::vector<std::string> unmatched;
    bool console_looked{};
    std::string disc;
    std::string title;
};
std::string resign_text(const resign_outcome &outcome);

// FATX keeps local time.
u32 fatx_time_of(std::time_t seconds);
std::time_t time_of_fatx(u32 stamp);

std::string export_folder(const std::string &saves_dir);
std::string archive_folder(const std::string &saves_dir);
std::string export_path(const std::string &folder, const xbox_saves::save_set &set);

bool export_zip(fatx::volume &e, const xbox_saves::gather_request &request, const std::string &zip_path,
                const std::string &source, const std::string &console, std::time_t now, const signing *keys,
                xbox_saves::save_set &out, std::string &error);
// Several games' saves in one .zip: each game's in a folder named for it, with its own manifest (one game's sit at
// the root, as above). open_import reads every game's.
bool export_zip(fatx::volume &e, const std::vector<xbox_saves::gather_request> &requests, const std::string &zip_path,
                const std::string &source, const std::string &console, std::time_t now, const signing *keys,
                std::vector<xbox_saves::save_set> &out, std::string &error);

struct import_package {
    import_package();
    ~import_package();
    import_package(const import_package &) = delete;
    import_package &operator=(const import_package &) = delete;
    std::string path;
    std::vector<xbox_saves::save_set> sets;
    bool manifest{};
    std::map<std::string, std::vector<u8>> held;
    bool read(const xbox_saves::set_entry &entry, std::vector<u8> &bytes, std::string &error);
    struct ZIP;
    std::unique_ptr<ZIP> zip;
};
bool open_import(const std::string &path, std::time_t now, import_package &out, std::string &error);
bool open_disk_import(const std::string &disk_path, const std::string &source_console, std::time_t now,
                      const signing *source_keys, import_package &out, std::string &error);
bool import_set(fatx::volume &e, import_package &package, const xbox_saves::save_set &set,
                xbox_saves::existing_saves mode, std::time_t now, const std::string &disk_console, const signing *keys,
                xbox_saves::apply_result &result, resign_outcome &outcome, std::string &error);
bool other_console(const xbox_saves::save_set &set, const std::string &disk_console);

struct backup_result {
    u32 versions{};
    u32 written{};
    std::vector<std::string> manifests;
};
bool archive_backup(fatx::volume &e, const std::string &folder, const std::string &source, const std::string &console,
                    std::time_t now, const std::string &reason, const signing *keys, backup_result &result,
                    std::string &error);

struct archived_version {
    std::string manifest;
    xbox_saves::save_set set;
};
bool archive_list(const std::string &folder, std::vector<archived_version> &out, std::string &error);
bool archive_restore(fatx::volume &e, const std::string &folder, const std::string &manifest,
                     xbox_saves::existing_saves mode, std::time_t now, const std::string &disk_console,
                     const signing *keys, xbox_saves::apply_result &result, resign_outcome &outcome,
                     std::string &error);
bool archive_delete(const std::string &folder, const std::string &manifest, std::string &error);

struct identity_change {
    std::vector<std::string> no_disc; // games with saves or title data whose disc was not found
    u32 games{}; // games whose saves or title data were signed again
    u32 files{}; // files signed again, of saves (UDATA) and title data (TDATA)
    std::string serial; // the new serial number
    std::string old_nvram; // where the old NVRAM file is kept
    backup_result backup;
};
// The disk's console (the EEPROM in its NVRAM file) given an identity of its own (XBOX::random_console_identity),
// and the files on E: signed for the old console, saves and title data, signed again for the new one, as an import
// re-signs them. They go to the archive first, and the old NVRAM file is kept beside the disk (X.qcow2.nvram.old).
// The files of a game whose disc title_key does not find cannot be checked for the console's signatures: unless
// missing_discs_ok, nothing changes and those games are named in out.no_disc (error left empty).
bool give_console_identity(fatx::volume &e, const std::string &disk_path,
                           const std::function<bool(const std::string &, xbox_saves::key16 &, std::string &)> &title_key,
                           const std::string &archive, std::time_t now, bool missing_discs_ok, identity_change &out,
                           std::string &error);

} // namespace xbox_save_files
