#pragma once
#include "helpers/int.h"

namespace coherence {
struct board {
    void *context{};
    u8 *(*memory)(void *){};
    u8 *(*host_memory)(void *){};
    void (*pending_published)(void *){};
};
}
