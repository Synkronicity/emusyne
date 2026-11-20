#pragma once
#include <string>

namespace emusyne::build {
const char *product_name();
const char *product_id();
const char *product_version();
const char *engine_version();
const char *engine_commit();
const char *cores();
std::string version_line();
std::string core_versions();
}
