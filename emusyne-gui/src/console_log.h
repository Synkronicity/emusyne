#pragma once

#include <string>

namespace console_log {
bool start();
void open(const std::string &folder);
std::string path();
std::string old_path();
std::string contents();
}
