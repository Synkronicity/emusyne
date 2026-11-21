#include "../xbox_bus.h"

namespace XBOX {
namespace {
bool instance_span(u32 offset, u8 width) {
    return (width == 1 || width == 2 || width == 4) && offset < NVxx::regs::instance_bytes && width <= NVxx::regs::instance_bytes - offset;
}
}

bool core::gpu_instance_read(u32 offset, u8 width, u32 &value) {
    if (!instance_span(offset, width)) return false;
    value = 0;
    for (u32 i = 0; i < width; ++i) value |= static_cast<u32>(ram_data()[gpu.instance_address(offset + i)]) << (i * 8);
    return true;
}

bool core::gpu_instance_write(u32 offset, u8 width, u32 value) {
    if (!instance_span(offset, width)) return false;
    gpu.instance_written();
    for (u32 i = 0; i < width; ++i) {
        const u32 physical = gpu.instance_address(offset + i);
        if (cpu.host_mmu_internal_write) cpu.host_mmu_internal_write(this, physical, true);
        cpu.code_was_written(physical, 1);
        ram_data()[physical] = value >> (i * 8);
        if (cpu.host_mmu_internal_write) cpu.host_mmu_internal_write(this, physical, false);
    }
    return true;
}

u32 core::gpu_framebuffer_read(u32 offset, u8 width) const {
    u32 value = 0;
    for (u32 i = 0; i < width; ++i) value |= static_cast<u32>(ram_data()[offset + i]) << (i * 8);
    return value;
}

void core::gpu_framebuffer_write(u32 offset, u8 width, u32 value) {
    for (u32 i = 0; i < width; ++i) {
        const u32 physical = offset + i;
        if (!gpu.framebuffer_write_allowed(physical)) continue;
        if (cpu.host_mmu_internal_write) cpu.host_mmu_internal_write(this, physical, true);
        cpu.code_was_written(physical, 1);
        ram_data()[physical] = value >> (i * 8);
        if (cpu.host_mmu_internal_write) cpu.host_mmu_internal_write(this, physical, false);
    }
}
}
