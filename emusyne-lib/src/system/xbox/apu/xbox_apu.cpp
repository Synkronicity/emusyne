#include "xbox_apu.h"
#include "../xbox_bus.h"
#include "component/cpu/dsp56300/jit.h"
#include "helpers/stall_watch.h"
#include "helpers/test_env.h"
#include "helpers/work_pool.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

namespace XBOX::APU {
namespace {
struct setup_field { i32 index; u32 value; };
setup_field halted_setup(u32 offset) {
    switch (offset) {
        case 0x1508: return {0, 0x00800040};
        case 0x150c: return {1, 0};
        case 0x1104: return {2, 0xff};
        case 0x1108: return {3, 0x3f};
        case 0x111c: return {4, 0x7f};
        case 0x1124: return {5, 0x1fff};
        case 0x1138: return {6, 0x7ff};
        case 0x1158: return {7, 0x20};
        case 0x112c: return {8, 0};
        case 0x1130: return {9, 0x08000000};
        case 0x1140: return {10, 0};
        case 0x1144: return {11, 0x08000000};
        case 0x1150: return {12, 0};
        case 0x1154: return {13, 0x08000000};
        case 0x2008: return {14, 0x800};
        case 0x2010: return {15, 0x800};
        case 0x2014: return {16, 0x400};
        case 0x2018: return {17, 0x7ff};
        case 0x201c: return {18, 0};
        case 0x2020: return {19, 0x600};
        case 0x2024: return {20, 0x100};
        case 0x2028: return {21, 0x100};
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
    if (offset == 0x20010) {
        value = front_end.free_bytes();
        return true;
    }
    if ((offset >= 0x3ff00 && offset <= 0x3ff5c) || (offset >= 0x5ff00 && offset <= 0x5ff5c)) {
        auto &dsp = offset < 0x40000 ? gp : ep;
        const u32 at = offset & 0xffff;
        if (!dsp.read_host_setup(at, value)) return false;
        dsp.note_host_access(at, false, value);
        return true;
    }
    if ((offset >= 0x30000 && offset < 0x3fffc) || (offset >= 0x50000 && offset < 0x5fffc)) {
        auto &dsp = offset < 0x40000 ? gp : ep;
        const u32 at = offset & 0xffff;
        dsp.count_host_access(at, false);
        if (!dsp.read_memory(at, value)) return false;
        dsp.note_host_access(at, false, value);
        return true;
    }
    if (offset >= 0x202c && offset <= 0x203c) {
        value = voice_tables[(offset - 0x202c) / 4];
        return true;
    }
    if ((offset >= 0x3024 && offset <= 0x307c) || (offset >= 0x4024 && offset <= 0x407c)) {
        auto &dsp = offset < 0x4000 ? gp : ep;
        if (!dsp.read_fifo((offset & 0xfff) - 0x24, value)) return false;
        dsp.note_host_access(0xf000 | (offset & 0xfff), false, value);
        return true;
    }
    const auto setup = halted_setup(offset);
    if (setup.index >= 0) {
        // Retail clears 201C with an AND-zero RMW before its first write.
        if (!(setup_written & (1u << setup.index)) && offset != 0x201c) return false;
        value = setup_values[setup.index];
        return true;
    }
    if (offset >= reg::voice_list_base && offset < reg::voice_list_end) {
        const auto &list = front_end.voices.lists[(offset - reg::voice_list_base) / 12];
        switch ((offset - reg::voice_list_base) % 12) {
            case 0: value = list.top; break;
            case 4: value = list.current; break;
            case 8: value = list.next; break;
        }
        return true;
    }
    switch (offset) {
        case reg::sample_count: value = sample_counter; return true;
        case 0x2040: value = gp.scratch_table; return true;
        case 0x2044: value = gp.fifo_table; return true;
        case 0x2048: value = ep.scratch_table; return true;
        case 0x204c: value = ep.fifo_table; return true;
        case 0x20d4: value = gp.scratch_max_sge; return true;
        case 0x20d8: value = gp.fifo_max_sge; return true;
        case 0x20dc: value = ep.scratch_max_sge; return true;
        case 0x20e0: value = ep.fifo_max_sge; return true;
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
            boot_control_read = true;
            value = control_1510;
            return true;
        case reg::se_control: value = se_control; return true;
        default: return false;
    }
}

bool core::write(u32 offset, u8 width, u32 value) {
    if (width != 4 || (offset & 3)) return false;
    if (offset >= 0x20000 && offset < 0x22000) return front_end.enqueue(offset - 0x20000, value);
    if ((offset >= 0x3ff00 && offset <= 0x3ff5c) || (offset >= 0x5ff00 && offset <= 0x5ff5c)) {
        auto &dsp = offset < 0x40000 ? gp : ep;
        const u32 at = offset & 0xffff;
        dsp.note_host_access(at, true, value);
        return dsp.write_host_setup(at, value);
    }
    if ((offset >= 0x30000 && offset < 0x3fffc) || (offset >= 0x50000 && offset < 0x5fffc)) {
        auto &dsp = offset < 0x40000 ? gp : ep;
        const u32 at = offset & 0xffff;
        dsp.count_host_access(at, true);
        dsp.note_host_access(at, true, value & 0xffffff);
        return dsp.write_memory(at, value);
    }
    if (offset >= 0x202c && offset <= 0x203c) {
        voice_tables[(offset - 0x202c) / 4] = value;
        return true;
    }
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
        setup_values[setup.index] = value;
        setup_written |= 1u << setup.index;
        return true;
    }
    if (offset >= reg::voice_list_base && offset < reg::voice_list_end) {
        if (value > 0xffff) return false;
        auto &list = front_end.voices.lists[(offset - reg::voice_list_base) / 12];
        switch ((offset - reg::voice_list_base) % 12) {
            case 0: list.top = value; break;
            case 4: list.current = value; break;
            case 8: list.next = value; break;
        }
        return true;
    }
    switch (offset) {
        case reg::sample_count: if (value) return false; sample_counter = 0; sample_remainder = 0; return true;
        case 0x2040: gp.scratch_table = value; return true;
        case 0x2044: gp.fifo_table = value; return true;
        case 0x2048: ep.scratch_table = value; return true;
        case 0x204c: ep.fifo_table = value; return true;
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
            trap_force1 = value;
            return true;
        case reg::gp_reset: case reg::ep_reset:
            if (offset == reg::ep_reset && value == 3 && ep.reset_control != 3) ep_frames = 0;
            return (offset == reg::gp_reset ? gp : ep).write_reset(value);
        case reg::interrupt_status: __atomic_fetch_and(&interrupt_status, ~(value & reg::supported_events), __ATOMIC_ACQ_REL); return true;
        case reg::interrupt_enable:
            if (value & ~(reg::supported_events | reg::global_interrupt)) return false;
            interrupt_enable = value;
            return true;
        case reg::boot_control_1510:
            // Real retail initialization performs a Boolean bit0 RMW here.
            if (value & ~1u) return false;
            control_1510 = value;
            return true;
        case reg::fe_control: return front_end.write_control(value);
        case 0x1148: if (value != 1) return false; front_end.setup_1148_written = true; return true;
        case 0x115c: front_end.notify_address = value; return true;
        case 0x1324: femem_address = value; return true;
        case 0x1334: femem_data = value; femem_write_pending = true; return true;
        case reg::se_control:
            if ((value & ~7u) && value != 0x0f) return false;
            se_control = value;
            return true;
        default: return false;
    }
}
}

namespace XBOX {
namespace {
constexpr u64 dsp_rate = 160'000'000, clocks_per_instruction = 2;
constexpr u64 quantum = core::timing_hz / 1500;
u64 frame_deadline(const APU::core &apu) {
    if (apu.se_control != 0x0f) return std::numeric_limits<i64>::max();
    const u64 numerator = (32 - (apu.sample_counter & 31)) * core::timing_hz - apu.sample_remainder;
    return apu.sample_ticks + (numerator + 47'999) / 48'000;
}

// A DSP runs its setup after each boot: the loader, the effects image and state its DMA brings in,
// which the driver waits for and reads back; Conker's DirectSound reads the GP's state four frames
// after the boot. The EP waits for its frames polling a status bit, not at the frame-wait register.
u64 dsp_setup_ticks() {
    static const u64 ticks = [] {
        const char *v = test_env("XBOX_DSP_OFF_SETUP_MS");
        return static_cast<u64>(v && *v ? std::strtoul(v, nullptr, 10) : 100ul) * (core::timing_hz / 1000);
    }();
    return ticks;
}

struct scratch_reader { core &board; DSP56300::core &dsp; };
// DirectSound's mailbox, six words at scratch byte 800h that the GP reads every frame: the driver
// writes a command into word 4: load so many words, word 3, from the scratch offset in word 2; and
// waits for the GP to write the block back with word 4 cleared.
u32 gp_mailbox_word(core &board) {
    auto &gp = board.apu.gp;
    if (!gp.scratch_table) return ~0u;
    const u64 entry = static_cast<u64>(gp.scratch_table); // the scratch's page 0 (byte 800h is in it)
    if (entry > 0xffffffffu || (entry & 3)) return ~0u;
    const u32 table = board.ram_backing_address(static_cast<u32>(entry));
    if (table > core::ram_size - 4) return ~0u;
    board.apu_settle(table, 4, false);
    u32 page;
    std::memcpy(&page, board.ram_data() + table, 4);
    const u32 address = board.ram_backing_address((page & 0xfffff000) | 0x810);
    return address <= core::ram_size - 4 ? address : ~0u;
}

u64 gp_mailbox_answers = 0;
void answer_gp_mailbox(core &board) {
    const u32 address = gp_mailbox_word(board);
    if (address == ~0u) return;
    board.apu_settle(address, 4, false);
    u32 command;
    std::memcpy(&command, board.ram_data() + address, 4);
    if (!command) return;
    ++gp_mailbox_answers;
    const u32 zero = 0;
    board.apu_store(address, &zero, 4);
}

bool read_scratch(void *opaque, u32 offset, u8 *out, u32 size) {
    auto &s = *static_cast<scratch_reader *>(opaque);
    auto &b = s.board;
    if (!s.dsp.scratch_table) return false;
    while (size) {
        const u32 index = offset >> 12;
        if (index > s.dsp.scratch_max_sge) return false;
        const u64 entry = static_cast<u64>(s.dsp.scratch_table) + static_cast<u64>(index) * 8;
        if (entry > 0xffffffffu || (entry & 3)) return false;
        const u32 table = b.ram_backing_address(static_cast<u32>(entry));
        if (table > core::ram_size - 4) return false;
        b.apu_settle(table, 4, false);
        u32 page;
        std::memcpy(&page, b.ram_data() + table, 4);
        const u32 address = b.ram_backing_address((page & 0xfffff000) | (offset & 4095));
        const u32 length = std::min(size, 4096 - (offset & 4095));
        if (address > core::ram_size - length) return false;
        b.apu_settle(address, length, false);
        std::memcpy(out, b.ram_data() + address, length);
        offset += length;
        out += length;
        size -= length;
    }
    return true;
}
}

u64 core::apu_event() const {
    u64 due = std::numeric_limits<i64>::max();
    for (const auto *dsp : {&apu.gp, &apu.ep})
        if (dsp->reset_control == 3 && dsp->cpu.booted && !dsp->cpu.frame_wait && dsp->cpu.stopped == DSP56300::core::fault::none)
            due = std::min(due, dsp->cpu.observed_ticks + quantum);
    return std::min(due, frame_deadline(apu));
}

u64 core::apu_frame_deadline() const { return frame_deadline(apu); }

u64 core::apu_deadline() const {
    u64 due = apu_host.thread.enabled ? static_cast<u64>(std::numeric_limits<i64>::max()) : apu_event();
    if (apu.fe_deadline) due = std::min(due, apu.fe_deadline);
    return due;
}

void core::advance_apu(u64 now) {
    if (stopped.valid) return;
    if (!service_front_end(now)) return;
    advance_apu_work(now);
}

void core::advance_apu_work(u64 now) {
    if (apu_stopped()) return;
    do {
        const u64 end = std::min(now, frame_deadline(apu));
        struct slice { DSP56300::core *dsp; u64 begin, remainder, total, done{}; bool live{}, at_start{}; };
        std::array<slice, 2> slices{};
        constexpr u64 denominator = timing_hz * clocks_per_instruction;
        const auto deadline = [&](const slice &part, u64 n) {
            if (!n || part.at_start) return part.begin;
            const unsigned __int128 scaled = static_cast<unsigned __int128>(n) * denominator - part.remainder;
            return part.begin + static_cast<u64>((scaled + dsp_rate - 1) / dsp_rate);
        };
        for (u32 index = 0; auto *dsp : {&apu.gp, &apu.ep}) {
            auto &state = dsp->cpu;
            auto &part = slices[index++];
            part.dsp = dsp;
            if (dsp->reset_control != 3 || !state.booted || end <= state.observed_ticks) continue;
            if (state.stopped != DSP56300::core::fault::none) return;
            if (state.anchor_pending) {
                state.anchor_pending = false;
                state.observed_ticks = end;
            }
            part.begin = state.observed_ticks;
            part.remainder = state.clock_remainder;
            const unsigned __int128 scaled = static_cast<unsigned __int128>(end - part.begin) * dsp_rate + part.remainder;
            part.total = state.frame_wait ? 0 : static_cast<u64>(scaled / denominator);
            state.clock_remainder = static_cast<u64>(scaled % denominator);
            state.observed_ticks = end;
            const u64 owed = std::min(part.total, dsp->budget_debt);
            part.total -= owed;
            dsp->budget_debt -= owed;
            part.live = true;
        }
        // The DMA chains are all the two cores see of each other: everything else a core does
        // stays in its own memories.
        const auto stop = [&](const DSP56300::core &dsp) {
            const bool gp = &dsp == &apu.gp;
            const auto &cpu = dsp.cpu;
            // The program's PC is not the faulting instruction's inside a fast interrupt's vector
            // words or a REP.
            static constexpr const char *why[]{"none", "undefined opcode", "program address", "data address",
                                               "stack", "forbidden use", "bootstrap", "DMA"};
            std::fprintf(stderr, "[xbox-apu] the %s stopped: %s, word %06x, PC %04x", gp ? "GP" : "EP",
                         why[std::min<u32>(static_cast<u32>(cpu.stopped), 7)], cpu.fault_word, cpu.pc);
            if (cpu.vector_left) std::fprintf(stderr, ", in the vector at P:%04x", cpu.vector_pc);
            else if (cpu.repeat_left) std::fprintf(stderr, ", repeating the word at P:%04x", cpu.repeat_pc);
            std::fprintf(stderr, " (SR %06x SP %x)\n", cpu.sr, cpu.sp);
            for (u32 k = 0; k < 8; ++k) {
                std::fprintf(stderr, "%sR%u %06x N%u %06x M%u %06x", k % 4 ? "  " : "[xbox-apu]   ", k, cpu.r[k], k, cpu.n[k], k, cpu.m[k]);
                if (k % 4 == 3) std::fputc('\n', stderr);
            }
            apu_fail(access_kind::dsp_execution, apu_pci.memory_bar + (gp ? 0x3a000 : 0x5a000) + cpu.pc * 4, cpu.fault_word, 4);
        };
        const auto run = [&](std::array<slice, 2> &parts) {
            std::array<bool, 2> chain{};
            for (u32 index = 0; index < parts.size(); ++index) chain[index] = parts[index].live && parts[index].dsp->dma.pending;
            for (;;) {
                for (u32 index = 0; index < parts.size(); ++index) {
                    auto &part = parts[index];
                    if (!part.live || chain[index] || part.done >= part.total) continue;
                    u64 ran = 0;
                    const u64 starts = part.dsp->dma.starts;
                    const u64 began = DSP56300::census_ticks();
                    bool ok;
                    {
                        const jsm::stall::scope timed("DSP run (1 GP, 2 EP)", part.dsp == &apu.gp ? 1 : 2);
                        ok = part.dsp->run(part.total - part.done, ran);
                    }
                    part.dsp->run_tsc += DSP56300::census_ticks() - began;
                    part.done += ran;
                    if (!ok) {
                        stop(*part.dsp);
                        return false;
                    }
                    if (part.dsp->cpu.frame_wait) part.total = part.done;
                    chain[index] = part.dsp->dma.starts != starts;
                }
                i32 first = -1;
                for (u32 index = 0; index < parts.size(); ++index)
                    if (chain[index] && (first < 0 || deadline(parts[index], parts[index].done) <
                                                   deadline(parts[first], parts[first].done))) first = static_cast<i32>(index);
                if (first < 0) break;
                auto &part = parts[first];
                chain[first] = false;
                bool moved;
                {
                    const jsm::stall::scope timed("APU DMA (a DSP's chain)");
                    moved = service_apu_dma(*part.dsp, deadline(part, part.done));
                }
                if (!moved) {
                    stop(*part.dsp);
                    return false;
                }
            }
            return true;
        };
        if (!run(slices)) return;
        for (auto &part : slices) if (part.live && part.done > part.total) part.dsp->budget_debt += part.done - part.total;
        if (end > apu.sample_ticks) {
            if (apu.se_control == 0x0f) {
                const unsigned __int128 scaled = static_cast<unsigned __int128>(end - apu.sample_ticks) * 48'000 + apu.sample_remainder;
                const u64 samples = static_cast<u64>(scaled / timing_hz);
                apu.sample_remainder = static_cast<u64>(scaled % timing_hz);
                const bool frame = samples + (apu.sample_counter & 31) >= 32;
                if (frame) switch_dsps(end);
                // The EP's frame is an AC-3 block, 256 samples: its output FIFO takes a block at a
                // time, 512 words, the rate the AC link drains. It starts every eighth APU frame
                // counted from the EP's release, the first in the release frame, so at its second
                // start the GP has just filled one half of each 512-sample ring: the EP reads that
                // half while the GP fills the other. The GP starts every frame.
                const bool ep_frame = frame && !(apu.ep_frames & 7);
                if (frame) ++apu.ep_frames;
                apu.sample_counter += static_cast<u32>(samples);
                // The voices render while the front end runs free or waits on a trap for the
                // driver; a front end the driver halted, to edit the lists, holds them.
                if (frame && apu_host.surround.age < ~0u) ++apu_host.surround.age;
                bool rendering;
                {
                    apu_state_lock state(*this);
                    struct walk_mark {
                        std::atomic<bool> &on;
                        explicit walk_mark(std::atomic<bool> &w) : on(w) { on.store(true, std::memory_order_seq_cst); }
                        ~walk_mark() { on.store(false, std::memory_order_release); }
                    } walking(apu_host.thread.walking);
                    const u32 method_mode = __atomic_load_n(&apu.front_end.control, __ATOMIC_SEQ_CST) & APU::reg::fe_method_mode;
                    rendering = frame && (method_mode == 0 || method_mode == APU::reg::fe_trapped);
                    if (rendering) {
                        // The GP gets the frame the voices rendered the frame before, a frame behind.
                        publish_voice_frame();
                        bool rendered;
                        {
                            const jsm::stall::scope timed("voice frame");
                            rendered = process_voice_frame();
                        }
                        if (!rendered) return;
                        // A trapped idle voice latches the front-end event.
                        apu_irq_changed();
                    }
                }
                if (frame && dsps_off) {
                    mix_without_dsps(rendering);
                    if (apu.gp.reset_control == 3 && !apu.gp.cpu.booted) answer_gp_mailbox(*this);
                }
                std::array<slice, 2> starting{};
                if (frame) for (u32 index = 0; auto *dsp : {&apu.gp, &apu.ep}) {
                    auto &part = starting[index++];
                    part.dsp = dsp;
                    if (dsp->reset_control != 3 || (dsp != &apu.gp && !ep_frame)) continue;
                    dsp->cpu.peripheral_status |= 2;
                    dsp->cpu.frame_wait = false;
                    dsp->census_second = static_cast<u32>(end / timing_hz);
                    if (dsp->jit) {
                        const jsm::stall::scope timed("DSP frame start (regions in, compiles)");
                        dsp->jit_frame_start();
                    }
                    if (dsp_frame_start && dsp->cpu.booted && dsp->cpu.stopped == DSP56300::core::fault::none) {
                        part.begin = end;
                        part.at_start = true;
                        part.live = true;
                        part.total = dsp_rate / clocks_per_instruction * (dsp == &apu.gp ? 32 : 256) / 48'000;
                    }
                }
                if (!run(starting)) return;
            }
            apu.sample_ticks = end;
        }
        if (end == now) break;
    } while (!apu_stopped());
}

bool core::choose_dsp_frame_start() {
    static const bool on = [] {
        bool start = WorkPool::physical_cores() <= 2;
        if (const char *v = test_env("XBOX_DSP_FRAME_START"); v && *v) start = std::strcmp(v, "0") != 0;
        if (console_diagnostics)
            std::fprintf(stderr, "[xbox-apu] the DSPs run %s (XBOX_DSP_FRAME_START=%d: %s)\n",
                         start ? "each frame's work as the frame starts" : "in step with board time", start ? 0 : 1,
                         start ? "in step" : "at frame starts");
        return start;
    }();
    return on;
}

bool core::bootstrap_apu() {
    if (!(apu_pci.command & 4)) return true;
    const u64 now = on_apu_thread() ? apu_host.thread.service_at : this->now();
    for (auto *dsp : {&apu.gp, &apu.ep}) {
        if (!dsp->cpu.bootstrap_pending) continue;
        scratch_reader reader{*this, *dsp};
        if (!dsp->bootstrap(&reader, read_scratch)) return false;
        dsp->cpu.observed_ticks = dsp->cpu.booted_at = now;
    }
    if (on_apu_thread()) return true;
    const u64 due = apu_deadline();
    schedule_deadline(due);
    cpu.refresh_scheduler_deadline();
    return true;
}

void core::switch_dsps(u64 now) {
    const std::array<DSP56300::core *, 2> dsps{&apu.gp, &apu.ep};
    const auto running = [](const DSP56300::core &dsp) { return dsp.reset_control == 3 && dsp.cpu.booted; };
    for (u32 n = 0; n < 2; ++n)
        if (dsp_held[n] && (dsps[n]->reset_control != 3 || dsps[n]->cpu.booted || dsps[n]->cpu.bootstrap_pending ||
                           dsps[n]->cpu.booted_at != dsp_held_boot[n])) dsp_held[n] = false;
    if (dsp_off_request.load(std::memory_order_relaxed)) {
        dsps_off.store(true, std::memory_order_relaxed);
        for (const auto *dsp : dsps) if (running(*dsp) && now < dsp->cpu.booted_at + dsp_setup_ticks()) return;
        const bool first = !dsp_held[0] && !dsp_held[1];
        bool held = false;
        for (u32 n = 0; n < 2; ++n) if (running(*dsps[n])) {
            dsps[n]->cpu.booted = false;
            dsp_held[n] = true;
            dsp_held_boot[n] = dsps[n]->cpu.booted_at;
            held = true;
        }
        if (held && first) dsp_held_phase = apu.ep_frames & 7;
        return;
    }
    if (dsp_held[0] || dsp_held[1]) {
        if ((apu.ep_frames & 7) != dsp_held_phase) return;
        for (u32 n = 0; n < 2; ++n) {
            auto &dsp = *dsps[n];
            if (dsp_held[n]) {
                dsp.cpu.booted = true;
                dsp.cpu.anchor_pending = true;
                dsp.budget_debt = 0;
            }
            dsp_held[n] = false;
        }
    }
    dsps_off.store(false, std::memory_order_relaxed);
}

void report_voice_census();
void core::report_dsp_census() const {
    const f64 seconds = static_cast<f64>(master_cycles) / static_cast<f64>(timing_hz);
    if (seconds <= 0 || !(console_diagnostics || DSP56300::core::host_logging())) return;
    report_voice_census();
    if (gp_mailbox_answers)
        std::fprintf(stderr, "[dsp-census] GP held: %llu DirectSound mailbox commands answered for it\n",
                     static_cast<unsigned long long>(gp_mailbox_answers));
    for (const auto *dsp : {&apu.gp, &apu.ep}) {
        if (DSP56300::core::host_logging()) {
            const char *name = dsp == &apu.gp ? "GP" : "EP";
            const auto where = [&](u32 offset) {
                char t[32];
                if (offset >= 0xff00) std::snprintf(t, sizeof t, "host %04x", offset);
                else if (offset >= 0xf000) std::snprintf(t, sizeof t, "FIFO reg %03x", offset & 0xfff);
                else if (dsp == &apu.gp && ((offset >= 0x3000 && offset < 0x4000) || (offset >= 0x5000 && offset < 0x6000)))
                    std::snprintf(t, sizeof t, "MIXBUF %03x", ((offset < 0x4000 ? offset - 0x3000 : offset - 0x5000) / 4));
                else if (offset < 0x4000) std::snprintf(t, sizeof t, "X:%04x", offset / 4);
                else if (offset >= 0x6000 && offset < 0x8000) std::snprintf(t, sizeof t, "Y:%04x", (offset - 0x6000) / 4);
                else std::snprintf(t, sizeof t, "P:%04x", (offset - 0xa000) / 4);
                return std::string(t);
            };
            for (const auto &[offset, w] : dsp->host_words)
                std::fprintf(stderr, "[apu-host] %s %s: %llu reads, %llu writes, %llu changes, first %06x last %06x\n", name,
                             where(offset).c_str(), static_cast<unsigned long long>(w.reads), static_cast<unsigned long long>(w.writes),
                             static_cast<unsigned long long>(w.changes), w.first, w.last);
            u32 shown = 0;
            for (const auto &e : dsp->host_order) {
                if (++shown > 1200) break;
                if (e[0] == 0x7fff0000u) std::fprintf(stderr, "[apu-host] %s #%u (frame waits: %u)\n", name, e[2], e[1]);
                else if (e[0] == 0x7fff0001u) std::fprintf(stderr, "[apu-host] %s #%u (booted from scratch)\n", name, e[2]);
                else std::fprintf(stderr, "[apu-host] %s #%u %s %s %06x\n", name, e[2], e[0] >> 31 ? "write" : "read ",
                                  where(e[0] & 0x7fffffff).c_str(), e[1]);
            }
        }
        if (!dsp->ran_instructions) continue;
        u64 hash = 1469598103934665603ull;
        for (u32 word : dsp->program) {
            hash ^= word;
            hash *= 1099511628211ull;
        }
        const DSP56300::JIT::statistics none{}, &s = dsp->jit ? dsp->jit->stats : none;
        std::fprintf(stderr, "[dsp-census] %s: %llu instructions in %.1f guest s (%.2f M a second, %.2f ticks each, %.2f in compiled code), %llu runs, "
                            "%llu compiled (%.1f instructions each, %.0f a second), %llu misses, %llu regions (%llu invalidated, "
                            "%.1f ms compiling), program %016llx revision %llu\n",
                     dsp == &apu.gp ? "GP" : "EP", static_cast<unsigned long long>(dsp->ran_instructions), seconds,
                     static_cast<f64>(dsp->ran_instructions) / seconds / 1e6, static_cast<f64>(dsp->run_tsc) / static_cast<f64>(dsp->ran_instructions),
                     static_cast<f64>(dsp->code_tsc) / static_cast<f64>(dsp->ran_instructions),
                     static_cast<unsigned long long>(dsp->run_calls),
                     static_cast<unsigned long long>(s.entries_run), s.entries_run ? static_cast<f64>(dsp->ran_instructions) / static_cast<f64>(s.entries_run) : 0.0,
                     static_cast<f64>(s.entries_run) / seconds, static_cast<unsigned long long>(s.misses), static_cast<unsigned long long>(s.regions),
                     static_cast<unsigned long long>(s.invalidations), static_cast<f64>(s.compile_ns) / 1e6, static_cast<unsigned long long>(hash),
                     static_cast<unsigned long long>(dsp->program_revision));
        DSP56300::JIT::report_regions(*dsp, dsp == &apu.gp ? "GP" : "EP", 12);
        DSP56300::JIT::report_profile(*dsp, dsp == &apu.gp ? "GP" : "EP", 30);
        if (dsp->window)
            std::fprintf(stderr, "[dsp-census] %s window: %llu unchecked accesses faulted, %llu regions compiled without them\n",
                         dsp == &apu.gp ? "GP" : "EP", static_cast<unsigned long long>(s.window_faults), static_cast<unsigned long long>(s.window_fallbacks));
        if (s.stale)
            std::fprintf(stderr, "[dsp-census] %s background compiles the program changed under before they went in: %llu (set aside)\n",
                         dsp == &apu.gp ? "GP" : "EP", static_cast<unsigned long long>(s.stale));
        if (s.chained)
            std::fprintf(stderr, "[dsp-census] %s regions handed over through the dispatch tables: %llu (%.0f a second, %.1f a run)\n",
                         dsp == &apu.gp ? "GP" : "EP", static_cast<unsigned long long>(s.chained), static_cast<f64>(s.chained) / seconds,
                         s.entries_run ? static_cast<f64>(s.chained) / static_cast<f64>(s.entries_run) : 0.0);
        if (s.exit_whys[1] + s.exit_whys[2] + s.exit_whys[3] + s.exit_whys[4]) {
            std::fprintf(stderr, "[dsp-census] %s runs back in C by the last exit (a second):", dsp == &apu.gp ? "GP" : "EP");
            for (u32 k = 0; k < s.exit_whys.size(); ++k)
                std::fprintf(stderr, " %s %.0f", DSP56300::JIT::exit_why_names[k], static_cast<f64>(s.exit_whys[k]) / seconds);
            std::fprintf(stderr, " (chainable: empty slot %.0f, held %.0f)\n", static_cast<f64>(s.chain_stub) / seconds, static_cast<f64>(s.chain_held) / seconds);
        }
#if defined(XBOX_DIAG)
        {
            const auto &accesses = dsp->host_accesses;
            std::fprintf(stderr, "[dsp-census] %s CPU accesses through the APU's window (reads/writes): X %llu/%llu, MIXBUF %llu/%llu, "
                                "Y %llu/%llu, P %llu/%llu (%.0f a second)\n", dsp == &apu.gp ? "GP" : "EP",
                         static_cast<unsigned long long>(accesses[0]), static_cast<unsigned long long>(accesses[4]), static_cast<unsigned long long>(accesses[1]), static_cast<unsigned long long>(accesses[5]),
                         static_cast<unsigned long long>(accesses[2]), static_cast<unsigned long long>(accesses[6]), static_cast<unsigned long long>(accesses[3]), static_cast<unsigned long long>(accesses[7]),
                         static_cast<f64>(accesses[0] + accesses[1] + accesses[2] + accesses[3] + accesses[4] + accesses[5] + accesses[6] + accesses[7]) / seconds);
        }
        {
            std::string calls;
            for (u32 k = 0; k < s.helpers.size(); ++k) if (s.helpers[k]) {
                char t[64];
                std::snprintf(t, sizeof t, " %s %.0f/s", DSP56300::JIT::helper_names[k], static_cast<f64>(s.helpers[k]) / seconds);
                calls += t;
            }
            std::vector<std::pair<u32, u64>> words(s.data_words.begin(), s.data_words.end());
            std::sort(words.begin(), words.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            for (size_t n = 0; n < words.size() && n < 8; ++n) {
                char t[64];
                std::snprintf(t, sizeof t, " %c:%06x %.0f/s", words[n].first >> 24 ? 'Y' : 'X', words[n].first & 0xffffff,
                              static_cast<f64>(words[n].second) / seconds);
                calls += n ? t : std::string(", data words") + t;
            }
            if (!calls.empty()) std::fprintf(stderr, "[dsp-census] %s helper calls:%s\n", dsp == &apu.gp ? "GP" : "EP", calls.c_str());
            std::string codes;
            for (u32 k = 0; k < s.register_writes.size(); ++k) if (s.register_writes[k]) {
                char t[40];
                std::snprintf(t, sizeof t, " %u:%.0f/s", k, static_cast<f64>(s.register_writes[k]) / seconds);
                codes += t;
            }
            if (!codes.empty())
                std::fprintf(stderr, "[dsp-census] %s control register writes by code:%s\n", dsp == &apu.gp ? "GP" : "EP", codes.c_str());
            std::vector<std::pair<u64, u64>> srw(s.sr_writes.begin(), s.sr_writes.end());
            std::sort(srw.begin(), srw.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            for (size_t n = 0; n < srw.size() && n < 10; ++n)
                std::fprintf(stderr, "[dsp-census] %s SR write: word %06llx, SR bits 8-23 %04llx -> %04llx, %.0f/s\n",
                             dsp == &apu.gp ? "GP" : "EP", static_cast<unsigned long long>(srw[n].first >> 40),
                             static_cast<unsigned long long>((srw[n].first >> 20) & 0xffff), static_cast<unsigned long long>(srw[n].first & 0xffff),
                             static_cast<f64>(srw[n].second) / seconds);
            std::vector<std::pair<u64, u64>> mw(s.m_writes.begin(), s.m_writes.end());
            std::sort(mw.begin(), mw.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            for (size_t n = 0; n < mw.size() && n < 12; ++n)
                std::fprintf(stderr, "[dsp-census] %s M write: word %06llx, M%llu = %06llx, %.0f/s\n", dsp == &apu.gp ? "GP" : "EP",
                             static_cast<unsigned long long>(mw[n].first >> 32), static_cast<unsigned long long>(((mw[n].first >> 24) & 0xff) - 32),
                             static_cast<unsigned long long>(mw[n].first & 0xffffff), static_cast<f64>(mw[n].second) / seconds);
        }
#endif
        std::string changes;
        u32 shown = 0;
        for (u32 s = 0; s < dsp->program_changes.size() && shown < 80; ++s) {
            const auto &change = dsp->program_changes[s];
            if (!change[0] && !change[1]) continue;
            char t[40];
            std::snprintf(t, sizeof t, " %u:%u/%u", s, change[0], change[1]);
            changes += t;
            ++shown;
        }
        if (!changes.empty())
            std::fprintf(stderr, "[dsp-census] %s program changes by guest second (s:words/regions set aside):%s\n",
                         dsp == &apu.gp ? "GP" : "EP", changes.c_str());
    }
}
}
