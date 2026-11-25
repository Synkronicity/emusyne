#pragma once
#include "helpers/buf.h"
#include <string>

// On Android the system swaps an app's copy out; its file cache it drops. A mapped view faults its
// pages in one by one, each a seek on a hard drive.
bool raw_disc_attach(multi_file_set *mfs, const char *path, u64 offset, u64 size, const char *what);
// For tests: in place of the machine's spare memory.
extern u64 (*raw_disc_spare_memory)();
bool qcow2_disk_attach(multi_file_set *mfs, const char *path, const char *what, bool session_only,
                       std::string &note, std::string &error);
bool qcow2_disk_in_place(const disc_reader &reader);
