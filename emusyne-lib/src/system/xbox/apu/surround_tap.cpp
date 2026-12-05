#include "../xbox_bus.h"
#include "helpers/audio_ring.h"
#include "helpers/report_unmodelled.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace XBOX {
namespace {
void surround_node(void *opaque, u32 control, u32 base, u32 size, u32 count, u32 offset, const u32 *words, u32 n) {
    auto &tap = static_cast<core *>(opaque)->apu_host.surround;
    const u32 format = (control >> 10) & 7, buffer = (control >> 5) & 15;
    const bool channel = (control & 2) && !(control & 1) && buffer == 14 && format == 6 && size == 0x7ff && count == 32 &&
                       offset == 0 && n == 32;
    if (!channel || tap.nodes >= 6) {
#ifdef EMUSYNE_AUDIO_CAPTURE
        if (auto &watch = static_cast<core *>(opaque)->apu_host.watch; tap.nodes && watch.live && watch.chain_lines.pass())
            audio_watch::note("xbox: frame %llu: a node that is not a 5.1 channel's (control %x, size %x, count %u) ended the "
                              "5.1 chain after %u nodes: no block sent", static_cast<unsigned long long>(watch.frame),
                              control, size, count, tap.nodes);
#endif
        tap.nodes = 0;
        return;
    }
    for (u32 k = 0; k < 32; ++k) tap.words[tap.nodes][k] = static_cast<f32>(static_cast<i32>(words[k] << 8) >> 8) / 8388608.0f;
    tap.base[tap.nodes++] = base;
}

// The EP's encoder filters each channel before it codes it, as DirectSound's parameter block at X:BC0
// asks (DOLBY overlay 2 packs it for the filter stage): word 10 bit 0, the LFE through Y:800's four
// sections (an 8th-order elliptic lowpass at 120 Hz, A/52 8.2.1.3); word 9 bit 0, the other five
// through three sections at Y:814 + 15 (n - 7), n = word 8's bandwidth class, at most 9. DirectSound's
// Dolby Digital asks for the LFE's alone. A section is stored a1/2, a2, b0, b1/2, b2 (Q23):
// y = b0 x + b1 x1 + b2 x2 - a1 y1 - a2 y2.
void encoder_input_filters(core &board, std::array<f32, 32 * 6> &frames) {
    const auto &ep = board.apu.ep;
    if (ep.x[0xbc0] != 0x18) return;
    const auto run = [&](u32 channel, u32 rom, u32 sections) {
        std::array<f64, 32> v;
        for (u32 k = 0; k < 32; ++k) v[k] = frames[k * 6 + channel];
        for (u32 s = 0; s < sections; ++s) {
            const auto q = [&](u32 n) { return static_cast<f64>(static_cast<i32>(ep.y_rom[rom - 0x800 + s * 5 + n] << 8) >> 8) * (1.0 / 8388608.0); };
            const f64 a1 = 2 * q(0), a2 = q(1), b0 = q(2), b1 = 2 * q(3), b2 = q(4);
            auto &[x1, x2, y1, y2] = board.apu_host.surround.filter[channel][s];
            for (f64 &x : v) {
                const f64 y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
                x2 = x1;
                x1 = x;
                y2 = y1;
                y1 = y;
                x = y;
            }
        }
        for (u32 k = 0; k < 32; ++k) frames[k * 6 + channel] = static_cast<f32>(v[k]);
    };
    if (ep.x[0xbca] & 1) {
        if (ep.has_y_rom()) {
            run(5, 0x800, 4);
        } else {
            struct sos_section { f64 b0, b1, b2, a1, a2; };
            static constexpr std::array<sos_section, 4> lfe_butterworth_120hz{{
                {6.149531626834221e-05, 0.00012299063253668442, 6.149531626834221e-05, -1.9936440506040929, 0.99389003186916625},
                {6.1150131450622084e-05, 0.00012230026290124417, 6.1150131450622084e-05, -1.9824533502391473, 0.98269795076494981},
                {6.0888545207621553e-05, 0.00012177709041524311, 6.0888545207621553e-05, -1.973972869306222, 0.97421642348705262},
                {6.0747906948168462e-05, 0.00012149581389633692, 6.0747906948168462e-05, -1.9694134549270443, 0.96965644655483685},
            }};
            std::array<f64, 32> v;
            for (u32 k = 0; k < 32; ++k) v[k] = frames[k * 6 + 5];
            for (u32 s = 0; s < 4; ++s) {
                const auto &[b0, b1, b2, a1, a2] = lfe_butterworth_120hz[s];
                auto &[x1, x2, y1, y2] = board.apu_host.surround.filter[5][s];
                for (f64 &x : v) {
                    const f64 y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
                    x2 = x1;
                    x1 = x;
                    y2 = y1;
                    y1 = y;
                    x = y;
                }
            }
            for (u32 k = 0; k < 32; ++k) frames[k * 6 + 5] = static_cast<f32>(v[k]);
        }
    }
    if (ep.has_y_rom() && (ep.x[0xbc9] & 1)) {
        const u32 n = std::min(ep.x[0xbc8] & 15, 9u);
        if (n < 7) report_unmodelled("Xbox APU", "Dolby Digital encoder bandwidth lowpass below class 7 (read below Y:814)", n);
        else for (u32 c = 0; c < 5; ++c) run(c, 0x814 + 15 * (n - 7), 3);
    }
}

// six rings, bases b to b+2800h, make a 5.1 frame set (or two rings, 800h apart, for 2ch stereo XTC).
void surround_chain_end(void *opaque) {
    auto &board = *static_cast<core *>(opaque);
    auto &tap = board.apu_host.surround;
    const u32 nodes = tap.nodes;
    tap.nodes = 0;
    if (nodes == 2 && !board.has_external_ep_rom && board.audio_ring && board.audio_ring->channels == 2) {
        const u32 first = std::min(tap.base[0], tap.base[1]);
        std::array<i32, 2> slot{-1, -1};
        for (u32 node = 0; node < 2; ++node) {
            const u32 step = tap.base[node] - first;
            if (step % 0x800 || step / 0x800 >= 2 || slot[step / 0x800] >= 0) return;
            slot[step / 0x800] = static_cast<i32>(node);
        }
        tap.age = 0;
        std::array<f32, 32 * 2> stereo;
        for (u32 k = 0; k < 32; ++k) {
            stereo[k * 2 + 0] = tap.words[static_cast<u32>(slot[0])][k];
            stereo[k * 2 + 1] = tap.words[static_cast<u32>(slot[1])][k];
        }
        board.audio_ring->push_frames(stereo.data(), 32);
        return;
    }
#ifdef EMUSYNE_AUDIO_CAPTURE
    auto &watch = board.apu_host.watch;
    if (nodes && nodes != 6 && board.audio_ring && board.audio_ring->channels == 6 && watch.live && watch.chain_lines.pass())
        audio_watch::note("xbox: frame %llu: the 5.1 chain ended with %u nodes: no block sent",
                          static_cast<unsigned long long>(watch.frame), nodes);
#endif
    if (nodes != 6) return;
    const u32 first = *std::min_element(tap.base.begin(), tap.base.end());
    std::array<i32, 6> slot{-1, -1, -1, -1, -1, -1};
    for (u32 node = 0; node < 6; ++node) {
        const u32 step = tap.base[node] - first;
        if (step % 0x800 || step / 0x800 >= 6 || slot[step / 0x800] >= 0) {
#ifdef EMUSYNE_AUDIO_CAPTURE
            if (watch.live && watch.chain_lines.pass())
                audio_watch::note("xbox: frame %llu: the 5.1 chain's six rings are not 800h apart: no block sent",
                                  static_cast<unsigned long long>(watch.frame));
#endif
            return;
        }
        slot[step / 0x800] = static_cast<i32>(node);
    }
    tap.age = 0;
    if (!board.audio_ring || (board.audio_ring->channels != 6 && board.audio_ring->channels != 2)) return;
    std::array<f32, 32 * 6> frames;
    for (u32 k = 0; k < 32; ++k)
        for (u32 c = 0; c < 6; ++c) frames[k * 6 + c] = tap.words[static_cast<u32>(slot[c])][k];
    encoder_input_filters(board, frames);
    if (board.audio_ring->channels == 6) {
#ifdef EMUSYNE_AUDIO_CAPTURE
        // A step where this block joins the last one, far larger than any inside it: the second difference there,
        // by channel. Music has its own steps, and those are no larger at a block's edge than within it.
        {
            static constexpr const char *names[6]{"L", "C", "R", "Ls", "Rs", "LFE"};
            u32 worst = 6;
            f32 worst_step = 0.0f, worst_inside = 0.0f;
            for (u32 c = 0; c < 6 && watch.have_tail; ++c) {
                const f32 step = std::abs(frames[c] - 2.0f * watch.tail[6 + c] + watch.tail[c]);
                f32 inside = 0.0f;
                for (u32 k = 2; k < 32; ++k)
                    inside = std::max(inside, std::abs(frames[k * 6 + c] - 2.0f * frames[(k - 1) * 6 + c] + frames[(k - 2) * 6 + c]));
                if (step > 0.12f && step > 4.0f * inside && step > worst_step) {
                    worst = c;
                    worst_step = step;
                    worst_inside = inside;
                }
            }
            if (worst < 6 && watch.step_lines.pass()) {
                const auto &w = board.apu_host.dsps;
                audio_watch::note("xbox: STEP into the 5.1 block of frame %llu, %s: %.3f (%.3f at most inside it): last block "
                                  "ended %.4f %.4f, this one starts %.4f %.4f; block %u of the frame, %s, DSP thread %lld frames "
                                  "behind; voice off/pause/release by frame, this one then back: %u/%u/%u %u/%u/%u %u/%u/%u %u/%u/%u %u/%u/%u; ring pos %u "
                                  "(%u more since the last line)",
                                  static_cast<unsigned long long>(watch.frame), names[worst], worst_step, worst_inside,
                                  watch.tail[worst], watch.tail[6 + worst], frames[worst], frames[6 + worst], watch.blocks + 1,
                                  watch.mixed_now ? "new voice mix" : "NO new voice mix",
                                  w.enabled ? static_cast<long long>(w.frames_posted - w.frames_run) : 0ll,
                                  audio_watch::voice_offs.load(std::memory_order_relaxed),
                                  audio_watch::voice_pauses.load(std::memory_order_relaxed),
                                  audio_watch::voice_releases.load(std::memory_order_relaxed),
                                  watch.methods_before[0][0], watch.methods_before[0][1], watch.methods_before[0][2],
                                  watch.methods_before[1][0], watch.methods_before[1][1], watch.methods_before[1][2],
                                  watch.methods_before[2][0], watch.methods_before[2][1], watch.methods_before[2][2],
                                  watch.methods_before[3][0], watch.methods_before[3][1], watch.methods_before[3][2],
                                  board.audio_ring->write_pos.load(std::memory_order_relaxed), watch.step_lines.take_held());
            }
            for (u32 c = 0; c < 12; ++c) watch.tail[c] = frames[30 * 6 + c];
            watch.have_tail = true;
            ++watch.blocks;
        }
#endif
        board.audio_ring->push_frames(frames.data(), 32);
        return;
    }
    std::array<f32, 32 * 2> stereo;
    for (u32 k = 0; k < 32; ++k)
        audio_frame_to_stereo(&frames[k * 6], 6, stereo[k * 2], stereo[k * 2 + 1]);
    board.audio_ring->push_frames(stereo.data(), 32);
}
}

#ifdef EMUSYNE_AUDIO_CAPTURE
// A GP frame starts: what the one before it did. On the thread that runs the DSPs.
void core::watch_dsp_frame(bool ep_frame) {
    auto &watch = apu_host.watch;
    const unsigned long long frame = watch.frame;
    const u32 pos = audio_ring ? audio_ring->write_pos.load(std::memory_order_relaxed) : 0;
    for (u32 index = 0; auto *dsp : {&apu.gp, &apu.ep}) {
        const u32 n = index++;
        if (dsp->reset_control != 3 || !dsp->cpu.booted || dsp->cpu.stopped != DSP56300::core::fault::none || (n && !ep_frame))
            continue;
        if (dsp->cpu.frame_wait) {
            watch.busy_run[n] = 0;
            continue;
        }
        ++watch.busy_run[n];
        if (watch.busy_lines[n].pass())
            audio_watch::note("xbox: the %s was still at work on its last frame when frame %llu started (%u frames in a row, "
                              "%u more since the last line); ring pos %u", n ? "EP" : "GP", frame, watch.busy_run[n],
                              watch.busy_lines[n].take_held(), pos);
    }
    if (audio_ring && audio_ring->channels == 6 && apu.gp.observer.opaque) {
        if (watch.blocks) {
            if (!watch.live) audio_watch::note("xbox: 5.1 blocks start at frame %llu; ring pos %u", frame, pos);
            else if (watch.silent_frames)
                audio_watch::note("xbox: 5.1 blocks again at frame %llu after %u frames without; ring pos %u", frame,
                                  watch.silent_frames, pos);
            if (watch.blocks > 1)
                audio_watch::note("xbox: frame %llu sent %u 5.1 blocks, not one; ring pos %u", frame, watch.blocks, pos);
            watch.live = true;
            watch.silent_frames = 0;
        } else if (watch.live) {
            if (!watch.silent_frames++) audio_watch::note("xbox: frame %llu sent NO 5.1 block; ring pos %u", frame, pos);
            if (watch.silent_frames > 96) {
                audio_watch::note("xbox: 5.1 blocks stopped (none for %u frames)", watch.silent_frames);
                watch.live = false;
                watch.silent_frames = 0;
                watch.have_tail = false;
            }
        }
        if (const u32 stereo = watch.stereo_frames.exchange(0, std::memory_order_relaxed);
            stereo && watch.live && watch.stereo_lines.pass())
            audio_watch::note("xbox: %u stereo frames from the AC link went into the 5.1 ring during frame %llu (tap age %u); "
                              "ring pos %u (%u more since the last line)", stereo, frame, apu_host.surround.age, pos,
                              watch.stereo_lines.take_held());
    }
    for (u32 k = 3; k; --k) watch.methods_before[k] = watch.methods_before[k - 1];
    watch.methods_before[0] = {audio_watch::voice_offs.exchange(0, std::memory_order_relaxed),
                               audio_watch::voice_pauses.exchange(0, std::memory_order_relaxed),
                               audio_watch::voice_releases.exchange(0, std::memory_order_relaxed)};
    watch.blocks = 0;
    ++watch.frame;
}

// The voices a hold kept from a frame's start render: once the driver lets them go, or at the next frame's start
// before that frame hands the GP its mix. Either is in time; a hold still on at the next start makes the GP mix the
// frame before again (watch_voice_mix says so). On the thread that posts the frames.
void core::watch_owed_render(bool at_frame_start) {
    auto &watch = apu_host.watch;
    if (watch.owed_lines.pass())
        audio_watch::note("xbox: the voices the driver held at a frame's start rendered %s (%u more since the last line)",
                          at_frame_start ? "at the next frame's start, before the GP got its mix (in time)"
                                         : "once it let them go (in time)",
                          watch.owed_lines.take_held());
}

// A frame is given to the GP: with the voices' new mix, or with none, when the GP mixes the last one again. One
// line for each run of frames without, when it ends. On the thread that posts the frames.
void core::watch_voice_mix(u64 frame, bool mixed, bool rendering) {
    auto &watch = apu_host.watch;
    if (!mixed) {
        if (!watch.unmixed_run++) {
            watch.unmixed_first = frame;
            watch.unmixed_held = !rendering;
        }
        return;
    }
    if (!watch.unmixed_run) return;
    if (watch.unmixed_lines.pass())
        audio_watch::note("xbox: %u GP frame%s from %llu had no new voice mix (%s): the GP ran on the last one again "
                          "(%u more runs since the last line)", watch.unmixed_run, watch.unmixed_run == 1 ? "" : "s",
                          static_cast<unsigned long long>(watch.unmixed_first),
                          watch.unmixed_held ? "the driver held the voices" : "the voice frame was not ready",
                          watch.unmixed_lines.take_held());
    watch.unmixed_run = 0;
}
#endif

void core::attach_surround_tap() {
    dsp_join();
    apu_host.surround = {};
    if (audio_ring && (audio_ring->channels == 6 || audio_ring->channels == 2))
        apu.gp.observer = {this, surround_node, surround_chain_end};
    else apu.gp.observer = {};
}
}
