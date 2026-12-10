#pragma once

#include <string>

namespace console_log {
bool start();
void open(const std::string &folder);
// The process is about to end (a crash, an allocation that failed): what the log holds goes to its file first.
void flush_before_end();
std::string path();
std::string old_path();
std::string contents();
}
