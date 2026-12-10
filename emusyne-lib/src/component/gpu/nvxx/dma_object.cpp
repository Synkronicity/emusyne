#include "nvxx.h"

#include <cstring>
#include <iterator>
#include <new>

namespace NVxx {
dma_object core::dma_decode(u32 instance) { return dma_decode(port.memory(port.context), instance); }

dma_object core::dma_decode(const u8 *memory, u32 instance) const {
    const u32 flags = instance_dword(memory, instance);
    dma_object object;
    object.instance = instance;
    object.cls = flags & 0xfff;
    object.page_table = (flags >> 12) & 1;
    object.linear = (flags >> 13) & 1;
    object.access = static_cast<dma_access>((flags >> 14) & 3);
    object.target = static_cast<dma_target>((flags >> 16) & 3);
    object.adjust = flags >> 20;
    object.limit = instance_dword(memory, instance + 4);
    return object;
}

bool core::dma_translate(const dma_object &object, u32 offset, u32 size, dma_address &out) {
    if (!size || offset > object.limit || size - 1 > object.limit - offset) return false;
    const u64 position = static_cast<u64>(object.adjust) + offset;
    if (object.linear || !object.page_table) {
        if (object.instance + 12 > regs::instance_bytes) return false;
        const u64 address = static_cast<u64>(instance_dword(object.instance + 8) & 0xfffff000u) + position;
        if (address + size - 1 > 0xffffffffu) return false;
        out = {object.target, static_cast<u32>(address)};
        return true;
    }
    const u64 first = position >> 12, last = (position + size - 1) >> 12;
    if (object.instance + 12 + last * 4 > regs::instance_bytes) return false;
    const u32 frame = instance_dword(object.instance + 8 + static_cast<u32>(first) * 4) & 0xfffff000u;
    for (u64 page = first + 1; page <= last; ++page)
        if ((instance_dword(object.instance + 8 + static_cast<u32>(page) * 4) & 0xfffff000u) != frame + static_cast<u32>(page - first) * 4096) return false;
    out = {object.target, frame | static_cast<u32>(position & 0xfff)};
    return true;
}

bool core::draw_objects::translate(u32 handle, u32 offset, u32 size, dma_address &out) {
    u32 i = 0;
    while (i < count && objects.at[i].handle != handle) ++i;
    if (i == std::size(objects.at)) return gpu.dma_translate(gpu.dma_decode(memory, handle), offset, size, out);
    if (i == count) {
        decoded &object = *new (&objects.at[count++]) decoded{handle, gpu.dma_decode(memory, handle)};
        object.whole = (object.object.linear || !object.object.page_table) && object.object.instance + 12 <= regs::instance_bytes;
        if (object.whole) object.frame = gpu.instance_dword(memory, object.object.instance + 8) & 0xfffff000u;
    }
    const decoded &object = objects.at[i];
    if (!object.whole) return gpu.dma_translate(object.object, offset, size, out);
    if (!size || offset > object.object.limit || size - 1 > object.object.limit - offset) return false;
    const u64 address = static_cast<u64>(object.frame) + object.object.adjust + offset;
    if (address + size - 1 > 0xffffffffu) return false;
    out = {object.object.target, static_cast<u32>(address)};
    return true;
}

namespace {
bool local_target(const dma_address &at) { return at.target == dma_target::local || at.target == dma_target::local_tiled; }
}

void core::system_access(const dma_address &at, u32 size, bool write) {
    u32 offset;
    if (!port.system_alias || !port.system_alias(port.context, at, size, offset)) return;
    hand_over_for(offset, static_cast<u64>(offset) + size, write);
    settle_memory(offset, offset + size);
    settle_reports(offset, static_cast<u64>(offset) + size);
}

const u8 *core::dma_bytes(const dma_address &at, u32 size) {
    if (!local_target(at)) {
        system_access(at, size, false);
        return port.dma_memory ? port.dma_memory(port.context, at, size) : nullptr;
    }
    const u32 local = port.backing_address ? port.backing_address(port.context, at.address) : at.address;
    if (!port.memory || static_cast<u64>(local) + size > memory_size) return nullptr;
    hand_over_for(local, static_cast<u64>(local) + size, false);
    settle_memory(local, local + size);
    settle_reports(local, static_cast<u64>(local) + size);
    return port.memory(port.context) + local;
}

const u8 *core::vertex_dma_bytes(const dma_address &at, u32 size, pending_vertices pending, bool &composed) {
    if (!local_target(at)) return dma_bytes(at, size);
    const u32 local = port.backing_address ? port.backing_address(port.context, at.address) : at.address;
    if (!port.memory || static_cast<u64>(local) + size > memory_size) return nullptr;
    hand_over_for(local, static_cast<u64>(local) + size, false);
    if (stores_waiting(local, local + size)) {
        if (pending == pending_vertices::settle || !composable(local, local + size)) settle_now(local, local + size);
        else if (pending == pending_vertices::refuse) return nullptr;
        else composed = true;
    }
    settle_reports(local, static_cast<u64>(local) + size);
    return port.memory(port.context) + local;
}

bool core::dma_store(const dma_address &at, const void *data, u32 size) {
    if (!local_target(at)) {
        system_access(at, size, true);
        return port.dma_write && port.dma_write(port.context, at, data, size);
    }
    const u32 local = port.backing_address ? port.backing_address(port.context, at.address) : at.address;
    if (!port.memory || static_cast<u64>(local) + size > memory_size) return false;
    hand_over_for(local, static_cast<u64>(local) + size, true);
    settle_memory(local, local + size);
    settle_reports(local, static_cast<u64>(local) + size);
    if (port.coherent_write) port.coherent_write(port.context, local, data, size);
    else std::memcpy(port.memory(port.context) + local, data, size);
    return true;
}
}
