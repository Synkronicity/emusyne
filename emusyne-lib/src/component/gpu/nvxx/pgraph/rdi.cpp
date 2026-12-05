#include "rdi.h"
#include "helpers/report_unmodelled.h"

namespace NVxx {
bool graphics_rdi::select(u32 value) {
    if (value & ~0x01ff1ffcu) return false;
    index = value;
    index_written = true;
    return true;
}

i32 graphics_rdi::memory_offset() const {
    if (!index_written || (index >> 16) != 0xea) return -1;
    const u32 address = index & 0x1ffc;
    if (address >= 0x10 && address < 0x30) return static_cast<i32>((address - 0x10) * 4);
    if (address >= 0x30 && address < 0x50) return static_cast<i32>((address - 0x30) * 4 + 4);
    if (address >= 0x50 && address < 0x70) return static_cast<i32>((address - 0x50) * 4 + 8);
    if (address >= 0x90 && address < 0xb0) return static_cast<i32>(address - 0x10);
    switch (address) {
        case 0: return 0xa4;
        case 4: return 0xa8;
        case 0xc: return 0xa0;
        default: return -1;
    }
}

bool graphics_rdi::read(u32 &value) {
    if (!index_written) return false;
    const u32 select = index >> 16;
    if (select == 0xea && (index & 0x1ffc) >= 0xb0 && (index & 0x1ffc) < 0x110) {
        value = memory_tail[((index & 0x1ffc) - 0xb0) / 4];
        advance();
        return true;
    }
    if (select == 0xea) {
        const i32 offset = memory_offset();
        if (offset < 0 || !memory.read(static_cast<u32>(offset), value)) return false;
        advance();
        return true;
    }
    // Context RAMSELs 0xdf/0xe0: trap context save
    if (select == 0xdf || select == 0xe0) {
        advance();
        value = 0;
        return true;
    }
    return false;
}

bool graphics_rdi::write(u32 value) {
    if (!index_written) return false;
    const u32 select = index >> 16;
    if (select == 0xea && (index & 0x1ffc) >= 0xb0 && (index & 0x1ffc) < 0x110) {
        memory_tail[((index & 0x1ffc) - 0xb0) / 4] = value;
        advance();
        return true;
    }
    if (select == 0xea) {
        const i32 offset = memory_offset();
        if (offset < 0 || !memory.write(static_cast<u32>(offset), value)) return false;
        advance();
        return true;
    }
    if (select == 0xdf || select == 0xe0) {
        advance();
        return true;
    }
    // 3Dh: the Xbox kernel's and nxdk's context-switch handlers clear words 0-0Eh before loading a 3D context. Its
    // function is unknown; zeros there are taken and nothing else.
    if (select == 0x3d && !value && (index & 0x1ffc) < 0x3c) {
        report_unmodelled("NV2A", "PGRAPH RDI select 3Dh cleared by the context-switch handler (function unknown)");
        advance();
        return true;
    }
    return false;
}
}
