#include "context_switch.h"
#include "../nvxx.h"
#include "../regs.h"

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
    load_graphics_context(channel);
    context_channel = channel;
}

void core::load_graphics_context(u32 channel) {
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

bool core::graphics_context_ready(u32 channel) {
    if (model.driver_switches_contexts) return false;
    switch_graphics_channel(channel);
    return true;
}

// CONTEXT_SWITCH: PGRAPH stops on the method with TRAPPED_ADDR naming its channel, subchannel and method, and sets
// FFINTFC_ST2's CHSWITCH and FIFOHOLD (bits 28, 29), which the handler clears once it has loaded the context.
void core::request_graphics_context(u32 channel, u32 subchannel, u32 method, u32 parameter) {
    pgraph.trapped_addr = (channel << 20) | ((subchannel & 7) << 16) | (method & 0x1fff);
    pgraph.trapped_data = parameter;
    pgraph.ffintfc_status |= 0x30000000u;
    pgraph.pending |= graphics::intr_context_switch;
}

// The channel PGRAPH takes methods for: CTX_USER bits 28:24, while CTX_CONTROL's CHID_VALID (bit 16) is set. Naming a
// channel moves no state: only a load does.
void core::graphics_context_registers_changed() {
    context_channel = (pgraph.context.control & 0x10000u) ? (pgraph.context.user >> 24) & 0x1f : no_graphics_channel;
}

// CHANNEL_CTX_STATUS (788h) on the image CHANNEL_CTX_POINTER (784h) names: 2 saves PGRAPH's context to it, 1 loads it.
// Word 0 of an image is CTX_USER; its bit 0 marks a 3D context, whose vertex constants (both RDI banks, 17h and CCh) are
// the image's 192 rows at 231Ch, each as RDI reads it (w, z, y, x). A load sets CTX_USER from word 0, and a 3D one the
// constants from the rows; a load of a context whose bit 0 is clear leaves the constants (console, probe v36). A save
// writes CTX_USER, and a 3D one's constants. The handler names the channel in CTX_USER before it loads and again after.
bool core::graphics_context_transfer(u32 value) {
    static constexpr u32 rows_at = 0x231c;
    const u32 rows = static_cast<u32>(pgraph.transform_constants.size() / 4);
    if ((value != 1 && value != 2) || !pgraph.pointer_written) return false;
    const u32 image = pgraph.context_offset();
    if (image + rows_at + rows * 16 > regs::instance_bytes) return false;
    auto &constants = pgraph.transform_constants;
    // The handler names the channel in CTX_USER before it saves or loads (and again after a load). Kelvin state other
    // than the constants is kept here per channel: saved with the image, and brought back by a load.
    const u32 channel = (pgraph.context.user >> 24) & 0x1f;
    if (value == 2) {
        graphics_channel = channel;
        save_graphics_context();
        const u32 user = pgraph.context.user;
        instance_write_dword(image, user);
        if (user & 1)
            for (u32 r = 0; r < rows; ++r)
                for (u32 j = 0; j < 4; ++j) instance_write_dword(image + rows_at + r * 16 + j * 4, constants[r * 4 + 3 - j]);
        return true;
    }
    const auto live = constants; // the constants come from the image alone, or stay
    load_graphics_context(channel);
    constants = live;
    const u32 user = instance_dword(image);
    if (user & 1) {
        for (u32 r = 0; r < rows; ++r)
            for (u32 j = 0; j < 4; ++j) constants[r * 4 + 3 - j] = instance_dword(image + rows_at + r * 16 + j * 4);
        pgraph.constant_blocks.written = true;
        pgraph.cc_kept.clear(); // both banks
        ++draw_state_serial;
    }
    pgraph.context.user = user;
    graphics_context_registers_changed();
    return true;
}
}
