#include "context_switch.h"
#include "../nvxx.h"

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

void core::save_graphics_context() {
    if (graphics_channel >= channel_contexts.size()) return;
    auto &saved = channel_contexts[graphics_channel];
    saved.bindings = pgraph.context_cache;
    saved.software_bound = software_bound;
#define NVXX_KELVIN_SAVE(name) saved.kelvin.name=pgraph.name;
    NVXX_KELVIN_CONTEXT(NVXX_KELVIN_SAVE)
#undef NVXX_KELVIN_SAVE
}

void core::switch_graphics_channel(u32 channel) {
    save_graphics_context();
    const auto &saved = channel_contexts[channel];
    pgraph.context_cache = saved.bindings;
    software_bound = saved.software_bound;
#define NVXX_KELVIN_LOAD(name) pgraph.name=saved.kelvin.name;
    NVXX_KELVIN_CONTEXT(NVXX_KELVIN_LOAD)
#undef NVXX_KELVIN_LOAD
    pgraph.program_blocks.written = pgraph.constant_blocks.written = pgraph.fixed_blocks.written = true;
    ++draw_state_serial;
    graphics_channel = channel;
}
}
