// audio_output_ring with frames wider than a stereo pair (the Xbox's 5.1: six samples a frame),
// and the stereo API it keeps for every other core.
#include <cstdio>
#include "helpers/audio_ring.h"

namespace {
int failures = 0, checks = 0;
void check(bool good, const char *label)
{
    ++checks;
    if (!good) { ++failures; std::printf("AUDIO RING FAIL: %s\n", label); }
}
// Frame k of a 6-channel test signal: channel c holds k*10+c.
void frame_of(u32 k, float *out) { for (u32 c = 0; c < 6; c++) out[c] = float(k * 10 + c); }
bool frame_is(const float *f, u32 k) { for (u32 c = 0; c < 6; c++) if (f[c] != float(k * 10 + c)) return false; return true; }
}

int main()
{
    {
        audio_output_ring ring;
        ring.init(8, 6);
        check(ring.channels == 6 && ring.capacity == 8 && !ring.queued(), "a 6-channel ring starts empty");
        float frames[6 * 10];
        for (u32 k = 0; k < 10; k++) frame_of(k, frames + k * 6);
        ring.push_frames(frames, 5);
        check(ring.queued() == 5 && ring.available() == 5, "frames count as one each");
        float out[6 * 8];
        check(ring.pop(out, 3) == 3 && frame_is(out, 0) && frame_is(out + 6, 1) && frame_is(out + 12, 2),
              "pop returns whole frames in order");
        // Through the wrap: 2 queued + 5 = 7, then 3 more of which 1 fits the ring's 8.
        ring.push_frames(frames + 5 * 6, 5);
        ring.push_frames(frames, 3);
        check(ring.queued() == 8, "a full ring takes what fits and drops the rest");
        bool order = ring.pop(out, 8) == 8;
        for (u32 k = 0; k < 8 && order; k++) order = frame_is(out + k * 6, k < 7 ? 3 + k : 0);
        check(order, "frames keep their order across the wrap");
        // keep_latest and drain count frames.
        ring.push_frames(frames, 6);
        ring.keep_latest(2);
        check(ring.queued() == 2 && ring.pop(out, 8) == 2 && frame_is(out, 4) && frame_is(out + 6, 5),
              "keep_latest keeps the newest frames");
        ring.push_frames(frames, 3);
        ring.drain();
        check(!ring.queued(), "drain empties the ring");
        // The stereo calls refuse a ring whose frames are not pairs.
        ring.push(1.0f, 2.0f);
        ring.push_many(frames, 2);
        check(!ring.queued(), "push and push_many leave a 6-channel ring alone");
        // A ramp in front of the read position rises to the first waiting frame, every channel.
        ring.push_frames(frames + 6 * 7, 1);
        float first[6];
        for (u32 c = 0; c < 6; c++) first[c] = ring.frame_before_read(0)[c];
        ring.prepend_ramp(first, 4);
        check(ring.queued() == 5 && ring.pop(out, 5) == 5, "a ramp adds its frames ahead of the waiting one");
        bool ramp = true;
        for (u32 i = 0; i < 4; i++)
            for (u32 c = 0; c < 6; c++) ramp &= out[i * 6 + c] == first[c] * float(i + 1) / 4.0f;
        check(ramp && frame_is(out + 24, 7), "the ramp rises on every channel to the frame after it");
        ring.destroy();
    }
    {
        // Stereo, as every core but the Xbox's 5.1 uses it.
        audio_output_ring ring;
        ring.init(4);
        check(ring.channels == 2, "the default ring is stereo");
        ring.push(1.0f, -1.0f);
        const float pairs[4]{2.0f, -2.0f, 3.0f, -3.0f};
        ring.push_many(pairs, 2);
        float out[8];
        check(ring.pop(out, 4) == 3 && out[0] == 1.0f && out[1] == -1.0f && out[4] == 3.0f && out[5] == -3.0f,
              "stereo push, push_many and pop are unchanged");
        ring.push(4.0f, -4.0f);
        ring.prepend_ramp(4.0f, -4.0f, 2);
        check(ring.pop(out, 4) == 3 && out[0] == 2.0f && out[1] == -2.0f && out[2] == 4.0f && out[4] == 4.0f,
              "the stereo ramp is unchanged");
        ring.destroy();
    }
    std::printf("Audio ring: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
