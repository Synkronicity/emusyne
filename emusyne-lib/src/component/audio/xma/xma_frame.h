#pragma once
// An XMA stream's frame decoder: WMA Pro as the Xbox 360's XMA decoder uses it. An XMA frame is a
// run of bits (not byte-aligned, often across packets) that decodes to 512 samples of each of its
// stream's one or two channels; its first 15 bits are its length in bits, its last bit says
// whether another frame follows in the same packet. XMA fixes what a WMA Pro stream's header
// would choose: 16-bit samples, frames prefixed with their length, a dynamic range byte in each,
// and a frame cut into at most four subframes (512, 256 or 128 samples).
//
// The decoding: the frame's tiling (each channel's subframes), then each subframe's scale
// factors, coefficients (vector-coded, then run-level), an optional mid/side transform, the
// inverse quantisation, an inverse MDCT, and a sine window overlapped with the block before. A
// frame's output runs 256 samples behind its own span: the last block's second half waits on the
// next frame's first block for its window.
#include <cstddef>

#include "helpers/int.h"

namespace XMA {

constexpr u32 FRAME_SAMPLES = 512;
constexpr u32 SUBFRAME_SAMPLES = 128;
constexpr u32 MAX_BANDS = 29;

struct stream {
    // For a sample rate (24000, 32000, 44100 or 48000: the band edges depend on it) and 1 or 2
    // channels; the overlap from earlier frames cleared.
    void reset(u32 rate, u32 channels);
    // The overlap cleared alone (a stream started again).
    void clear();

    // One frame: its bits from bit `first` of `data` on (its length field first), with `available`
    // bits there to read. Writes FRAME_SAMPLES samples of each channel to `out` (nominally within
    // [-1, 1]) and sets `length` (the frame's bits) and `more` (its last bit). False where the
    // frame is broken: `why` says how, `out` is silence and the overlap is cleared.
    bool decode(const u8 *data, u64 first, u64 available, float out[2][FRAME_SAMPLES], u32 &length, bool &more,
                char *why, size_t why_size);

    u32 rate{}, channels{};

    // What a frame leaves for the next: for each channel the samples already finished past the
    // frame's output (its line's first 256, those the next frame overwrites zeroed), the last
    // block's second half, and the scale factors and step a later frame may still read. A fixed
    // layout, unused parts zero, so equal states are equal bytes (the cache hashes them).
    struct carry {
        struct channel_carry {
            float line[FRAME_SAMPLES / 2];
            float tail[FRAME_SAMPLES];
            u32 tail_length;
            i32 saved[2][MAX_BANDS];
            u32 newest, sent_size;
            i32 step;
        } ch[2];
    };
    void save(carry &out) const;
    void load(const carry &in);

    // Per block size (512, 256, 128 samples): its scale factor bands' edges in coefficients, and
    // for each band the band of each other size holding its centre (scale factors carried over).
    struct layout {
        u32 bands{};
        u16 edge[MAX_BANDS + 1]{};
        u8 band_in[3][MAX_BANDS]{};
    } sizes[3];

    struct channel {
        // This frame's subframes: their lengths, how many, and how far decoding has got.
        u16 length[4]{};
        u32 count{}, next{}, done{};
        // Scale factors: the two saved sets (the newest at `newest`), the block size they were
        // sent for, and whether any were sent yet this frame.
        i32 saved[2][MAX_BANDS]{};
        u32 newest{}, sent_size{};
        bool sent{};
        i32 factors[MAX_BANDS]{};
        i32 step{}, max_factor{}, quant{};
        bool transmit{};
        u32 vector_coefs{};
        float coef[FRAME_SAMPLES]{};
        // The time line: index i is sample i - 256 of the frame being decoded; and the last
        // block's second half (its inverse MDCT, not yet windowed), `tail_length` samples.
        float line[FRAME_SAMPLES + FRAME_SAMPLES / 2]{};
        float tail[FRAME_SAMPLES]{};
        u32 tail_length{FRAME_SAMPLES};
    } ch[2];
};

} // namespace XMA
