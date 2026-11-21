#include "context_switch.h"

namespace NVxx {
bool graphics_context::read(u32 offset, u32 &value) const {
    switch (offset) {
        case 0x144: value = control; return true;
        case 0x148: value = user; return true;
        case 0x14c: case 0x150: case 0x154: case 0x158: case 0x15c: value = object[(offset - 0x14c) / 4]; return true;
        default: return false;
    }
}

bool graphics_context::write(u32 offset, u32 value) {
    switch (offset) {
        case 0x144: control = value; return true;
        case 0x148: user = value; return true;
        case 0x14c: case 0x150: case 0x154: case 0x158: case 0x15c: object[(offset - 0x14c) / 4] = value; return true;
        default: return false;
    }
}
}