#pragma once
#include "helpers/buf.h"
#include <string>

// On Android the system swaps an app's copy out; its file cache it drops. A mapped view faults its
// pages in one by one, each a seek on a hard drive.
bool raw_disc_attach(multi_file_set *mfs, const char *path, u64 offset, u64 size, const char *what);
// For tests: in place of the machine's spare memory.
extern u64 (*raw_disc_spare_memory)();
// For tests: called before a step of the load (which waits for the machine to be quiet only if it returns true) and
// after its read, before a write-back's writes, and before a queued write's way into the image (which fails if it
// returns false).
enum qcow2_disk_steps {
    DS_load,
    DS_loaded,
    DS_write,
    DS_write_back,
};
extern bool (*qcow2_disk_before)(qcow2_disk_steps step);
bool qcow2_disk_attach(multi_file_set *mfs, const char *path, const char *what, bool session_only,
                       std::string &note, std::string &error);
bool qcow2_disk_in_place(const disc_reader &reader);
// The machine's writes to such a disk from `from` on: how many since it was first asked about that place, and how long ago the last
// was. From any thread. Nothing (no writes) for another reader.
struct disk_writes {
    u64 count{};
    f64 quiet_seconds{};
};
disk_writes qcow2_disk_writes(const disc_reader &reader, u64 from);
// Every disk open and written in place, whole on the host's disk as this returns: what the machine wrote until now, the image's
// tables, a flush of its file. From any thread, the machine running or not: the app is told to end.
struct disks_saved {
    u32 disks{}, failed{};
};
disks_saved save_open_disks();
