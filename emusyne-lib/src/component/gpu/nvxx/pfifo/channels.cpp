#include "../nvxx.h"
#include "../regs.h"
#include <bit>

namespace NVxx {
// USER exposes each DMA channel's PUT, GET and REF. The loaded channel answers from CACHE1;
// another channel in DMA mode answers from its RAMFC entry. A write to one is how software
// hands PFIFO new work, and with reassignment enabled PFIFO switches to that channel for it,
// once CACHE1 is free to change channels: until then the write waits in RAMFC.
bool core::user_read(u32 offset, u8 width, u32 &value) {
    if (width != 4 || (offset & 3)) return false;
    const u32 channel = offset >> 16;
    const auto &f = pfifo.cache;
    if (!(f.channel_mode & (1u << channel))) return false;
    if (channel != (f.push1 & 0x1f)) {
        if (!(pfifo.configured & 2)) return false;
        const u32 entry = ramfc_entry(channel);
        switch (offset & 0xffff) {
            case regs::USER_DMA_PUT: value = instance_dword(entry + 0x00); return true;
            case regs::USER_DMA_GET: value = instance_dword(entry + 0x04); return true;
            case regs::USER_REF: value = instance_dword(entry + 0x08); return true;
            default: return false;
        }
    }
    switch (offset & 0xffff) {
        case regs::USER_DMA_PUT: value = f.dma_put; return true;
        case regs::USER_DMA_GET: guard_ring_lap(f.dma_put, false); value = told_get(); return true;
        case regs::USER_REF: value = f.ref; return true;
        default: return false;
    }
}

bool core::user_write(u32 offset, u8 width, u32 value) {
    if (width != 4 || (offset & 3)) return false;
    const u32 channel = offset >> 16;
    auto &f = pfifo.cache;
    if (!(f.channel_mode & (1u << channel))) return false;
    if (channel != (f.push1 & 0x1f) && (cache1_busy() || !switch_channel(channel))) {
        if (!(pfifo.configured & 2)) return false;
        const u32 entry = ramfc_entry(channel);
        switch (offset & 0xffff) {
            case regs::USER_DMA_PUT:
                instance_write_dword(entry + 0x00, value & 0x1ffffffcu);
                pfifo.requested |= 1u << channel;
                return true;
            case regs::USER_DMA_GET: instance_write_dword(entry + 0x04, value & 0x1ffffffcu); return true;
            case regs::USER_REF: instance_write_dword(entry + 0x08, value); return true;
            default: return false;
        }
    }
    switch (offset & 0xffff) {
        case regs::USER_DMA_PUT: guard_ring_lap(value & 0x1ffffffcu, true); return f.write(0x1240, value);
        case regs::USER_DMA_GET: new_push_ring(value & 0x1ffffffcu); return f.write(0x1244, value);
        case regs::USER_REF: return f.write(0x1248, value);
        default: return false;
    }
}

// RAMFC holds each channel's CACHE1 context: 64-byte entries when bit 16 of the RAMFC register
// is set (the NV17-style layout, which adds acquire, semaphore and subroutine state), 32-byte
// ones otherwise. The instance and the DMA dword count share the fourth word.
u32 core::ramfc_entry(u32 channel) const {
    return pfifo.context_base() + channel * ((pfifo.ramfc & 0x10000) ? 64u : 32u);
}

void core::ramfc_save(u32 channel) {
    const auto &f = pfifo.cache;
    const u32 e = ramfc_entry(channel);
    instance_write_dword(e + 0x00, f.dma_put);
    instance_write_dword(e + 0x04, f.dma_get);
    instance_write_dword(e + 0x08, f.ref);
    instance_write_dword(e + 0x0c, (f.dma_instance & 0xffff) | (f.dcount << 16));
    instance_write_dword(e + 0x10, f.dma_state);
    instance_write_dword(e + 0x14, f.dma_fetch);
    instance_write_dword(e + 0x18, f.engine);
    instance_write_dword(e + 0x1c, f.pull1);
    if (!(pfifo.ramfc & 0x10000)) return;
    instance_write_dword(e + 0x20, f.acquire0);
    instance_write_dword(e + 0x24, f.acquire1);
    instance_write_dword(e + 0x28, f.acquire2);
    instance_write_dword(e + 0x2c, f.semaphore);
    instance_write_dword(e + 0x30, f.subroutine);
}

void core::ramfc_load(u32 channel) {
    auto &f = pfifo.cache;
    const u32 e = ramfc_entry(channel);
    f.dma_put = instance_dword(e + 0x00);
    f.dma_get = instance_dword(e + 0x04);
    new_push_ring(f.dma_get);
    f.ref = instance_dword(e + 0x08);
    const u32 instance = instance_dword(e + 0x0c);
    f.dma_instance = instance & 0xffff;
    f.dma_ctl &= ~f.dma_ctl_valid;
    f.dcount = instance >> 16;
    f.dma_state = instance_dword(e + 0x10);
    f.dma_fetch = instance_dword(e + 0x14);
    f.engine = instance_dword(e + 0x18);
    f.pull1 = instance_dword(e + 0x1c);
    if (!(pfifo.ramfc & 0x10000)) return;
    f.acquire0 = instance_dword(e + 0x20);
    f.acquire1 = instance_dword(e + 0x24);
    f.acquire2 = instance_dword(e + 0x28);
    f.semaphore = instance_dword(e + 0x2c);
    f.subroutine = instance_dword(e + 0x30);
}

// CACHE1 caches the pushbuffer's DMA object, and the pusher refills the cache from DMA_INSTANCE
// whenever it is invalid, whether or not the channel runs: the NV20 driver loads a channel (the
// null channel 31 too), clears VALID and polls DMA_CTL for up to five seconds for it to return.
void core::load_dma_cache() {
    auto &f = pfifo.cache;
    if (f.dma_ctl & f.dma_ctl_valid) return;
    const dma_object object = dma_decode((f.dma_instance & 0xffffu) << 4);
    f.dma_ctl = f.dma_ctl_valid | (object.adjust & 0xffcu) | static_cast<u32>(object.page_table) << 12 | static_cast<u32>(object.linear) << 13 |
              static_cast<u32>(object.target) << 16;
    f.dma_limit = object.limit;
}

// PFIFO reassigns CACHE1 only while CACHES allows it, to a channel in DMA mode, once software has
// placed RAMFC, and only while CACHE1 is free to change channels. The outgoing channel's context
// goes back to its entry. The switch also opens DMA_PUSH access for the incoming channel. Drivers
// retire a channel by loading the null context with access closed and start the next one with
// nothing but its PUT, so the hardware must reopen it: nouveau's channel stop, and the 45.23
// driver's channel 0.
bool core::switch_channel(u32 channel) {
    auto &f = pfifo.cache;
    if (!(f.caches & 1) || !(pfifo.configured & 2) || !(f.channel_mode & (1u << channel))) return false;
    const u32 outgoing = f.push1 & 0x1f;
    ramfc_save(outgoing);
    if (f.dma_get != f.dma_put && (f.channel_mode & (1u << outgoing))) pfifo.unfinished |= 1u << outgoing;
    ramfc_load(channel);
    pfifo.unfinished &= ~(1u << channel);
    pfifo.requested &= ~(1u << channel);
    pfifo.held = false;
    f.push1 = 0x100 | channel;
    f.dma_push |= 1;
    return true;
}

// Before NV40 CACHE1 has no backing store, so PFIFO gives it to another channel only once it is
// empty. The NV20 RM's own channel waits at the NOP completing its NOTIFY: had the next PUT taken
// CACHE1 there, the NOP would never run and the RM would reset the GPU as hung.
bool core::cache1_busy() const {
    const auto &f = pfifo.cache;
    return pfifo.held || (f.pull0 & 0x100) || (f.dma_state & 0xe0000000u);
}

bool core::switch_to_requested_channel() {
    pfifo.requested &= ~(1u << (pfifo.cache.push1 & 0x1f));
    while (pfifo.requested) {
        const u32 channel = static_cast<u32>(std::countr_zero(pfifo.requested));
        pfifo.requested &= ~(1u << channel);
        if (switch_channel(channel)) return true;
    }
    return false;
}

bool core::resume_unfinished_channel() {
    const u32 current = pfifo.cache.push1 & 0x1f;
    for (u32 channel = 0; channel < 32; ++channel)
        if (channel != current && (pfifo.unfinished & (1u << channel))) return switch_channel(channel);
    return false;
}
}
