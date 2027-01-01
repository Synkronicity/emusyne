#include "launch_extension.h"

#include "helpers/fatx/xbox360_content.h"
#include "xbox360_game_content.h"

std::string launch_extension(const std::filesystem::path &path) {
    xbox360_game_content::title_package title;
    return xbox360_game_content::read_title_package(path.string(), title) ? std::string(xbox360_content::TITLE_EXTENSION)
                                                                         : path.extension().string();
}
