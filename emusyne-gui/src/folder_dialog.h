#pragma once

// Asks the user for a folder. Returns its UTF-8 path, or nullptr if they cancel. The string stays valid until the
// next call. On Windows this is the Explorer-style folder picker; elsewhere it is tinyfiledialogs'.
const char *select_folder_dialog(const char *title, const char *start_path);
