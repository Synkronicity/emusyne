#pragma once

#include "../int.h"

#define DBGLOG_FILE_CAP_BYTES (512ull * 1024ull * 1024ull)

void dbglog_file_set_dir(const char *dir);

bool dbglog_file_set_enabled(bool on);
bool dbglog_file_enabled();

u64 dbglog_file_bytes();

bool dbglog_file_hit_cap();

const char *dbglog_file_path();

void dbglog_file_flush();
