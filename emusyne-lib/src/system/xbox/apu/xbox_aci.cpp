#include "xbox_aci.h"
#include "../xbox_bus.h"

namespace XBOX::ACI {
i32 core::stream_at(u32 offset) const {
    switch (offset & ~15u) {
        case 0x100: return pcm_in;
        case 0x110: return pcm_out;
        case 0x120: return mic_in;
        case 0x170: return spdif_out;
        default: return -1;
    }
}

u32 core::interrupt_summary() const {
    return (streams[pcm_in].irq() ? 0x20 : 0) | (streams[pcm_out].irq() ? 0x40 : 0) |
        (streams[mic_in].irq() ? 0x80 : 0) | (streams[spdif_out].irq() ? 0x10 : 0);
}

bool core::irq(bool spdif_enabled) const {
    const u32 pending = interrupt_summary();
    return (pending & 0xe0) || (spdif_enabled && (pending & 0x10));
}

bool core::read(u32 offset, u8 width, u32 &value) {
    if (offset == 0x17c && width == 4 && setup_17c_written) {
        value = setup_17c;
        return true;
    }
    if (offset < 0x80) return link.read_codec(offset, width, value, codec);
    if (offset >= 0x12c && offset <= 0x134) return link.read(offset - 0x100, width, interrupt_summary(), value);
    const i32 stream = stream_at(offset);
    return stream >= 0 && streams[stream].read(offset & 15, width, value);
}

bool core::write(u32 offset, u8 width, u32 value) {
    if (offset == 0x17c) {
        if (width != 4 || (streams[spdif_out].control & 1)) return false;
        setup_17c = value;
        setup_17c_written = true;
        return true;
    }
    if (offset < 0x80) return link.write_codec(offset, width, value, codec);
    if (offset >= 0x12c && offset <= 0x134) return link.write(offset - 0x100, width, value, codec);
    const i32 stream = stream_at(offset);
    const u32 lane = offset & 15;
    if ((stream == pcm_in || stream == mic_in) && lane <= 11 && lane + width > 11 && ((value >> ((11 - lane) * 8)) & 1)) return false;
    if (stream < 0 || !streams[stream].write(lane, width, value)) return false;
    if (lane <= 11 && lane + width > 11 && ((value >> ((11 - lane) * 8)) & 2)) {
        const u64 ticks = outputs[stream].ticks;
        outputs[stream] = {};
        outputs[stream].ticks = ticks;
    }
    return true;
}
}

namespace XBOX {
bool core::aci_memory_offset(u32 address, u32 width, u32 &offset) const {
    const u32 base = aci_pci.bars[2];
    if (!(aci_pci.command & 2) || !base || !width || address < base) return false;
    offset = address - base;
    return offset < 0x1000 && width <= 0x1000 - offset;
}

bool core::aci_io_offset(u16 port, u32 width, u32 &offset) const {
    if (!(aci_pci.command & 1) || !width) return false;
    for (u8 n = 0; n < 2; ++n) {
        const u32 base = aci_pci.bars[n] & ~1u, size = n == 0 ? 0x100 : 0x80;
        if (base && port >= base && static_cast<u32>(port) - base < size && width <= size - (static_cast<u32>(port) - base)) {
            offset = static_cast<u32>(port) - base + (n == 1 ? 0x100 : 0);
            return true;
        }
    }
    return false;
}

void core::update_aci_irq() {
    lpc.set_device_irq(irq_source::aci, aci.irq(aci_pci.control4c & AUDIO::aci_pci_config::spdif_irq_enable));
}
}
