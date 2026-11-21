#include "xbox_apu.h"

namespace XBOX::APU {
namespace {
struct setup_field { i32 index; u32 value; };
setup_field halted_setup(u32 offset) {
    switch (offset) {
        case 0x1508: return {0, 0x00800040}; case 0x150c: return {1, 0};
        case 0x1104: return {2, 0xff}; case 0x1108: return {3, 0x3f};
        case 0x111c: return {4, 0x7f}; case 0x1124: return {5, 0x1fff};
        case 0x1138: return {6, 0x7ff}; case 0x1158: return {7, 0x20};
        case 0x112c: return {8, 0}; case 0x1130: return {9, 0x08000000};
        case 0x1140: return {10, 0}; case 0x1144: return {11, 0x08000000};
        case 0x1150: return {12, 0}; case 0x1154: return {13, 0x08000000};
        case 0x2008: return {14, 0x800}; case 0x2010: return {15, 0x800};
        case 0x2014: return {16, 0x400}; case 0x2018: return {17, 0x7ff};
        case 0x201c: return {18, 0}; case 0x2020: return {19, 0x600};
        case 0x2024: return {20, 0x100}; case 0x2028: return {21, 0x100};
        default: return {-1, 0};
    }
}
}

bool core::read(u32 offset, u8 width, u32 &value) {
    // The Xbox driver tests FECTL's low control byte directly after the BIOS hands control over.
    // This is an ordinary little-endian register lane.
    if ((width == 1 || width == 2) && offset >= reg::fe_control &&
       static_cast<u64>(offset) + width <= static_cast<u64>(reg::fe_control) + 4) {
        const u32 bits = width * 8;
        value = (front_end.control >> ((offset - reg::fe_control) * 8)) & ((1u << bits) - 1);
        return true;
    }
    if (width != 4 || (offset & 3)) return false;
    if (offset == 0x20010) { value = front_end.free_bytes(); return true; }
    if ((offset >= 0x3ff00 && offset <= 0x3ff5c) || (offset >= 0x5ff00 && offset <= 0x5ff5c)) {
        auto &dsp = offset < 0x40000 ? gp : ep; const u32 at = offset & 0xffff;
        if (!dsp.read_host_setup(at, value)) return false;
        dsp.note_host_access(at, false, value); return true;
    }
    if ((offset >= 0x30000 && offset < 0x3fffc) || (offset >= 0x50000 && offset < 0x5fffc)) {
        auto &dsp = offset < 0x40000 ? gp : ep; const u32 at = offset & 0xffff;
        dsp.count_host_access(at, false);
        if (!dsp.read_memory(at, value)) return false;
        dsp.note_host_access(at, false, value); return true;
    }
    if (offset >= 0x202c && offset <= 0x203c) { value = voice_tables[(offset - 0x202c) / 4]; return true; }
    if ((offset >= 0x3024 && offset <= 0x307c) || (offset >= 0x4024 && offset <= 0x407c)) {
        auto &dsp = offset < 0x4000 ? gp : ep;
        if (!dsp.read_fifo((offset & 0xfff) - 0x24, value)) return false;
        dsp.note_host_access(0xf000 | (offset & 0xfff), false, value); return true;
    }
    const auto setup = halted_setup(offset);
    if (setup.index >= 0) {
        // Retail clears 201C with an AND-zero RMW before its first write.
        if (!(setup_written & (1u << setup.index)) && offset != 0x201c) return false;
        value = setup_values[setup.index]; return true;
    }
    if (offset >= reg::voice_list_base && offset < reg::voice_list_end) {
        const auto &list = front_end.voices.lists[(offset - reg::voice_list_base) / 12];
        switch ((offset - reg::voice_list_base) % 12) {
            case 0: value = list.top; break; case 4: value = list.current; break; case 8: value = list.next; break;
        }
        return true;
    }
    switch (offset) {
        case reg::sample_count: value = sample_counter; return true;
        case 0x2040: value = gp.scratch_table; return true; case 0x2044: value = gp.fifo_table; return true;
        case 0x2048: value = ep.scratch_table; return true; case 0x204c: value = ep.fifo_table; return true;
        case 0x20d4: value = gp.scratch_max_sge; return true; case 0x20d8: value = gp.fifo_max_sge; return true;
        case 0x20dc: value = ep.scratch_max_sge; return true; case 0x20e0: value = ep.fifo_max_sge; return true;
        case reg::trap_force0: value = 0; return true;
        case reg::trap_force1: value = trap_force1; return true;
        case reg::gp_reset: value = gp.reset_control; return true;
        case reg::ep_reset: value = ep.reset_control; return true;
        case reg::interrupt_status: value = __atomic_load_n(&interrupt_status, __ATOMIC_ACQUIRE) | (irq() ? reg::global_interrupt : 0); return true;
        case reg::interrupt_enable: value = interrupt_enable; return true;
        case reg::fe_control: value = front_end.control; return true;
        case 0x1110: value = front_end.voices.selected; return true;
        case 0x1118: value = front_end.voices.antecedent; return true;
        case 0x1148: if (!front_end.setup_1148_written) return false; value = 1; return true;
        case 0x115c: value = front_end.notify_address; return true;
        case 0x1300: value = front_end.decoded_method; return true;
        case 0x1304: value = front_end.decoded_parameter; return true;
        case 0x1324: value = femem_address; return true;
        case 0x1334: value = femem_data; return true;
        case reg::boot_control_1510:
            boot_control_read = true; value = control_1510; return true;
        case reg::se_control: value = se_control; return true;
        default: return false;
    }
}

bool core::write(u32 offset, u8 width, u32 value) {
    if (width != 4 || (offset & 3)) return false;
    if (offset >= 0x20000 && offset < 0x22000) return front_end.enqueue(offset - 0x20000, value);
    if ((offset >= 0x3ff00 && offset <= 0x3ff5c) || (offset >= 0x5ff00 && offset <= 0x5ff5c)) {
        auto &dsp = offset < 0x40000 ? gp : ep; const u32 at = offset & 0xffff;
        dsp.note_host_access(at, true, value);
        return dsp.write_host_setup(at, value);
    }
    if ((offset >= 0x30000 && offset < 0x3fffc) || (offset >= 0x50000 && offset < 0x5fffc)) {
        auto &dsp = offset < 0x40000 ? gp : ep; const u32 at = offset & 0xffff;
        dsp.count_host_access(at, true); dsp.note_host_access(at, true, value & 0xffffff);
        return dsp.write_memory(at, value);
    }
    if (offset >= 0x202c && offset <= 0x203c) { voice_tables[(offset - 0x202c) / 4] = value; return true; }
    if ((offset >= 0x3024 && offset <= 0x307c) || (offset >= 0x4024 && offset <= 0x407c)) {
        auto &dsp = offset < 0x4000 ? gp : ep;
        dsp.note_host_access(0xf000 | (offset & 0xfff), true, value);
        return dsp.write_fifo((offset & 0xfff) - 0x24, value);
    }
    const auto setup = halted_setup(offset);
    if (setup.index >= 0) {
        // Once initialized, an exact idempotent rewrite is valid in the running state.
        // Retail does this for 2008 after releasing the front end.
        if ((setup_written & (1u << setup.index)) && value == setup_values[setup.index]) return true;
        if ((front_end.control & reg::fe_method_mode) != reg::fe_halted || value != setup.value) return false;
        setup_values[setup.index] = value; setup_written |= 1u << setup.index; return true;
    }
    if (offset >= reg::voice_list_base && offset < reg::voice_list_end) {
        if (value > 0xffff) return false;
        auto &list = front_end.voices.lists[(offset - reg::voice_list_base) / 12];
        switch ((offset - reg::voice_list_base) % 12) {
            case 0: list.top = value; break; case 4: list.current = value; break; case 8: list.next = value; break;
        }
        return true;
    }
    switch (offset) {
        case reg::sample_count: if (value) return false; sample_counter = 0; sample_remainder = 0; return true;
        case 0x2040: gp.scratch_table = value; return true; case 0x2044: gp.fifo_table = value; return true;
        case 0x2048: ep.scratch_table = value; return true; case 0x204c: ep.fifo_table = value; return true;
        case 0x20d4: case 0x20d8: case 0x20dc: case 0x20e0:
            if (value > 0xffff) return false;
            if (offset == 0x20d4) gp.scratch_max_sge = value;
            else if (offset == 0x20d8) gp.fifo_max_sge = value;
            else if (offset == 0x20dc) ep.scratch_max_sge = value;
            else ep.fifo_max_sge = value;
            return true;
        case reg::trap_force0: return value == 0;
        case reg::trap_force1:
            // Idle-voice trap selection.
            if (value & ~0x8000u) return false;
            trap_force1 = value; return true;
        case reg::gp_reset: case reg::ep_reset:
            if (offset == reg::ep_reset && value == 3 && ep.reset_control != 3) ep_frames = 0;
            return (offset == reg::gp_reset ? gp : ep).write_reset(value);
        case reg::interrupt_status: __atomic_fetch_and(&interrupt_status, ~(value & reg::supported_events), __ATOMIC_ACQ_REL); return true;
        case reg::interrupt_enable:
            if (value & ~(reg::supported_events | reg::global_interrupt)) return false;
            interrupt_enable = value; return true;
        case reg::boot_control_1510:
            // Real retail initialization performs a Boolean bit0 RMW here.
            if (value & ~1u) return false;
            control_1510 = value; return true;
        case reg::fe_control: return front_end.write_control(value);
        case 0x1148: if (value != 1) return false; front_end.setup_1148_written = true; return true;
        case 0x115c: front_end.notify_address = value; return true;
        case 0x1324: femem_address = value; return true;
        case 0x1334: femem_data = value; femem_write_pending = true; return true;
        case reg::se_control:
            if ((value & ~7u) && value != 0x0f) return false;
            se_control = value; return true;
        default: return false;
    }
}
}
