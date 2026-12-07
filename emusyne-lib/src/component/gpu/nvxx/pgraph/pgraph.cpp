#include "pgraph.h"

namespace NVxx {
bool graphics::read(u32 offset, u8 width, u32 &value) {
    if (width != 4) return false;
    if (offset >= 0x900 && offset <= 0x9a8) return memory.read(offset - 0x900, value);
    switch (offset) {
        case 0x750: if (!rdi.index_written) return false; value = rdi.index; return true;
        case 0x754:
            // RDI 17h and CCh: the transform constants, 16 bytes a row, its words w, z, y, x.
            if (rdi.index_written && ((rdi.index >> 16) == 0x17 || (rdi.index >> 16) == 0xcc)) {
                const u32 address = rdi.index & 0x1ffc, row = address >> 4;
                if (row >= transform_constants.size() / 4) return false;
                const u32 word = row * 4 + 3 - (address >> 2 & 3);
                value = transform_constants[word];
                if ((rdi.index >> 16) == 0xcc)
                    for (const bank_word &k : cc_kept)
                        if (k.index == word && transform_constants[word] == k.written) value = k.kept;
                rdi.index = (rdi.index & 0x01ff0000) | ((rdi.index + 4) & 0x1ffc);
                return true;
            }
            return rdi.read(value);
        case 0x144: case 0x148: case 0x14c: case 0x150: case 0x154: case 0x158: case 0x15c:
            return context.read(offset, value);
        case 0x764: value = ffintfc_status; return true;
        // The clear values Kelvin's SET_COLOR_CLEAR_VALUE and SET_ZSTENCIL_CLEAR_VALUE store. The Xbox
        // kernel and nxdk's pbkit pass a trapped NOP's argument through them: the handler reads 1A88h
        // (and pbkit 186Ch too).
        case 0x186c: value = surface.clear_color; return true;
        case 0x1a88: value = surface.clear_zstencil; return true;
        case 0x704: value = trapped_addr; return true;
        case 0x708: value = trapped_data; return true;
        case 0x108: value = nsource; return true;
        case 0x100: value = pending; return true;
        case 0x140: value = enable; return true;
        case 0x700: value = 0; return true;
        case 0x720: value = fifo_access; return true;
        case 0x710:
            value = (regs[0x710 / 4] & 0x888fffffu) | (flip_write & 7) << 20 | (flip_read & 7) << 24 | (flip_modulo & 7) << 28;
            return true;
        case 0x71c: value = 0; return true; // INCREMENT triggers; nothing reads back
        case 0x780: if (!table_written) return false; value = context_table; return true;
        case 0x784: if (!pointer_written) return false; value = context_pointer; return true;
        default:
            if (offset == 0x788) return false; // context transfer command
            if (offset >= 0x160 && offset < 0x200 && !(offset & 3)) {
                value = context_register(context_cache[((offset - 0x160) & 0x1f) / 4], (offset - 0x160) / 0x20);
                return true;
            }
            if (offset == 0x718) {
                value = notify;
                return true;
            }
            if (!control.owns(offset)) {
                if (offset & 3) return false;
                value = regs[offset / 4];
                return true;
            }
            return control.read(offset, value);
    }
}

// A constant word written through RDI 17h: that bank alone (pgraph.h, cc_kept).
bool graphics::rdi_constant_write(u32 value) {
    const u32 address = rdi.index & 0x1ffc, row = address >> 4;
    if (row >= transform_constants.size() / 4) return false;
    const u32 word = row * 4 + 3 - (address >> 2 & 3);
    auto found = std::find_if(cc_kept.begin(), cc_kept.end(), [word](const bank_word &k) { return k.index == word; });
    if (found == cc_kept.end()) cc_kept.push_back({word, transform_constants[word], value});
    else {
        if (transform_constants[word] != found->written) found->kept = transform_constants[word]; // an upload wrote both
        found->written = value;
    }
    transform_constants[word] = value;
    constant_blocks.written = true;
    rdi.index = (rdi.index & 0x01ff0000) | ((rdi.index + 4) & 0x1ffc);
    return true;
}

bool graphics::write(u32 offset, u8 width, u32 value) {
    if (width != 4) return false;
    if (offset >= 0x900 && offset <= 0x9a8) return memory.write(offset - 0x900, value);
    switch (offset) {
        case 0x750: return rdi.select(value);
        case 0x754:
            if (rdi.index_written && (rdi.index >> 16) == 0x17) return rdi_constant_write(value);
            return rdi.write(value);
        case 0x144: case 0x148: case 0x14c: case 0x150: case 0x154: case 0x158: case 0x15c:
            return context.write(offset, value);
        case 0x764: ffintfc_status = value; return true;
        case 0x186c: surface.clear_color = value; return true;
        case 0x1a88: surface.clear_zstencil = value; return true;
        case 0x108: nsource = value; return true; // trap source clear per reference
        case 0x704: trapped_addr = value; return true;
        case 0x708: trapped_data = value; return true;
        case 0x100:
            if (pending & value & interrupt_mask) released = true;
            pending &= ~(value & interrupt_mask);
            return true;
        case 0x140: enable = value & interrupt_mask; return true;
        case 0x780: if (value & ~0xffffu) return false; context_table = value; table_written = true; return true;
        case 0x784: if (value & ~0xffffu) return false; context_pointer = value; pointer_written = true; return true;
        // FIFO access (bit 0): switched back on, PGRAPH takes methods again.
        case 0x720: if (value & ~1u) return false;
            if (value & ~fifo_access & 1) released = true;
            fifo_access = value;
            return true;
        case 0x710:
            regs[0x710 / 4] = value;
            flip_write = (value >> 20) & 7;
            flip_read = (value >> 24) & 7;
            flip_modulo = (value >> 28) & 7;
            released = true;
            return true;
        case 0x71c:
            // Bit 1 advances READ_3D; bit 0 is the 2D counter.
            if (value & 2) {
                flip_read = next_flip(flip_read);
                released = true;
            }
            return true;
        // 788 is a transfer command, not retained "loaded" status.
        default:
            if (offset == 0x788) return false; // context transfer command
            if (offset >= 0x160 && offset < 0x200 && !(offset & 3)) {
                set_context_register(context_cache[((offset - 0x160) & 0x1f) / 4], (offset - 0x160) / 0x20, value);
                return true;
            }
            if (offset == 0x718) {
                notify = value;
                return true;
            }
            if (!control.owns(offset)) {
                if (offset & 3) return false;
                regs[offset / 4] = value;
                return true;
            }
            return control.write(offset, value);
    }
}
}
