#pragma once
#include <vector>

#include "helpers/int.h"

struct disk_piece {
    u64 offset{};
    std::vector<u8> bytes;
};
