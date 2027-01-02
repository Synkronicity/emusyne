#pragma once
#include "helpers/int.h"
#include <array>
#include <span>
namespace XBOX::APU::VOICE {
// A voice: the hardware keeps the sub-sample phase of its cursor and its filters' memories in the
// record: the PS bytes of CUR_PSL_START/CUR_PSH_SAMPLE and CUR_FSA..FSC by their names, in formats
// not yet known.
struct voice_state {
    u16 phase{};
    std::array<f32, 2> low{}, band{};
    u8 ssl_list{};
    std::array<f32, 96> hrtf_history{};
    std::array<std::array<f32, 3>, 2> past{};
    std::array<f32, 2> peq_low{}, peq_band{};
    std::array<f32, 8> route_gain{};
    bool gains{};
    std::array<std::array<f32, 2>, 2> i3dl2{};
    f32 pitch{};
    bool pitched{};
    std::array<f32, 2> dls2_f{}, peq_f{};
    bool dls2_set{}, peq_set{};
    std::array<std::array<f32, 31>, 2> hrtf_taps{};
    f32 hrtf_delay{};
    bool hrtf_set{};
    std::array<u16, 2> lfo_phase{}, lfo_wait{};
    bool lfo_set{};
};
using sample_reader = bool (*)(void *, u64, u8 *, u32);
using page_map = const u8 *(*)(void *, u64);
// A voice turned itself off at a one-shot buffer's end or when its amplitude envelope has
// released, for the board to notify the host. A stream voice also reports the SSL lists it
// finished, each for its own notifier. The first 64 voices are 3D voices.
struct voice_job {
    std::array<u32, 32> record{}; voice_state *state{}; bool ended{}; u8 ssl_done{}; bool three_d{};
#ifdef EMUSYNE_AUDIO_CAPTURE
    // The audio watch: a persisting stream that ran dry in this frame, and the samples it played first.
    bool starved{}; u8 played{};
#endif
};
// 3D voices: their routes 0-3 go to the four HRTF submixes, SET_HRTF_SUBMIXES, rather than to
// VBIN's bins, through the HRTF filter of the entry a voice names in the HRTF target table,
// CFG_HRTF_TARGET 15:0; FFFFh, none, leaves those routes silent. The HRTF headroom,
// SET_HRTF_HEADROOM, changes nothing a console showed.
struct three_d_setup { std::array<u8, 4> submixes{}; u8 headroom{}; u32 hrtf_table{}; };
bool render_frame(std::span<voice_job> jobs, std::array<i64, 1024> &mix, const std::array<u8, 32> &headroom,
                  void *context, sample_reader read, size_t &failed, sample_reader physical = nullptr, u32 ssl_table = 0,
                  const three_d_setup *three_d = nullptr, page_map map = nullptr, u32 *touched_bins = nullptr);
bool render_pcm(std::array<u32, 32> &record, std::array<i64, 1024> &mix,
                const std::array<u8, 32> &headroom, voice_state &state, bool &ended, void *context,
                sample_reader read);
}
