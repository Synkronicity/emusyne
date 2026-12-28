#pragma once

#ifdef JSM_VULKAN
#include <atomic>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "helpers/int.h"

// A Xenos draw dump (XBOX360_DUMP, or the 360 Render Inspector's capture: xenos_dump.h) run again on
// a command processor and renderer of its own, from the dump's inputs alone: each event's registers
// and shaders set, the RAM it read put back as the dump holds it, and its draw packet run
// (XENOS::core::draw): what the capture and renderer do with it now. EDRAM starts as the seeds
// beside the dump hold it (edram_seeds), where it has them. A dump that stopped the machine ends at
// that event: the replay says whether it stops there the same way, or draws it now. emusyne-headless's
// xenos-replay and the GUI's 360 Render Inspector run it.
struct xenos_replay_options {
    std::string dump;
    // EDRAM from "<dump>.seeds" (where there is one); draws of many triangles as their edges.
    bool seeds{true}, wireframe{};
    // Draws not run, by event (their registers and reads still set; resolves run): which draws make
    // what, by halves.
    std::vector<std::pair<size_t, size_t>> skip;
    // That event's shaders (their words), each texture fetch's constant, and the pixel shader's
    // float constants c0-c31 printed; and how its reads differ from what the replay left there.
    // XBOX360_REPLAY_SHOW=a,b-c,...: those events, each range's every one.
    std::vector<std::pair<long, long>> show;
    [[nodiscard]] bool showing(size_t n) const {
        for (const auto &[a, b] : show)
            if (static_cast<long>(n) >= a && static_cast<long>(n) <= b) return true;
        return false;
    }
    // A read inside a destination this replay resolved keeps the replay's bytes (what its own
    // resolves made), not the dumped run's.
    bool own_resolves{};
    // The command processor as the machine runs it in real time (async_resolves): resolves handed over and not
    // waited for, textures read from them decoded from the renderer's GPU copies, resolves kept on the GPU,
    // encodes put off; the live paths a game's draws take. sync (XBOX360_REPLAY_SYNC=1): every resolve waited
    // for and in RAM before the next command, textures read from RAM (as replays ran before 2026-12-14).
    bool sync{};
    // XBOX360_REPLAY_PICTURE=address,pitch,height: the surface each frame's picture is read from (an 8:8:8:8 one,
    // tiled), where the dump's front buffer is not the game's picture (0: the front buffer, else the last large
    // 8:8:8:8 resolve).
    u32 picture_address{}, picture_pitch{}, picture_height{};
    // The command processor's resolve and draw traces (XBOX360_RESOLVE_TRACE's).
    bool resolve_trace{}, draw_trace{};
    // An event a line, where given: its frame, what it was, and for a resolve its destination's
    // hash afterwards.
    FILE *results{};
    // Each frame's picture once its work is settled: the resolve into the surface the scan-out
    // shows, else, where the frame draws into the other of two buffers, its last 8:8:8:8 resolve of
    // at least 640x360. RGBA words (red in the low byte), rows top down.
    std::function<void(u64 frame, u32 width, u32 height, const std::vector<u32> &rgba)> frame_done;
    // Each 8:8:8:8 resolve's destination as a picture once it is in RAM (rows top down, red in the low
    // byte, its red and blue swap applied): its event, frame, address, size, and whether it is the
    // buffer the scan-out showed at that event.
    std::function<void(size_t event, u64 frame, u32 address, u32 width, u32 height, bool front, const std::vector<u32> &rgba)> resolve_done;
    // Every resolve's destination bytes as RAM holds them once it is done (any format): what a CPU
    // reading them sees.
    std::function<void(size_t event, u32 address, const u8 *bytes, u32 size)> resolve_bytes;
    // The first of the two passes of a replay that keeps its resolves (XBOX360_REPLAY_KEEP): by event, the 4 KB pages it
    // read whose dumped bytes are not what this replay's resolves left there: the CPU's, written since.
    std::map<size_t, std::vector<u32>> *cpu_pages{};
    // Set (from another thread) to stop between events.
    const std::atomic<bool> *cancel{};
};

struct xenos_replay_summary {
    u64 events{}, draws{}, resolves{}, frames{};
    // EDRAM seeded from the dump's seeds.
    bool seeded{};
    // Reads of what this replay's own resolves wrote (a later draw's texture from an earlier
    // resolve in the dump): their bytes, and those where the dumped run's differ from the replay's
    // (how far the replay strays from the console's run; 0 where it draws exactly what it drew).
    u64 own_reads{}, own_bytes{}, own_differ{};
    // Reads of RAM the dump did not give (XBOX360_REPLAY_PROTECT): each one the capture should have noted.
    u64 missed_reads{};
    // Why an event stopped the replay, where one did.
    std::string stopped;
};

// 0 done; 1 failed (`error`); 3 an event the dump ran stopped the replay (summary.stopped).
int xenos_replay_run(const xenos_replay_options &options, xenos_replay_summary &summary, std::string &error);
// The renderer's timing report (XBOX360_RENDER_TIMES) for a replay's passes (XBOX360_REPLAY_REPEAT): kept to
// once a pass, and printed and begun again at a pass's end (xenos_renderer_vk.cpp).
void xenos_render_times_quiet();
void xenos_render_times_pass(unsigned pass);
#endif
