#pragma once
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "helpers/fatx/xbox_saves.h"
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
    std::string blocked; // why the disk cannot be read now; empty when it can
    std::string message; // the last action's outcome, in plain words
    bool failed{}; // it failed
    bool listed{}; // titles is the disk's
    // An import waiting for an answer: the disk has some of its saves already.
    std::unique_ptr<xbox_save_files::import_package> pending;
    std::string pending_manifest;
    std::vector<std::string> pending_names; // those saves, by name
    bool confirm_wanted{};
    std::vector<xbox_save_files::archived_version> versions;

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
    // A .zip or a folder of saves into the disk: at once when none of its saves are there, else
    // confirm_wanted is set and answer() finishes it.
    void import(imgui_emusyne_app &app, const std::string &path);
    // Replace or keep both; ES_refuse cancels the import.
    void answer(imgui_emusyne_app &app, xbox_saves::existing_saves mode);
    // A save deleted from the disk.
    bool remove(imgui_emusyne_app &app, const std::string &title_id, const std::string &save_id);
    void back_up(imgui_emusyne_app &app);
    bool list_versions(imgui_emusyne_app &app);
    void restore(imgui_emusyne_app &app, const xbox_save_files::archived_version &version);
    [[nodiscard]] std::string archive_folder(imgui_emusyne_app &app) const;
    // A game's or a save's icon as a texture, made the first time it is shown since the list was read; null
    // when it has none.
    my_texture *title_icon(imgui_emusyne_app &app, const xbox_saves::title_info &title);
    my_texture *save_icon(imgui_emusyne_app &app, const xbox_saves::title_info &title, const xbox_saves::save_info &save);
    static std::vector<std::string> xemu_folders();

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
