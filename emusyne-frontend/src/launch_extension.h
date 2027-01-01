#pragma once
#include <filesystem>
#include <string>

// The extension a file goes by where a machine's slots are asked whether they take it: its own, but for an Xbox 360 title in
// a package (an arcade title, a demo), told by its contents, xbox360_content::TITLE_EXTENSION. Such a file mostly has no
// extension, or a name with a dot in it ("Dr. Mario").
[[nodiscard]] std::string launch_extension(const std::filesystem::path &path);
