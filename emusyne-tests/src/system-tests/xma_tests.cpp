// The XMA decoder (component/audio/xma, system/xbox360/xbox360_xma): frames built here bit by
// bit from known coefficients, decoded, and compared with a reference worked out independently
// (a direct inverse MDCT in double precision, each block's whole window on one time line); then
// the same frames in packets behind a context, served into an output ring. Planted faults (a
// flipped bit, a wrong length, a cut-off frame, a broken packet chain) must be caught.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>

#include "component/audio/xma/xma_frame.h"
#include "component/audio/xma/xma_tables.h"
#include "system/xbox360/xbox360_xma.h"

namespace {
int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}
using namespace XMA::tables;

// Bits most significant first.
struct writer {
    std::vector<u8> bits;
    void put(u32 value, u32 n) {
        for (u32 i = n; i-- > 0;) bits.push_back((value >> i) & 1);
    }
    // A codebook's code for a symbol: the codes run from zero in table order, each the last plus
    // 2^(32 - its length).
    void code(const code *book, u32 n, u32 symbol) {
        u64 c = 0;
        for (u32 i = 0; i < n; ++i) {
            if (book[i].symbol == symbol) {
                put(static_cast<u32>(c >> (32 - book[i].length)), book[i].length);
                return;
            }
            c += 1ull << (32 - book[i].length);
        }
        std::printf("FAIL: no code for symbol %u\n", symbol);
        ++failures;
    }
    size_t size() const { return bits.size(); }
    std::vector<u8> bytes(size_t from = 0) const {
        std::vector<u8> out((bits.size() - from + 7) / 8 + 8, 0);
        for (size_t i = from; i < bits.size(); ++i)
            if (bits[i]) out[(i - from) / 8] |= static_cast<u8>(0x80 >> ((i - from) % 8));
        return out;
    }
};

// A codebook's lengths fill its tree exactly (sum of 2^-length is 1).
bool complete(const code *book, u32 n) {
    u64 sum = 0;
    for (u32 i = 0; i < n; ++i) sum += 1ull << (32 - book[i].length);
    return sum == (1ull << 32);
}

// The bands of a block of `len` at 48 kHz, as the format defines them.
u32 band_count(u32 len, u32 rate) {
    u32 edges[30]{}, band = 1;
    for (u32 x = 0; x < 28 && edges[band - 1] < len; ++x) {
        const u32 e = ((len * 2 * critical_freq[x]) / rate + 2) & ~3u;
        if (e > edges[band - 1]) edges[band++] = e;
        if (e >= len) break;
    }
    return band - 1;
}

// A coefficient to send: its position and signed integer value.
struct coef {
    u32 at;
    i32 value;
};

// One subframe's coefficients for a channel: the first four by a vec4 code (values 0-15), then
// run-level with an escape for each other one (run bits: none, 2-bit, or long), then the end.
void put_coefs(writer &w, u32 len, const std::vector<coef> &cs) {
    w.put(0, 1); // run-level set 0
    // The first four by one vec4 code: all values must be within 0-15 there.
    u32 nib[4]{};
    for (const coef &c : cs)
        if (c.at < 4) nib[c.at] = static_cast<u32>(std::abs(c.value));
    w.code(vec4, 127, ((nib[0] << 12) | (nib[1] << 8) | (nib[2] << 4) | nib[3]) + 1);
    for (u32 k = 0; k < 4; ++k)
        for (const coef &c : cs)
            if (c.at == k && c.value) w.put(c.value > 0, 1);
    // Zeros in that group switch to run-level (more than len/256 of them in a row); the tests
    // groups have enough of them.
    u32 at = 4;
    for (const coef &c : cs) {
        if (c.at < 4) continue;
        const u32 run = c.at - at;
        if (run == 0 && std::abs(c.value) == coef0_level[2] && coef0_run[2] == 0) {
            w.code(coef0, 272, 2);
        } else {
            w.code(coef0, 272, 0); // escape
            const u32 level = static_cast<u32>(std::abs(c.value));
            w.put(0, 1); // an 8-bit large value
            w.put(level, 8);
            if (run == 0) {
                w.put(0, 1);
            } else if (run <= 4) {
                w.put(1, 1);
                w.put(0, 1);
                w.put(run - 1, 2);
            } else {
                w.put(1, 1);
                w.put(1, 1);
                w.put(0, 1);
                u32 nb = 0;
                while ((1u << nb) < len) ++nb;
                w.put(run - 4, nb);
            }
        }
        w.put(c.value > 0, 1);
        at = c.at + 1;
    }
    if (at < len) w.code(coef0, 272, 1); // the end, unless the last coefficient was the block's last
}

struct channel_plan {
    std::vector<std::vector<coef>> subframes; // each subframe's coefficients (empty: none sent)
};

// A frame: every channel the same tiling (`lengths`); in each subframe, each channel's
// coefficients; quantisation step `step6`; scale factors all equal (45 at step 1) in the first
// subframe and carried over after; mid/side on all bands where `mid_side`. Returns the frame's
// bits (its length field filled in).
writer build_frame(u32 channels, const std::vector<u32> &lengths, const std::vector<channel_plan> &plan, i32 step6,
                   bool mid_side, bool more, u32 fill_bits = 0) {
    writer w;
    w.put(0, 15); // the length, filled in at the end
    w.put(1, 1);  // every channel the same tiling
    u32 level = 0;
    for (u32 len : lengths) {
        if (level != 384) {
            if (len == 512) w.put(0, 1);
            else {
                w.put(1, 1);
                w.put(len == 128, 1);
            }
        }
        level += len;
    }
    if (channels > 1) w.put(0, 1); // no post-processing
    w.put(0x80, 8);                // dynamic range
    w.put(0, 1);                   // no trims
    for (size_t s = 0; s < lengths.size(); ++s) {
        const u32 len = lengths[s];
        if (fill_bits && s == 0) {
            w.put(1, 1);
            w.put(0, 2);
            u32 nb = 0;
            while ((1u << nb) <= fill_bits - 1) ++nb;
            w.put(nb, 4);
            w.put(fill_bits - 1, nb);
            for (u32 i = 0; i < fill_bits; ++i) w.put(i & 1, 1);
        } else {
            w.put(0, 1);
        }
        w.put(0, 1); // reserved
        if (channels > 1) {
            w.put(0, 1);
            if (mid_side) {
                w.put(0, 1); // mid/side
                w.put(1, 1); // on all bands
            } else {
                w.put(1, 1);
                w.put(0, 1); // none
            }
        }
        bool any = false;
        for (u32 c = 0; c < channels; ++c) {
            const bool t = !plan[c].subframes[s].empty();
            w.put(t, 1);
            any |= t;
        }
        if (any) {
            w.put(0, 1); // vector-coded count not sent
            w.put(static_cast<u32>(step6) & 63, 6);
            if (channels > 1) {
                w.put(0, 3); // modifier length
                for (u32 c = 0; c < channels; ++c) w.put(0, 1);
            }
            for (u32 c = 0; c < channels; ++c) {
                if (s == 0) {
                    w.put(0, 2); // step 1
                    for (u32 b = 0; b < band_count(len, 48000); ++b) w.code(scale, 121, 60);
                } else {
                    w.put(0, 1); // carried over
                }
            }
            for (u32 c = 0; c < channels; ++c)
                if (!plan[c].subframes[s].empty()) put_coefs(w, len, plan[c].subframes[s]);
        }
    }
    w.put(0, 1); // the unread bit
    w.put(more, 1);
    const u32 length = static_cast<u32>(w.size());
    for (u32 i = 0; i < 15; ++i) w.bits[i] = (length >> (14 - i)) & 1;
    return w;
}

// The reference: each block's whole inverse MDCT (direct, double), its whole window from its
// neighbours' sizes, added on one time line; frame k's output is [512k - 256, 512k + 256).
struct reference {
    std::vector<double> line[2];
    reference() {
        line[0].assign(512 * 8, 0);
        line[1].assign(512 * 8, 0);
    }
    // A block at frame time `start` (from the first frame's start), `n` long, between blocks of
    // `prev` and `next`; X its dequantised coefficients.
    void block(u32 ch, i32 start, u32 n, u32 prev, u32 next, const std::vector<double> &X) {
        const double pi = 3.14159265358979323846;
        const u32 wl = std::min(prev, n), wr = std::min(next, n);
        for (u32 i = 0; i < 2 * n; ++i) {
            double y = 0;
            for (u32 k = 0; k < n; ++k) y += X[k] * std::cos(pi / n * (i + 0.5 + n / 2.0) * (k + 0.5));
            double win;
            const double a = n / 2.0 - wl / 2.0, b = n / 2.0 + wl / 2.0, c = 1.5 * n - wr / 2.0, d = 1.5 * n + wr / 2.0;
            if (i < a) win = 0;
            else if (i < b) win = std::sin((i - a + 0.5) * pi / (2.0 * wl));
            else if (i < c) win = 1;
            else if (i < d) win = std::cos((i - c + 0.5) * pi / (2.0 * wr));
            else win = 0;
            line[ch][static_cast<size_t>(start - static_cast<i32>(n / 2) + static_cast<i32>(i) + 256)] += y * win;
        }
    }
    double at(u32 ch, u32 frame, u32 i) const { return line[ch][frame * 512 + i]; }
};

std::vector<double> dequantise(u32 n, const std::vector<coef> &cs, i32 quant) {
    std::vector<double> X(n, 0);
    // The format's inverse MDCT is the textbook one negated: -2/N.
    const double g = -std::pow(10.0, quant / 20.0) * 2.0 / n / 32768.0;
    for (const coef &c : cs) X[c.at] = c.value * g;
    return X;
}

double worst(const float out[2][512], const reference &ref, u32 channels, u32 frame, double &peak) {
    double worst_diff = 0;
    for (u32 c = 0; c < channels; ++c)
        for (u32 i = 0; i < 512; ++i) {
            worst_diff = std::max(worst_diff, std::fabs(out[c][i] - ref.at(c, frame, i)));
            peak = std::max(peak, std::fabs(ref.at(c, frame, i)));
        }
    return worst_diff;
}

bool decode(XMA::stream &s, const writer &w, float out[2][512], bool &more) {
    const std::vector<u8> b = w.bytes();
    u32 length;
    char why[160]{};
    const bool ok = s.decode(b.data(), 0, w.size(), out, length, more, why, sizeof why);
    if (ok) check(length == w.size(), "the frame's length as built");
    else if (std::getenv("XMA_TEST_VERBOSE")) std::printf("  decode: %s\n", why);
    return ok;
}

// Frames that compare: true where every frame matches the reference.
bool mono_case(const std::vector<writer> &frames, const reference &ref) {
    XMA::stream s;
    s.reset(48000, 1);
    bool all = true;
    for (u32 f = 0; f < frames.size(); ++f) {
        float out[2][512];
        bool more;
        if (!decode(s, frames[f], out, more)) return false;
        double peak = 0;
        const double d = worst(out, ref, 1, f, peak);
        if (std::getenv("XMA_TEST_VERBOSE")) std::printf("  mono frame %u: worst %g of peak %g\n", f, d, peak);
        if (d > 1e-6 + 1e-4 * peak) all = false;
    }
    return all;
}

} // namespace

int main() {
    // The codebooks fill their trees.
    check(complete(scale, 121) && complete(scale_rl, 120) && complete(coef0, 272) && complete(coef1, 244) &&
              complete(vec4, 127) && complete(vec2, 137) && complete(vec1, 101),
          "every codebook's lengths fill its tree");

    // Mono: a 512 block with coefficients (a vec4 group, a table code, escapes with each kind of
    // run), then two silent frames that let its second half out.
    const i32 step6 = -20, quant = 90 + step6;
    std::vector<coef> mono = {{0, 3}, {4, static_cast<i32>(coef0_level[2])}, {9, -200}, {12, -1}, {200, 150}, {511, 77}};
    std::vector<writer> frames = {build_frame(1, {512}, {{{mono}}}, step6, false, true),
                                  build_frame(1, {512}, {{{{}}}}, step6, false, true),
                                  build_frame(1, {512}, {{{{}}}}, step6, false, false)};
    reference ref;
    ref.block(0, 0, 512, 512, 512, dequantise(512, mono, quant));
    check(mono_case(frames, ref), "mono: three frames match the reference");

    // Stereo: two 256 blocks, mid/side on all bands, scale factors carried over into the second;
    // then silent 512s.
    {
        std::vector<coef> m0 = {{1, 5}, {30, 90}, {100, -60}}, d0 = {{0, -2}, {31, 40}};
        std::vector<coef> m1 = {{3, 1}, {64, -120}, {255, 33}}, d1 = {{2, 1}, {12, 25}, {128, -99}};
        channel_plan p0{{m0, m1}}, p1{{d0, d1}};
        const writer f0 = build_frame(2, {256, 256}, {p0, p1}, step6, true, true);
        channel_plan z{{{}}};
        const writer f1 = build_frame(2, {512}, {z, z}, step6, false, true);
        const writer f2 = build_frame(2, {512}, {z, z}, step6, false, false);
        reference sr;
        auto lr = [&](const std::vector<coef> &m, const std::vector<coef> &d, u32 ch) {
            std::vector<double> M = dequantise(256, m, quant), D = dequantise(256, d, quant), out(256);
            for (u32 k = 0; k < 256; ++k) out[k] = ch == 0 ? M[k] - D[k] : M[k] + D[k];
            return out;
        };
        for (u32 ch = 0; ch < 2; ++ch) {
            sr.block(ch, 0, 256, 512, 256, lr(m0, d0, ch));
            sr.block(ch, 256, 256, 256, 512, lr(m1, d1, ch));
        }
        XMA::stream s;
        s.reset(48000, 2);
        const writer *fs[3] = {&f0, &f1, &f2};
        bool all = true;
        for (u32 f = 0; f < 3; ++f) {
            float out[2][512];
            bool more;
            if (!decode(s, *fs[f], out, more)) {
                all = false;
                break;
            }
            double peak = 0;
            if (worst(out, sr, 2, f, peak) > 1e-6 + 1e-4 * peak) all = false;
            check(more == (f < 2), "stereo: each frame's trailing bit");
        }
        check(all, "stereo: mid/side, two 256 blocks and carried-over factors match the reference");
    }

    // Planted faults.
    {
        // A coefficient's sign bit flipped: decodes, but no longer matches.
        std::vector<writer> bad = frames;
        // The first coefficient's sign is the bit after the vec4 code; find it by building the
        // frame with the opposite sign and taking the first differing bit.
        std::vector<coef> flipped = mono;
        flipped[0].value = -flipped[0].value;
        const writer other = build_frame(1, {512}, {{{flipped}}}, step6, false, true);
        size_t at = 0;
        while (at < other.size() && other.bits[at] == frames[0].bits[at]) ++at;
        check(at < other.size(), "a sign flip changes the frame's bits");
        bad[0].bits[at] ^= 1;
        check(!mono_case(bad, ref), "planted fault caught: a flipped sign bit no longer matches");

        // The length field one too long: the decoding does not end where it says.
        writer longer = frames[0];
        const u32 length = static_cast<u32>(longer.size()) + 1;
        longer.bits.push_back(0);
        for (u32 i = 0; i < 15; ++i) longer.bits[i] = (length >> (14 - i)) & 1;
        XMA::stream s;
        s.reset(48000, 1);
        float out[2][512];
        bool more;
        check(!decode(s, longer, out, more), "planted fault caught: a length one too long");

        // The frame cut short: fewer bits there than its length.
        const std::vector<u8> b = frames[0].bytes();
        u32 len;
        char why[160];
        s.reset(48000, 1);
        check(!s.decode(b.data(), 0, frames[0].size() - 9, out, len, more, why, sizeof why),
              "planted fault caught: a frame cut short");
    }

    // The contexts: the mono frames in two packets, the second frame running from packet 0 into
    // packet 1 (made long with fill bits), served into an output ring of 16 blocks.
    {
        writer f0 = build_frame(1, {512}, {{{mono}}}, step6, false, true);
        // Its trailing bit 0: a frame that runs into a later packet is followed by that packet's
        // first all the same.
        const std::vector<coef> middle = {{0, 1}, {4, static_cast<i32>(coef0_level[2])}, {70, -110}, {450, 60}};
        writer f1 = build_frame(1, {512}, {{{middle}}}, step6, false, false, 16250);
        // The last frame with coefficients of its own (the cache tests rewrite one of its bits).
        const std::vector<coef> last = {{0, 2}, {4, static_cast<i32>(coef0_level[2])}, {40, 120}, {300, -90}};
        writer f2 = build_frame(1, {512}, {{{last}}}, step6, false, false);
        std::vector<u8> stream_bits;
        for (const writer *w : {&f0, &f1, &f2}) stream_bits.insert(stream_bits.end(), w->bits.begin(), w->bits.end());
        const u32 data_bits = 2048 * 8 - 32;
        check(f0.size() + f1.size() > data_bits && stream_bits.size() < 2 * data_bits, "the second frame spans the packets");
        std::vector<u8> ram(1 << 20, 0);
        const u32 ctx = 0x1000, in0 = 0x10000, out = 0x20000;
        auto packet = [&](u32 p, u32 first_offset, u32 frames_in, u32 skip) {
            u8 *h = ram.data() + in0 + p * 2048;
            const u32 hdr = (frames_in << 26) | (first_offset << 11) | (1u << 8) | skip;
            h[0] = static_cast<u8>(hdr >> 24);
            h[1] = static_cast<u8>(hdr >> 16);
            h[2] = static_cast<u8>(hdr >> 8);
            h[3] = static_cast<u8>(hdr);
            for (u32 i = 0; i < data_bits; ++i) {
                const size_t sb = size_t(p) * data_bits + i;
                if (sb < stream_bits.size() && stream_bits[sb]) h[4 + i / 8] |= static_cast<u8>(0x80 >> (i % 8));
            }
        };
        packet(0, 0, 2, 0);
        packet(1, static_cast<u32>(f0.size() + f1.size() - data_bits), 1, 0);
        auto put = [&](u32 word, u32 v) {
            u8 *p = ram.data() + ctx + word * 4;
            p[0] = static_cast<u8>(v >> 24);
            p[1] = static_cast<u8>(v >> 16);
            p[2] = static_cast<u8>(v >> 8);
            p[3] = static_cast<u8>(v);
        };
        auto get = [&](u32 word) {
            const u8 *p = ram.data() + ctx + word * 4;
            return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        };
        put(0, 2 | (1u << 20) | (16u << 22));          // 2 packets, buffer 0 valid, 16 blocks
        put(1, (3u << 27) | (1u << 31));                // 48 kHz, mono, output valid
        put(5, in0);
        put(7, out);
        XBOX360::xma_decoder x;
        x.reset();
        x.kick(0, 1);
        x.service(ram.data(), ram.size(), ctx);
        check(x.frames == 3 && x.broken == 0, "contexts: three frames decoded, none broken");
        check(((get(0) >> 27) & 31) == 12, "contexts: twelve subframes written (12 blocks)");
        check(!((get(0) >> 20) & 1) && (get(4) >> 31) == 1, "contexts: buffer 0 used up, buffer 1 current");
        check((get(1) >> 31) == 1, "contexts: the output ring not full, still valid");
        {
            // The next service finds no input and nothing to write, the guest not yet having read
            // the ring: the output buffer kept (an XMA library reads one not valid as full).
            std::vector<u8> next(ram);
            std::swap(next, ram);
            x.service(ram.data(), ram.size(), ctx);
            check((get(1) >> 31) == 1 && ((get(0) >> 27) & 31) == 12 && x.frames == 3, "contexts: drained, unread: the output buffer kept");
            // The guest read the ring (its read offset to the write offset): the next service lets
            // the output buffer go (the stream drained), the offsets as they were.
            put(9, (get(9) & ~31u) | 12u);
            x.service(ram.data(), ram.size(), ctx);
            check((get(1) >> 31) == 0 && ((get(0) >> 27) & 31) == 12 && (get(9) & 31) == 12 && x.frames == 3,
                  "contexts: drained and read: the output buffer let go");
            std::swap(next, ram);
        }
        {
            // A voice started at the first bit after the header of a packet that opens with the end of a frame begun
            // before it (Just Cause 2's library): the frame its header names is the first, the end before it none.
            const std::vector<u8> kept(ram);
            put(0, 1 | (1u << 20) | (16u << 22));
            put(1, (3u << 27) | (1u << 31));
            put(2, 32);
            put(4, 0);
            put(5, in0 + 2048);
            put(9, 0);
            XBOX360::xma_decoder y;
            y.reset();
            y.kick(0, 1);
            y.service(ram.data(), ram.size(), ctx);
            check(y.frames == 1 && y.broken == 0, "contexts: started at bit 32 of a packet, its header's first frame is the first");
            XMA::stream one;
            one.reset(48000, 1);
            float pcm[2][512];
            bool more, same = decode(one, f2, pcm, more);
            for (u32 i = 0; i < 512; ++i) {
                const u8 *p = ram.data() + out + 2 * i;
                same = same && static_cast<i16>((p[0] << 8) | p[1]) == static_cast<i32>(std::lrintf(std::fmax(-1.f, std::fmin(1.f, pcm[0][i])) * 32767.f));
            }
            check(same, "contexts: and its samples are that frame's");
            // A packet of zeros behind its header, a stream's fill: passed over, no frame of it and none broken.
            std::memset(ram.data() + in0 + 2048, 0, 2048);
            put(0, 1 | (1u << 20) | (16u << 22));
            put(1, (3u << 27) | (1u << 31));
            put(2, 32);
            put(4, 0);
            put(9, 0);
            y.service(ram.data(), ram.size(), ctx);
            check(y.frames == 1 && y.broken == 0 && !((get(0) >> 20) & 1), "contexts: a packet of zeros is passed over, not counted broken");
            ram = kept;
        }
        // The ring's samples: the frames' own decoding, to 16 bits.
        XMA::stream s;
        s.reset(48000, 1);
        bool same = true;
        std::vector<i16> expect(3 * 512);
        const writer *fs[3] = {&f0, &f1, &f2};
        for (u32 f = 0; f < 3; ++f) {
            float pcm[2][512];
            bool more;
            decode(s, *fs[f], pcm, more);
            for (u32 i = 0; i < 512; ++i) {
                const i32 v = static_cast<i32>(std::lrintf(std::fmax(-1.f, std::fmin(1.f, pcm[0][i])) * 32767.f));
                const u8 *p = ram.data() + out + (f * 512 + i) * 2;
                expect[f * 512 + i] = static_cast<i16>(v);
                if (static_cast<i16>((p[0] << 8) | p[1]) != v) same = false;
            }
        }
        check(same, "contexts: the ring holds the frames' samples, 16-bit big-endian");

        // The dashboard's way: a ring of one frame (4 blocks), the guest taking it, and the context
        // cleared and kicked again between frames. The overlap carries on: the same samples.
        auto one_frame_ring = [&](XBOX360::xma_decoder &z, std::vector<i16> &got, bool move_back) {
            put(0, 2 | (1u << 20) | (4u << 22));
            put(1, (3u << 27) | (1u << 31));
            put(2, 0);
            put(4, 0);
            put(9, 0);
            z.reset();
            for (u32 f = 0; f < 3; ++f) {
                z.kick(0, 1);
                z.service(ram.data(), ram.size(), ctx);
                for (u32 i = 0; i < 512; ++i) {
                    const u8 *p = ram.data() + out + i * 2;
                    got.push_back(static_cast<i16>((p[0] << 8) | p[1]));
                }
                put(9, (get(0) >> 27) & 31); // taken: the read offset to the write offset
                put(1, get(1) | (1u << 31)); // and the ring valid again
                z.stop(0, 1, true);
                if (move_back && f == 0) put(2, 0); // back to the first frame
            }
        };
        {
            XBOX360::xma_decoder z;
            std::vector<i16> got;
            one_frame_ring(z, got, false);
            check(got == expect, "contexts: cleared between frames, the overlap carries on");
            // A planted fault: the read offset moved back to the first frame. The stream starts
            // again: the first frame's samples again, not the second's.
            XBOX360::xma_decoder m;
            std::vector<i16> again;
            one_frame_ring(m, again, true);
            check(std::equal(again.begin() + 512, again.begin() + 1024, expect.begin()),
                  "planted fault caught: a moved read offset starts the stream again");
        }

        // The cache (xma_cache.h): the stream played again comes from it, the same bytes.
        auto play = [&](XBOX360::xma_decoder &d) {
            put(0, 2 | (1u << 20) | (16u << 22));
            put(1, (3u << 27) | (1u << 31));
            put(2, 0);
            put(4, 0);
            put(9, 0);
            std::memset(ram.data() + out, 0, 16 * 256);
            d.kick(0, 1);
            d.service(ram.data(), ram.size(), ctx);
            d.stop(0, 1, true);
            return std::vector<u8>(ram.begin() + out, ram.begin() + out + 12 * 256);
        };
        // A stream bit's place in the packets.
        auto flip = [&](size_t stream_bit) {
            const size_t p = stream_bit / data_bits, within = stream_bit % data_bits;
            ram[in0 + p * 2048 + 4 + within / 8] ^= static_cast<u8>(0x80 >> (within % 8));
        };
        // The bit that flips the last frame's first coefficient's sign.
        std::vector<coef> flipped_last = last;
        flipped_last[0].value = -flipped_last[0].value;
        const writer f2_flipped = build_frame(1, {512}, {{{flipped_last}}}, step6, false, false);
        size_t sign = 0;
        while (sign < f2.size() && f2.bits[sign] == f2_flipped.bits[sign]) ++sign;
        const size_t sign_bit = f0.size() + f1.size() + sign;
        {
            XBOX360::xma_decoder z;
            z.reset();
            const std::vector<u8> first = play(z);
            const u64 hits_before = z.hits;
            const std::vector<u8> again = play(z);
            check(z.hits - hits_before == 3 && first == again, "cache: a stream played again comes from the cache, the same bytes");
            // Rewritten in place: the first two frames still kept, the last decoded afresh from the
            // state the second left (loaded from the cache), as a decoder with no history gives it.
            flip(sign_bit);
            const u64 hits_mid = z.hits;
            const std::vector<u8> rewritten = play(z);
            XBOX360::xma_decoder fresh;
            fresh.reset();
            const std::vector<u8> truth = play(fresh);
            check(z.hits - hits_mid == 2, "cache: a rewritten frame is not taken from the cache; the two before it are");
            check(rewritten == truth && rewritten != again, "cache: a buffer rewritten in place decodes as a fresh decoder does");
            flip(sign_bit);

            // The same frames from another state: started at the second frame, whose kept entry
            // was decoded after the first. Not taken from the cache: as a fresh decoder gives it.
            auto play_from_second = [&](XBOX360::xma_decoder &d) {
                put(0, 2 | (1u << 20) | (16u << 22));
                put(1, (3u << 27) | (1u << 31));
                put(2, static_cast<u32>(32 + f0.size()));
                put(4, 0);
                put(9, 0);
                std::memset(ram.data() + out, 0, 16 * 256);
                d.kick(0, 1);
                d.service(ram.data(), ram.size(), ctx);
                d.stop(0, 1, true);
                return std::vector<u8>(ram.begin() + out, ram.begin() + out + 8 * 256);
            };
            const u64 hits_second = z.hits;
            const std::vector<u8> from_second = play_from_second(z);
            XBOX360::xma_decoder fresh2;
            fresh2.reset();
            check(z.hits == hits_second && from_second == play_from_second(fresh2),
                  "cache: the same frames after another state are decoded afresh");

            // The planted fault: keyed by place, the rewritten buffer serves the old samples.
            XBOX360::xma_decoder stale;
            stale.reset();
            stale.planted_stale_key = true;
            play(stale);
            flip(sign_bit);
            const std::vector<u8> served = play(stale);
            // The check above, rewritten buffer against a fresh decode, catches it.
            check(served != truth, "planted fault caught: keyed by place, the rewritten buffer is not decoded afresh");
            check(served == again, "the planted fault serves the old samples");
            flip(sign_bit);
        }

        // Many contexts at once, served on threads: the same bytes as one by one. Eight contexts
        // read the one buffer, each into its own ring.
        {
            enum class way { service, threads, at_the_kick, job, lock_first };
            auto run = [&](way how) {
                const bool threads = how == way::threads;
                XBOX360::xma_decoder d;
                d.reset();
                if (threads)
                    d.run_jobs = [](std::vector<std::function<void()>> &&jobs) {
                        std::vector<std::thread> t;
                        for (auto &j : jobs) t.emplace_back(j);
                        for (auto &x : t) x.join();
                    };
                for (u32 i = 0; i < 8; ++i) {
                    u8 *c = ram.data() + ctx + i * 64;
                    std::memset(c, 0, 64);
                    auto w = [&](u32 word, u32 v) {
                        c[word * 4] = static_cast<u8>(v >> 24);
                        c[word * 4 + 1] = static_cast<u8>(v >> 16);
                        c[word * 4 + 2] = static_cast<u8>(v >> 8);
                        c[word * 4 + 3] = static_cast<u8>(v);
                    };
                    w(0, 2 | (1u << 20) | (16u << 22));
                    w(1, (3u << 27) | (1u << 31));
                    w(5, in0);
                    w(7, out + 0x10000 * (i + 1));
                    std::memset(ram.data() + out + 0x10000 * (i + 1), 0, 16 * 256);
                }
                d.kick(0, 0xff);
                if (how == way::at_the_kick) d.serve_kicked(0, 0xff, ram.data(), ram.size(), ctx, 0);
                else if (how == way::job || how == way::lock_first) {
                    // A kick left pending (leave_kicked): nothing decoded yet; the job's contexts one by one, or some of them first by
                    // a lock (its caller: serve_pending, then stop), the job serving the rest and no context twice.
                    check(d.leave_kicked(0, 0xff, ram.data(), ram.size(), ctx, 0) && d.pending[0] == 0xff && d.frames == 0, "a kick left pending: nothing decoded yet");
                    if (how == way::lock_first) {
                        d.serve_pending(0, 0x24, ram.data(), ram.size(), ctx, 0);
                        d.stop(0, 0x24, false);
                        check(d.pending[0] == 0xdb && d.running[0] == 0xdb && d.frames == 6, "a lock serves its pending contexts first");
                    }
                    u32 n = 0;
                    while (d.serve_next(ram.data(), ram.size(), ctx, 0)) ++n;
                    check(n == (how == way::job ? 8u : 6u) && !d.pending[0], "the job serves what is left, each once");
                    // Used up now: a kick finds no frame to decode, and is served there.
                    d.kick(0, 0xff);
                    check(!d.leave_kicked(0, 0xff, ram.data(), ram.size(), ctx, 0) && !d.pending[0] && d.frames == 24, "a kick with nothing to decode leaves nothing");
                } else d.service(ram.data(), ram.size(), ctx);
                std::vector<u8> all(ram.begin() + ctx, ram.begin() + ctx + 8 * 64);
                for (u32 i = 0; i < 8; ++i)
                    all.insert(all.end(), ram.begin() + out + 0x10000 * (i + 1), ram.begin() + out + 0x10000 * (i + 1) + 16 * 256);
                return std::pair{all, d.frames};
            };
            const auto serial = run(way::service), threaded = run(way::threads);
            check(serial.second == 24 && threaded.second == 24, "eight contexts: 24 frames each way");
            check(serial.first == threaded.first, "eight contexts served on threads: the same bytes as one by one");
            check(run(way::at_the_kick) == serial, "eight contexts served at their kick: the same bytes");
            check(run(way::job) == serial, "eight contexts left for a job: the same bytes");
            check(run(way::lock_first) == serial, "eight contexts, two served by a lock before the job: the same bytes");
            // And each ring holds the frames' own samples.
            bool rings = true;
            for (u32 i = 0; i < 8; ++i)
                for (u32 k = 0; k < 3 * 512; ++k) {
                    const u8 *p = threaded.first.data() + 8 * 64 + i * 16 * 256 + k * 2;
                    if (static_cast<i16>((p[0] << 8) | p[1]) != expect[k]) rings = false;
                }
            check(rings, "eight contexts: every ring holds the stream's samples");
        }

        // A planted fault: packet 0's skip count sends the stream's next packet past the buffer,
        // so the second frame cannot be gathered.
        std::memset(ram.data() + out, 0, 16 * 256);
        ram[in0 + 3] = 5;
        put(0, 2 | (1u << 20) | (16u << 22));
        put(1, (3u << 27) | (1u << 31));
        put(2, 0);
        put(4, 0);
        XBOX360::xma_decoder y;
        y.reset();
        y.kick(0, 1);
        y.service(ram.data(), ram.size(), ctx);
        check(y.frames == 1, "planted fault caught: a broken packet chain stops after the first frame");
    }

    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("xma: all passed\n");
    return 0;
}
