#include "ps1_bus.h"
#include "component/cpu/r3000/r3000.h"
#include "helpers/serialize/serialize.h"

#include <array>
#include <cstring>
#include <vector>

namespace PS1 {

enum SS_kinds {
    SS_console = 0,
    SS_cpu,
    SS_scheduler,
};

// The console section holds its parts as they lie in memory: any change of their layout is another version.
static constexpr u32 console_version = 3;

#define S(x) Sadd (state, &(x), sizeof(x))
#define L(x) Sload(state, &(x), sizeof(x))

namespace {
// The console section's parts are loaded whole, addresses and all: those of the program that made the state. What belongs to the
// running one is kept beside and put back.
class kept_members {
    std::vector<std::pair<void *, std::vector<u8>>> kept;
public:
    template<class T> void keep(T &member) {
        const u8 *const at = reinterpret_cast<const u8 *>(&member);
        kept.emplace_back(&member, std::vector<u8>(at, at + sizeof(T)));
    }
    ~kept_members() {
        for (const auto &[at, bytes] : kept) std::memcpy(at, bytes.data(), bytes.size());
    }
};
}

void core::save_state(serialized_state &state)
{
    state.version = save_state_version();
    state.opt.len = 0;

    state.new_section("console", SS_console, console_version);
    S(clock); S(IRQ_multiplexer); S(io); S(audio);
    S(already_scheduled); S(cycles_left);
    S(timers); S(sio0); S(sio1);
    S(gpu); S(spu); S(cdrom); S(mdec); S(dma); S(mem);
    const std::array<u8, 2> command = gpu.command_kind();
    S(command);
    if (gpu.display)
        for (u32 b = 0; b < 2; b++)
            if (gpu.display->output[b] && gpu.display->output_size[b])
                Sadd(state, gpu.display->output[b], gpu.display->output_size[b]);

    state.new_section("cpu", SS_cpu, 1);
    cpu.serialize(state);

    state.new_section("scheduler", SS_scheduler, 2);
    scheduler.serialize_stable(state);
}

void core::load_state(serialized_state &state, deserialize_ret &ret)
{
    state.iter.offset = 0;
    have_sched_section = false;
    u32 sched_off = 0;
    u32 sched_version = 0;

    for (const auto &sec : state.sections)
        if (sec.kind == SS_console && sec.version != console_version) {
            ret.success = 0;
            snprintf(ret.reason, sizeof(ret.reason), "made by an older version of the PlayStation");
            return;
        }

    for (auto &sec : state.sections) {
        state.iter.offset = sec.offset;
        switch (sec.kind) {
            case SS_console: {
                {
                    kept_members running;
                    running.keep(IRQ_multiplexer.clock);
                    running.keep(audio.output_ring);
                    for (auto &timer : timers) running.keep(timer.bus);
                    running.keep(sio0.bus);
                    running.keep(sio0.io.controller1); running.keep(sio0.io.controller2);
                    running.keep(sio0.io.mem1); running.keep(sio0.io.mem2);
                    running.keep(gpu.draw_tag); running.keep(gpu.rec); running.keep(gpu.disabled); running.keep(gpu.disabled_n);
                    running.keep(gpu.is_replay); running.keep(gpu.inspect_mode); running.keep(gpu.dbg);
                    running.keep(gpu.bus); running.keep(gpu.cur_output); running.keep(gpu.display_ptr); running.keep(gpu.display);
                    running.keep(gpu.gts);
                    running.keep(gpu.parse.tri_func); running.keep(gpu.parse.rect_func); running.keep(gpu.parse.line_func);
                    running.keep(spu.bus); running.keep(spu.fout);
                    for (auto &voice : spu.voices) running.keep(voice.bus);
                    running.keep(cdrom.bus); running.keep(cdrom.set_irq_ptr); running.keep(cdrom.set_irq_lvl);
                    running.keep(cdrom.pio_ptr); running.keep(cdrom.dd); running.keep(cdrom.data);
                    running.keep(mdec.bus);
                    running.keep(dma.bus);
                    for (auto &channel : dma.channels) running.keep(channel.bus);
                    running.keep(mem.pages); running.keep(mem.iopages);
                    L(clock); L(IRQ_multiplexer); L(io); L(audio);
                    L(already_scheduled); L(cycles_left);
                    L(timers); L(sio0); L(sio1);
                    L(gpu); L(spu); L(cdrom); L(mdec); L(dma); L(mem);
                }
                std::array<u8, 2> command{};
                L(command);
                gpu.command_set(command);
                if (gpu.display)
                    for (u32 b = 0; b < 2; b++)
                        if (gpu.display->output[b] && gpu.display->output_size[b])
                            Sload(state, gpu.display->output[b], gpu.display->output_size[b]);
                break;
            }
            case SS_cpu: cpu.deserialize(state); break;
            case SS_scheduler:
                have_sched_section = true;
                sched_off = sec.offset;
                sched_version = sec.version;
                break;
            default: break;
        }
    }

    scheduler.clear();
    register_scheduler_callbacks();
    if (have_sched_section) {
        if (sched_version != 2) {
            ret.success = 0;
            snprintf(ret.reason, sizeof(ret.reason), "unsupported PlayStation scheduler state version %u",
                sched_version);
            return;
        }
        state.iter.offset = sched_off;
        if (!scheduler.deserialize_stable(state)) {
            ret.success = 0;
            snprintf(ret.reason, sizeof(ret.reason), "PlayStation scheduler callback identity is unavailable");
            return;
        }
    } else {
        schedule_frame(0, 0);
    }

    ret.success = 1;
    ret.reason[0] = 0;
}

#undef S
#undef L
}
