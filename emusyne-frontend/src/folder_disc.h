#pragma once
#include <filesystem>
#include <memory>
#include <string>

#include "disc_image.h"

// A game's files in a folder, as the disc they came from: an XDVDFS volume, the file system of Xbox and Xbox 360 game discs,
// laid out for them in memory, the files read from where they are. Nothing is copied or changed. The folder is read once: what
// is added to it later is not on the disc.
std::unique_ptr<disc_image> open_folder_disc(const std::filesystem::path &folder, std::string &error);
// The folder of a game's files, by what was picked: the folder itself, or the program in it (default.xex, default.xbe).
// Empty where it is neither.
std::filesystem::path game_files_folder(const std::filesystem::path &picked);
