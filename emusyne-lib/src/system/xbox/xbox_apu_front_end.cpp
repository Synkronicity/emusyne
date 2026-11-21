#include "xbox_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <cstring>

namespace XBOX {
namespace {
constexpr u64 front_end_ticks = core::timing_hz / 1000000;
}

bool core::service_apu() {
    if (!bootstrap_apu()) return false;
    // FEMEMDATA commits its value to the guest physical address in FEMEMADDR.
    if (apu.femem_write_pending) {
        apu.femem_write_pending = false;
        const u32 address = apu.femem_address, value = apu.femem_data;
        if ((address & 3) || address > ram_size - 4) return false;
        const u32 physical = ram_backing_address(address);
        if (physical > ram_size - 4) return false;
        apu_store(physical, &value, 4);
    }
    if (on_apu_thread()) return true;
    // The driver's answer to an idle-voice trap: the front end set running.
    const bool walk_on = apu.front_end.idle_walk && !(apu.front_end.control & APU::reg::fe_method_mode);
    if (apu.front_end.count || walk_on) {
        const u64 now = this->now();
        const u64 due = now + front_end_ticks;
        if (!apu.fe_deadline || apu.fe_deadline > due) apu.fe_deadline = due;
        schedule_deadline(apu.fe_deadline);
        cpu.refresh_scheduler_deadline();
    }
    return true;
}

bool core::service_front_end(u64 now) {
    if (!apu.fe_deadline || now < apu.fe_deadline) return true;
    apu.fe_deadline = 0;
    return front_end_pass();
}

bool core::front_end_pass() {
    const bool ok = apu.front_end.drain(apu_pci.command & 4, apu.voice_tables[1], this,
        [](void *context, u64 address, u32 value) {
            auto &b=*static_cast<core *>(context);
            if (address>0xffffffffu || (address&3))return false;
            const u32 physical=b.ram_backing_address(static_cast<u32>(address));
            if (physical>ram_size-4)return false;
            b.apu_store(physical,&value,4);
            return true;
        }, apu.voice_tables[0], [](void *context, u64 address, u32 &value) {
            auto &b=*static_cast<core *>(context);
            if (address>0xffffffffu || (address&3))return false;
            const u32 physical=b.ram_backing_address(static_cast<u32>(address));
            if (physical>ram_size-4)return false;
            b.apu_settle(physical,4,false);
            std::memcpy(&value,b.ram_data()+physical,4);return true;
        }, apu.voice_tables[2], apu.voice_tables[3]);
    if (apu.front_end.idle_walk && !(apu.front_end.control & APU::reg::fe_method_mode)) {
        if (!(apu.trap_force1 & 0x8000u)) apu.front_end.idle_walk = false;
        else if (!walk_idle_voices(false)) return false;
    }
    // Front-end events latch into the APU interrupt status; clearing the status drops the line.
    __atomic_fetch_or(&apu.interrupt_status, apu.front_end.pending_events, __ATOMIC_ACQ_REL);
    apu.front_end.pending_events = 0;
    apu_irq_changed();
    if (!ok) {
        apu_fail(access_kind::memory_write, apu_pci.memory_bar + 0x20000 + apu.front_end.decoded_method,
                 apu.front_end.decoded_parameter, 4);
        return false;
    }
    return true;
}
}
