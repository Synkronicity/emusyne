#include <algorithm>
#include <vector>

#include "component/misc/ata/bus_master.h"

namespace ATA {

u8 bus_master::read8(u32 offset) const {
    switch (offset & 7) {
        case 0: return command;
        case 2: return status;
        case 4: case 5: case 6: case 7: return static_cast<u8>(table >> (8 * ((offset & 7) - 4)));
        default: return 0;
    }
}

void bus_master::write8(u32 offset, u8 value) {
    switch (offset & 7) {
        case 0: {
            const bool start = (value & 1) && !(command & 1);
            command = value & 9;
            if (!(value & 1)) status &= ~1u;
            else if (start) status |= 1;
            return;
        }
        // Error and interrupt clear where 1 is written; the two drive bits are kept.
        case 2: status = static_cast<u8>((status & ~(value & 6) & ~0x60u) | (value & 0x60)); return;
        case 4: case 5: case 6: case 7: {
            const u32 shift = 8 * ((offset & 7) - 4);
            table = ((table & ~(0xffu << shift)) | (static_cast<u32>(value) << shift)) & ~3u;
            return;
        }
        default: return;
    }
}

bus_master::outcome bus_master::transfer(core &drive, const memory &mem) {
    if (!(status & 1) || !(command & 1) || !drive.dma_pending) return outcome::idle;
    const auto fail = [&] {
        status = static_cast<u8>((status & ~1u) | 2);
        return outcome::error;
    };
    if (static_cast<bool>(command & 8) != drive.dma_to_host) return fail();
    struct region { u32 address, count; };
    std::vector<region> regions;
    size_t remaining = drive.dma_data.size() - drive.dma_position;
    u32 entry = table;
    bool end = false;
    while (remaining) {
        u8 prd[8];
        if ((entry & 0xffff) > 0xfff8 || !mem.read(mem.context, entry, prd, 8)) return fail();
        const auto le32 = [&](u32 at) {
            return static_cast<u32>(prd[at]) | (static_cast<u32>(prd[at + 1]) << 8) |
                   (static_cast<u32>(prd[at + 2]) << 16) | (static_cast<u32>(prd[at + 3]) << 24);
        };
        const u32 address = le32(0), descriptor = le32(4);
        const u32 length = (descriptor & 0xfffe) ? descriptor & 0xfffe : 0x10000;
        if ((address & 1) || (descriptor & 0x7fff0001) || (address & 0xffff) + length > 0x10000) return fail();
        const u32 count = static_cast<u32>(std::min<size_t>(length, remaining));
        regions.push_back({address, count});
        remaining -= count;
        end = (descriptor >> 31) && count == length;
        if (end || !remaining) break;
        entry += 8;
    }
    for (const region &r : regions) {
        u8 *data = drive.dma_data.data() + drive.dma_position;
        const bool ok = drive.dma_to_host ? mem.write(mem.context, r.address, data, r.count)
                                          : mem.read(mem.context, r.address, data, r.count);
        if (!ok) return fail();
        drive.dma_position += r.count;
    }
    // The table ended where the data did: the engine stops. A short table leaves the drive asking for
    // the rest; a long one leaves the engine active until software stops it.
    if (end) status &= ~1u;
    drive.finish_dma();
    return outcome::moved;
}

} // namespace ATA
