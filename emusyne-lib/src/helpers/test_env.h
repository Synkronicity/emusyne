#pragma once

#include <cstdlib>

#include "emusyne_build_config.h"

inline const char *test_env(const char *name) {
#if EMUSYNE_TEST_ENV
    return std::getenv(name);
#else
    return nullptr;
#endif
}
