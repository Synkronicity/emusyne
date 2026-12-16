#pragma once
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "helpers/fatx/xbox_saves.h"
#include "helpers/fatx/xbox_soundtracks.h"
#include "my_texture.h"
#include "xbox_save_files.h"

struct imgui_emusyne_app;

// The Xbox's game saves as the full GUI's Saves window and the console interface's Game saves page show them:
// the saves on the Xbox's hard disk, by game, exported to a .zip, imported from one (or from a folder), and
// deleted. The Xbox keeps its disk's file system in memory while it runs, so the disk is read and written
// only while the machine is off: through the machine's own reader when it is loaded, else from its file.
struct xbox_saves_page {
    explicit xbox_saves_page(bool manager = false) : manager(manager) {}
    const bool manager;
    std::string disk; // the disk listed
    std::string console; // its console print (xbox_save_files::console_of_disk)
    std::string picked;
    xbox_save_files::console_eeprom eeprom;
    std::string chosen_eeprom;
    std::vector<xbox_saves::title_info> titles;
    // The EEPROM in the disk's NVRAM file has the identity every Emusyne Xbox once shared, which Insignia refuses.
    bool identity_shared{};
    // Asked (from Settings or the Insignia notice) to give the console its own identity: confirmed once listed.
    bool identity_wanted{};
    // The last try stopped to ask: these games' discs were not found.
    std::vector<std::string> identity_no_disc;
    std::string blocked; // why the disk cannot be read now; empty when it can
    std::string message; // the last action's outcome, in plain words
    bool failed{}; // it failed
    bool listed{}; // titles is the disk's
    // An import waiting for an answer: the disk has some of its saves already.
    std::vector<std::unique_ptr<xbox_save_files::import_package>> pending;
    std::string pending_manifest;
    std::vector<std::string> pending_names; // those saves, by name
    bool confirm_wanted{};
    std::vector<xbox_save_files::archived_version> versions;
    // The saves chosen for an export or a delete of many at once, as (title, save) IDs.
    std::set<std::pair<std::string, std::string>> selected;

    // Lists the disk's saves again (or says why it cannot).
    void refresh(imgui_emusyne_app &app);
    void open_disk_file(imgui_emusyne_app &app, const std::string &path);
    void choose_eeprom(imgui_emusyne_app &app, const std::string &path);
    // The folder exports go to by default, and where one would go.
    [[nodiscard]] std::string export_folder(imgui_emusyne_app &app) const;
    [[nodiscard]] std::string export_path(imgui_emusyne_app &app, const std::string &title_id,
                                          const std::string &save_id) const;
    // A save (or all of a title's, save_id empty) to a .zip at zip_path, with the title's data when asked.
    bool export_saves(imgui_emusyne_app &app, const std::string &title_id, const std::string &save_id,
                      bool title_data, const std::string &zip_path);
    // The selected saves to one .zip, each game's in a folder of its own when there are several games.
    bool export_selected(imgui_emusyne_app &app, bool title_data, const std::string &zip_path);
    // Where an export of the selected saves goes by default.
    [[nodiscard]] std::string selected_export_path(imgui_emusyne_app &app) const;
    // .zip files or folders of saves into the disk: at once when none of their saves are there, else
    // confirm_wanted is set and answer() finishes it (one answer for them all).
    void import(imgui_emusyne_app &app, const std::string &path);
    void import(imgui_emusyne_app &app, const std::vector<std::string> &paths);
    // Replace or keep both; ES_refuse cancels the import.
    void answer(imgui_emusyne_app &app, xbox_saves::existing_saves mode);
    // A save deleted from the disk.
    bool remove(imgui_emusyne_app &app, const std::string &title_id, const std::string &save_id);
    // Saves deleted from the disk, as (title, save) IDs.
    bool remove(imgui_emusyne_app &app, const std::vector<std::pair<std::string, std::string>> &saves);
    // The selected saves, in the list's order, and how many games they are of.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> selected_saves() const;
    [[nodiscard]] size_t selected_games() const;
    [[nodiscard]] bool is_selected(const std::string &title_id, const std::string &save_id) const;
    void select(const std::string &title_id, const std::string &save_id, bool on);
    // Every save on the disk, or none.
    void select_all(bool on);
    void back_up(imgui_emusyne_app &app);
    // The disk's custom soundtracks (E:\TDATA\FFFE0000\MUSIC, as the dashboard's Music lists them), read with the saves.
    xbox_soundtracks::database soundtracks;
    std::string pending_soundtrack_name;
    // A soundtrack made of WMA files (WMA 1 or 2, as the games play), named name; WMA files only, so other music
    // goes through the dashboard's own Copy from an audio CD.
    bool import_soundtrack(imgui_emusyne_app &app, const std::string &name, const std::vector<std::string> &files);
    // A soundtrack's songs to a folder, as "01 Name.wma".
    bool export_soundtrack(imgui_emusyne_app &app, u32 id, const std::string &folder);
    bool remove_soundtrack(imgui_emusyne_app &app, u32 id);
    // The console given its own serial number and HDD key, its saves signed again for it
    // (xbox_save_files::give_console_identity). Stops to ask, filling identity_no_disc, unless missing_discs_ok.
    void give_identity(imgui_emusyne_app &app, bool missing_discs_ok);
    bool list_versions(imgui_emusyne_app &app);
    void restore(imgui_emusyne_app &app, const xbox_save_files::archived_version &version);
    [[nodiscard]] std::string archive_folder(imgui_emusyne_app &app) const;
    // A game's or a save's icon as a texture, made the first time it is shown since the list was read; null
    // when it has none.
    my_texture *title_icon(imgui_emusyne_app &app, const xbox_saves::title_info &title);
    my_texture *save_icon(imgui_emusyne_app &app, const xbox_saves::title_info &title, const xbox_saves::save_info &save);
    static std::vector<std::string> xemu_folders();
    // Where the Xbox games are (their discs give title keys): the recent games and their folders, the games folder.
    static std::vector<std::string> game_places(imgui_emusyne_app &app);

    // The Game Content tab reaches the disk as the saves do.
    friend struct xbox_content_page;

private:
    // The disk opened for the saves code, or null with blocked or message set.
    std::unique_ptr<xbox_save_files::opened_disk> open(imgui_emusyne_app &app, bool writable,
                                                       std::shared_ptr<void> &owner, disc_reader &reader);
    bool finish(xbox_save_files::opened_disk &disk, const disc_reader &reader);
    xbox_save_files::signing keys(imgui_emusyne_app &app) const;
    void write_version(imgui_emusyne_app &app, const std::string &manifest, xbox_saves::existing_saves mode);
    void say(std::string text, bool error);
    my_texture *icon_texture(imgui_emusyne_app &app, const std::string &key, const xbox_saves::icon &image);
    std::map<std::string, std::unique_ptr<my_texture>> textures; // by "t:<title>" and "s:<title>/<save>"
    u32 list_generation{};
    u32 texture_generation{};
};
