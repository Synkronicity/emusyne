// An XMA stream's frame decoder (xma_frame.h). The bitstream's syntax is WMA Pro's, learnt from
// FFmpeg's wmaprodec.c read as documentation; the codebooks are format data (xma_tables.cpp).
// Everything here (the bit reader, the codebooks' lookup, the transform, the windowing on a time
// line) is emusyne's own.
#include "xma_frame.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "xma_tables.h"

namespace XMA {
namespace {

// Bits read most significant first from a byte array, up to a limit; reading past it gives zeros
// and marks the read as over.
struct reader {
    const u8 *data;
    u64 pos, end;
    // The bytes there to read (the limit may later shrink inside them).
    u64 bytes;
    bool over = false;

    reader(const u8 *d, u64 from, u64 to) : data(d), pos(from), end(to), bytes((to + 7) >> 3) {}

    // The next 32 bits, left-aligned, zeros past the limit (not consumed).
    u32 peek32() const {
        const u64 byte = pos >> 3;
        u32 r;
        if (byte + 8 <= bytes) {
            u64 v;
            std::memcpy(&v, data + byte, 8);
            r = static_cast<u32>((__builtin_bswap64(v) << (pos & 7)) >> 32);
        } else {
            u64 v = 0;
            for (u32 i = 0; i < 5; ++i) v = (v << 8) | (byte + i < bytes ? data[byte + i] : 0);
            r = static_cast<u32>((v << (pos & 7)) >> 8); // 32 bits at the top of the low 40 bits
        }
        if (pos + 32 > end) {
            const u64 have = end > pos ? end - pos : 0;
            r = have ? r & ~(0xFFFFFFFFu >> have) : 0;
        }
        return r;
    }
    void skip(u64 n) {
        if (pos + n > end) over = true;
        pos += n;
    }
    u32 bits(u32 n) {
        if (!n) return 0;
        const u32 v = peek32() >> (32 - n);
        skip(n);
        return v;
    }
    bool bit() { return bits(1) != 0; }
    i32 signed_bits(u32 n) {
        const u32 v = bits(n);
        return static_cast<i32>(v << (32 - n)) >> (32 - n);
    }
    u64 left() const { return end > pos ? end - pos : 0; }
};

// A codebook: its codes left-aligned in 32 bits, in code order (each the last plus 2^(32 - the
// last one's length)), with their symbols; a lookup finds the last code not above the next 32
// bits. Every book here fills its tree, so that code is the one there. Codes of up to FAST bits
// are looked up at once by the next FAST bits.
struct codebook {
    static constexpr u32 FAST = 10;
    u32 count{};
    u32 code[272]{};
    u16 symbol[272]{};
    u8 length[272]{};
    u16 fast_symbol[1u << FAST]{};
    u8 fast_length[1u << FAST]{}; // 0: a longer code
    bool complete{};

    codebook(const tables::code *c, u32 n) : count(n) {
        u64 next = 0;
        for (u32 i = 0; i < n; ++i) {
            code[i] = static_cast<u32>(next);
            symbol[i] = c[i].symbol;
            length[i] = c[i].length;
            if (c[i].length <= FAST) {
                const u32 at = static_cast<u32>(next >> (32 - FAST)), span = 1u << (FAST - c[i].length);
                for (u32 k = 0; k < span; ++k) {
                    fast_symbol[at + k] = c[i].symbol;
                    fast_length[at + k] = c[i].length;
                }
            }
            next += 1ull << (32 - c[i].length);
        }
        complete = next == (1ull << 32);
    }
    // The symbol, or -1 past the end.
    i32 read(reader &r) const {
        const u32 v = r.peek32();
        if (const u32 len = fast_length[v >> (32 - FAST)]) {
            r.skip(len);
            return r.over ? -1 : fast_symbol[v >> (32 - FAST)];
        }
        u32 lo = 0, hi = count; // the last code <= v is in [lo, hi)
        while (hi - lo > 1) {
            const u32 mid = (lo + hi) / 2;
            if (code[mid] <= v) lo = mid;
            else hi = mid;
        }
        r.skip(length[lo]);
        return r.over ? -1 : symbol[lo];
    }
};

const codebook book_scale(tables::scale, 121), book_scale_rl(tables::scale_rl, 120), book_coef0(tables::coef0, 272),
    book_coef1(tables::coef1, 244), book_vec4(tables::vec4, 127), book_vec2(tables::vec2, 137),
    book_vec1(tables::vec1, 101);

// A large value after an escape: 8, 16, 24 or 31 bits, by up to three bits saying "longer".
u32 large_value(reader &r) {
    u32 n = 8;
    if (r.bit()) {
        n += 8;
        if (r.bit()) {
            n += 8;
            if (r.bit()) n += 7;
        }
    }
    return r.bits(n);
}

// The inverse MDCT's parts, per block size N (128, 256, 512): an N/2-point complex FFT's
// twiddles, and the twiddles before and after it that make it an N-point DCT-IV. The DCT-IV
// u[m] = sum_k X[k] cos(pi/N (m + 1/2)(k + 1/2)) gives the inverse MDCT's 2N outputs
// y[n] = sum_k X[k] cos(pi/N (n + 1/2 + N/2)(k + 1/2)) by its symmetries (block_halves).
struct transform {
    u32 n{};
    float pre_re[256]{}, pre_im[256]{}, post_re[256]{}, post_im[256]{};
    float tw_re[128]{}, tw_im[128]{};
    u16 order[256]{};
    // The rising half of the sine window as long as the block: sin((i + 1/2) pi / 2N).
    float window[512]{};

    explicit transform(u32 size) : n(size) {
        const u32 m = n / 2;
        const double pi = 3.14159265358979323846;
        for (u32 p = 0; p < m; ++p) {
            pre_re[p] = static_cast<float>(std::cos(-pi * (4 * p + 1) / (4.0 * n)));
            pre_im[p] = static_cast<float>(std::sin(-pi * (4 * p + 1) / (4.0 * n)));
            post_re[p] = static_cast<float>(std::cos(-pi * p / n));
            post_im[p] = static_cast<float>(std::sin(-pi * p / n));
        }
        for (u32 k = 0; k < m / 2; ++k) {
            tw_re[k] = static_cast<float>(std::cos(-2 * pi * k / m));
            tw_im[k] = static_cast<float>(std::sin(-2 * pi * k / m));
        }
        u32 bits = 0;
        while ((1u << bits) < m) ++bits;
        for (u32 i = 0; i < m; ++i) {
            u32 r = 0;
            for (u32 b = 0; b < bits; ++b)
                if (i & (1u << b)) r |= 1u << (bits - 1 - b);
            order[i] = static_cast<u16>(r);
        }
        for (u32 i = 0; i < n; ++i) window[i] = static_cast<float>(std::sin((i + 0.5) * pi / (2.0 * n)));
    }

    // u = DCT-IV(x), both n long.
    void dct4(const float *x, float *u) const {
        const u32 m = n / 2;
        float re[256], im[256];
        for (u32 p = 0; p < m; ++p) {
            const float a = x[2 * p], b = x[n - 1 - 2 * p];
            const u32 q = order[p];
            re[q] = a * pre_re[p] - b * pre_im[p];
            im[q] = a * pre_im[p] + b * pre_re[p];
        }
        for (u32 len = 2; len <= m; len <<= 1) {
            const u32 half = len / 2, stride = m / len;
            for (u32 base = 0; base < m; base += len)
                for (u32 j = 0; j < half; ++j) {
                    const float wr = tw_re[j * stride], wi = tw_im[j * stride];
                    const u32 a = base + j, b = a + half;
                    const float tr = re[b] * wr - im[b] * wi, ti = re[b] * wi + im[b] * wr;
                    re[b] = re[a] - tr;
                    im[b] = im[a] - ti;
                    re[a] += tr;
                    im[a] += ti;
                }
        }
        for (u32 q = 0; q < m; ++q) {
            const float cr = re[q] * post_re[q] - im[q] * post_im[q];
            const float ci = re[q] * post_im[q] + im[q] * post_re[q];
            u[2 * q] = cr;
            u[n - 1 - 2 * q] = -ci;
        }
    }
};

const transform transforms[3] = {transform(512), transform(256), transform(128)};

u32 size_index(u32 length) { return length == 512 ? 0 : length == 256 ? 1 : 2; }

bool fail(char *why, size_t why_size, const char *what) {
    std::snprintf(why, why_size, "%s", what);
    return false;
}

} // namespace

void stream::reset(u32 sample_rate, u32 channel_count) {
    rate = sample_rate;
    channels = channel_count;
    for (u32 s = 0; s < 3; ++s) {
        layout &l = sizes[s];
        const u32 len = FRAME_SAMPLES >> s;
        l = {};
        u32 band = 1;
        for (u32 x = 0; x < 28 && l.edge[band - 1] < len; ++x) {
            const u32 edge = ((len * 2 * tables::critical_freq[x]) / rate + 2) & ~3u;
            if (edge > l.edge[band - 1]) l.edge[band++] = static_cast<u16>(edge);
            if (edge >= len) break;
        }
        l.edge[band - 1] = static_cast<u16>(len);
        l.bands = band - 1;
    }
    for (u32 s = 0; s < 3; ++s)
        for (u32 b = 0; b < sizes[s].bands; ++b) {
            // The band's centre, in coefficients of a whole frame's block.
            const u32 centre = ((sizes[s].edge[b] + sizes[s].edge[b + 1] - 1) << s) >> 1;
            for (u32 x = 0; x < 3; ++x) {
                u32 v = 0;
                while ((static_cast<u32>(sizes[x].edge[v + 1]) << x) < centre) ++v;
                sizes[s].band_in[x][b] = static_cast<u8>(v);
            }
        }
    clear();
}

void stream::clear() {
    for (channel &c : ch) c = channel{};
}

void stream::save(carry &out) const {
    std::memset(&out, 0, sizeof out);
    for (u32 c = 0; c < channels; ++c) {
        const channel &from = ch[c];
        auto &to = out.ch[c];
        std::memcpy(to.line, from.line, sizeof to.line);
        std::memcpy(to.tail, from.tail, sizeof(float) * from.tail_length);
        to.tail_length = from.tail_length;
        std::memcpy(to.saved, from.saved, sizeof to.saved);
        to.newest = from.newest;
        to.sent_size = from.sent_size;
        to.step = from.step;
    }
}

void stream::load(const carry &in) {
    clear();
    for (u32 c = 0; c < channels; ++c) {
        channel &to = ch[c];
        const auto &from = in.ch[c];
        std::memcpy(to.line, from.line, sizeof from.line);
        std::memcpy(to.tail, from.tail, sizeof from.tail);
        to.tail_length = from.tail_length;
        std::memcpy(to.saved, from.saved, sizeof from.saved);
        to.newest = from.newest;
        to.sent_size = from.sent_size;
        to.step = from.step;
    }
}

bool stream::decode(const u8 *data, u64 first, u64 available, float out[2][FRAME_SAMPLES], u32 &length, bool &more,
                    char *why, size_t why_size) {
    std::memset(out, 0, sizeof(float) * 2 * FRAME_SAMPLES);
    length = 0;
    more = false;
    auto broken = [&](const char *what) {
        clear();
        std::memset(out, 0, sizeof(float) * 2 * FRAME_SAMPLES);
        return fail(why, why_size, what);
    };
    if (available < 15) return broken("fewer than 15 bits: no frame length");
    reader r(data, first, first + available);
    length = r.bits(15);
    if (length < 16 || length > available) return broken("the frame's length is past its data");
    r.end = first + length;

    // The tiling: each channel's subframes, which may differ. While a channel has fewer samples
    // than the others it takes the next length read; where several are level, a bit each says
    // whether the next length is theirs, unless one bit said every channel has the same tiling.
    for (u32 c = 0; c < channels; ++c) {
        ch[c].count = ch[c].next = ch[c].done = 0;
        ch[c].sent = false;
    }
    const bool same_tiling = r.bit();
    u32 filled[2]{}, level = 0, at_level = channels;
    while (level < FRAME_SAMPLES) {
        bool takes[2]{};
        for (u32 c = 0; c < channels; ++c)
            takes[c] = filled[c] == level &&
                       (same_tiling || at_level == 1 || level == FRAME_SAMPLES - SUBFRAME_SAMPLES || r.bit());
        // The length: 128 where only that fits, else a bit for "shorter than the frame" and a bit
        // for 128 rather than 256.
        u32 len = SUBFRAME_SAMPLES;
        if (level != FRAME_SAMPLES - SUBFRAME_SAMPLES) len = r.bit() ? FRAME_SAMPLES >> (1 + r.bits(1)) : FRAME_SAMPLES;
        level += len;
        for (u32 c = 0; c < channels; ++c) {
            if (takes[c]) {
                if (ch[c].count == 4) return broken("more than four subframes in a channel");
                ch[c].length[ch[c].count++] = static_cast<u16>(len);
                filled[c] += len;
                if (filled[c] > FRAME_SAMPLES) return broken("a channel's subframes run past the frame");
            } else if (filled[c] <= level) {
                if (filled[c] < level) {
                    at_level = 0;
                    level = filled[c];
                }
                ++at_level;
            }
        }
        if (r.over) return broken("the frame ends inside its tiling");
    }

    // A post-processing matrix (stereo only): skipped, as nothing says what it does.
    if (channels > 1 && r.bit() && r.bit()) r.skip(4 * channels * channels);
    r.skip(8); // the dynamic range byte
    if (r.bit()) {
        if (r.bit()) r.skip(10); // samples to trim at the stream's start
        if (r.bit()) r.skip(10); // and at its end
    }

    // The subframes, the earliest first (the channel furthest behind).
    for (;;) {
        u32 offset = FRAME_SAMPLES, len = 0;
        for (u32 c = 0; c < channels; ++c)
            if (ch[c].next < ch[c].count && ch[c].done < offset) {
                offset = ch[c].done;
                len = ch[c].length[ch[c].next];
            }
        if (offset == FRAME_SAMPLES) break;
        u32 in[2], n_in = 0;
        for (u32 c = 0; c < channels; ++c)
            if (ch[c].next < ch[c].count && ch[c].done == offset && ch[c].length[ch[c].next] == len) in[n_in++] = c;
        const u32 s = size_index(len);
        const layout &lay = sizes[s];

        // Fill bits.
        if (r.bit()) {
            u32 fill = r.bits(2);
            if (!fill) fill = r.bits(r.bits(4)) + 1;
            if (fill > r.left()) return broken("fill bits past the frame");
            r.skip(fill);
        }
        if (r.bit()) return broken("a subframe's reserved bit set");

        // The channel transform: none, or mid/side on all bands or on those a bit each picks.
        bool mid_side = false, ms_band[MAX_BANDS]{};
        if (channels > 1) {
            if (r.bit()) return broken("a channel transform of a kind not modelled");
            if (n_in == 2) {
                if (r.bit()) {
                    if (r.bit()) return broken("a stereo transform of a kind not modelled");
                } else {
                    mid_side = true;
                }
                if (mid_side) {
                    if (r.bit()) std::fill(ms_band, ms_band + lay.bands, true);
                    else
                        for (u32 b = 0; b < lay.bands; ++b) ms_band[b] = r.bit();
                }
            }
        }

        bool any = false;
        for (u32 i = 0; i < n_in; ++i) any |= ch[in[i]].transmit = r.bit();
        bool vector_count_sent = false;
        if (any) {
            vector_count_sent = r.bit();
            if (vector_count_sent) {
                u32 nb = 0;
                while ((1u << (nb + 1)) <= (len + 3) / 4) ++nb;
                for (u32 i = 0; i < n_in; ++i) {
                    ch[in[i]].vector_coefs = r.bits(nb + 1) << 2;
                    if (ch[in[i]].vector_coefs > len) return broken("more vector-coded coefficients than the subframe");
                }
            } else {
                for (u32 i = 0; i < n_in; ++i) ch[in[i]].vector_coefs = len;
            }
            // The quantisation step (16-bit samples: 90 to start), and its escapes past 6 bits.
            i32 quant = 90;
            i32 step = r.signed_bits(6);
            quant += step;
            if (step == -32 || step == 31) {
                // 5-bit parts, 31 for "more", until one below 31.
                i32 more_step = 0;
                bool ended = false;
                while (r.left() > 5) {
                    const u32 part = r.bits(5);
                    more_step += static_cast<i32>(part);
                    if (part != 31) {
                        ended = true;
                        break;
                    }
                }
                if (!ended) return broken("the frame ends inside its quantisation step");
                quant += step == 31 ? more_step : -more_step;
            }
            if (n_in == 1) {
                ch[in[0]].quant = quant;
            } else {
                const u32 modifier_bits = r.bits(3);
                for (u32 i = 0; i < n_in; ++i) {
                    channel &c = ch[in[i]];
                    c.quant = quant;
                    if (r.bit()) c.quant += modifier_bits ? static_cast<i32>(r.bits(modifier_bits)) + 1 : 1;
                }
            }

            // Scale factors, for every channel of the subframe.
            for (u32 i = 0; i < n_in; ++i) {
                channel &c = ch[in[i]];
                const u32 into = c.newest ^ 1;
                i32 *f = c.saved[into];
                if (c.sent) {
                    // Carried over from the last sent, for this block size's bands.
                    for (u32 b = 0; b < lay.bands; ++b) f[b] = c.saved[c.newest][lay.band_in[c.sent_size][b]];
                }
                const bool fresh = c.next == 0 || r.bit();
                if (fresh) {
                    if (!c.sent) {
                        c.step = static_cast<i32>(r.bits(2)) + 1;
                        i32 v = 45 / c.step;
                        for (u32 b = 0; b < lay.bands; ++b) {
                            const i32 d = book_scale.read(r);
                            if (d < 0) return broken("the frame ends inside its scale factors");
                            v += d - 60;
                            f[b] = v;
                        }
                    } else {
                        for (u32 b = 0; b < lay.bands; ++b) {
                            const i32 idx = book_scale_rl.read(r);
                            if (idx < 0) return broken("the frame ends inside its scale factors");
                            if (idx == 1) break;
                            u32 skip, value;
                            bool negative;
                            if (idx == 0) {
                                const u32 v = r.bits(14);
                                value = v >> 6;
                                skip = (v & 0x3f) >> 1;
                                negative = !(v & 1);
                            } else {
                                skip = tables::scale_rl_run[idx];
                                value = tables::scale_rl_level[idx];
                                negative = !r.bit();
                            }
                            b += skip;
                            if (b >= lay.bands) return broken("scale factor differences past the last band");
                            f[b] += negative ? -static_cast<i32>(value) : static_cast<i32>(value);
                        }
                    }
                    c.newest = into;
                    c.sent_size = s;
                    c.sent = true;
                }
                // The factors in use: the set just written (sent or carried over).
                std::memcpy(c.factors, f, sizeof(i32) * lay.bands);
                c.max_factor = c.factors[0];
                for (u32 b = 1; b < lay.bands; ++b) c.max_factor = std::max(c.max_factor, c.factors[b]);
            }
        }

        // Coefficients.
        for (u32 i = 0; i < n_in; ++i) {
            channel &c = ch[in[i]];
            std::memset(c.coef, 0, sizeof(float) * len);
            if (!c.transmit || r.pos >= r.end) continue;
            const bool set1 = r.bit();
            const codebook &book = set1 ? book_coef1 : book_coef0;
            const u16 *run = set1 ? tables::coef1_run : tables::coef0_run;
            const u16 *lvl = set1 ? tables::coef1_level : tables::coef0_level;
            // Vector-coded first (4, 2 or 1 a code), until enough zeros in a row switch to
            // run-level (more than len/256 of them), unless the count of vector-coded was sent.
            u32 at = 0, zeros = 0;
            bool run_level = false;
            while ((vector_count_sent || !run_level) && at + 3 < c.vector_coefs) {
                u32 v[4];
                const i32 four = book_vec4.read(r);
                if (four < 0) return broken("the frame ends inside its coefficients");
                if (four == 0) {
                    for (u32 k = 0; k < 4; k += 2) {
                        const i32 two = book_vec2.read(r);
                        if (two < 0) return broken("the frame ends inside its coefficients");
                        if (two == 0) {
                            for (u32 j = 0; j < 2; ++j) {
                                const i32 one = book_vec1.read(r);
                                if (one < 0) return broken("the frame ends inside its coefficients");
                                v[k + j] = static_cast<u32>(one) + (one == 100 ? large_value(r) : 0);
                            }
                        } else {
                            v[k] = static_cast<u32>(two - 1) >> 4;
                            v[k + 1] = static_cast<u32>(two - 1) & 15;
                        }
                    }
                } else {
                    const u32 x = static_cast<u32>(four - 1);
                    v[0] = x >> 12;
                    v[1] = (x >> 8) & 15;
                    v[2] = (x >> 4) & 15;
                    v[3] = x & 15;
                }
                for (u32 k = 0; k < 4; ++k, ++at) {
                    if (v[k]) {
                        const float f = static_cast<float>(v[k]);
                        c.coef[at] = r.bit() ? f : -f;
                        zeros = 0;
                    } else if (++zeros > len >> 8) {
                        run_level = true;
                    }
                }
            }
            // Run-level: a code gives a run of zeros and a level, 0 an escape, 1 the end.
            while (at < len) {
                const i32 code = book.read(r);
                if (code < 0) return broken("the frame ends inside its coefficients");
                if (code == 1) break;
                float level;
                if (code > 1) {
                    at += run[code];
                    level = static_cast<float>(lvl[code]);
                } else {
                    level = static_cast<float>(large_value(r));
                    if (r.bit()) {
                        if (r.bit()) {
                            if (r.bit()) return broken("a broken coefficient escape");
                            u32 nb = 0;
                            while ((1u << nb) < len) ++nb; // the run's bits: log2(len)
                            at += r.bits(nb) + 4;
                        } else {
                            at += r.bits(2) + 1;
                        }
                    }
                }
                if (at >= len) return broken("coefficients run past the subframe");
                c.coef[at] = r.bit() ? level : -level;
                ++at;
            }
            if (r.over) return broken("the frame ends inside its coefficients");
        }

        // Mid/side back to left/right on its bands; the other bands of a transformed pair are
        // scaled by 181/128 (about the square root of two) to match.
        if (any && mid_side) {
            float *a = ch[in[0]].coef, *b = ch[in[1]].coef;
            for (u32 band = 0; band < lay.bands; ++band) {
                const u32 lo = lay.edge[band], hi = std::min<u32>(lay.edge[band + 1], len);
                for (u32 k = lo; k < hi; ++k) {
                    if (ms_band[band]) {
                        const float m = a[k], d = b[k];
                        a[k] = m - d;
                        b[k] = m + d;
                    } else {
                        a[k] *= 181.0f / 128;
                        b[k] *= 181.0f / 128;
                    }
                }
            }
        }

        // Inverse quantisation and the inverse MDCT, then the window over the block before.
        const transform &t = transforms[s];
        for (u32 i = 0; i < n_in; ++i) {
            channel &c = ch[in[i]];
            float u[512];
            if (any) {
                // The transform's scale: 2/N, and 2^15 for 16-bit samples to [-1, 1]; negative, as
                // the format's inverse MDCT is the textbook one negated (libavcodec's decode of the
                // dashboard's own streams, checked against reference output, is ours negated else).
                const float norm = -2.0f / static_cast<float>(len) / 32768.0f;
                for (u32 band = 0; band < lay.bands; ++band) {
                    const i32 e = c.quant - (c.max_factor - c.factors[band]) * c.step;
                    const float g = static_cast<float>(std::pow(10.0, e / 20.0)) * norm;
                    const u32 lo = lay.edge[band], hi = std::min<u32>(lay.edge[band + 1], len);
                    for (u32 k = lo; k < hi; ++k) c.coef[k] *= g;
                }
                t.dct4(c.coef, u);
            } else {
                std::memset(u, 0, sizeof(float) * len);
            }
            // The block's span is [offset - N/2, offset + 3N/2) of the frame; the block before's
            // second half (the tail) spans [offset - P/2, offset + P/2). Their overlap is W =
            // min(N, P) long about `offset`: the tail falls across it, this block rises.
            const i32 N = static_cast<i32>(len), P = static_cast<i32>(c.tail_length), W = std::min(N, P);
            const i32 o = static_cast<i32>(offset);
            const float *rise = transforms[size_index(static_cast<u32>(W))].window;
            // y[n] for n = time - (offset - N/2) < N: u[n + N/2] for n < N/2, else
            // -u[3N/2 - 1 - n]; so u[time - o + N] before `offset`, -u[o + N - 1 - time] after.
            float *line = c.line + 256;
            auto tail = [&](i32 time) { return c.tail[time - o + P / 2]; };
            for (i32 time = o - P / 2; time < o - W / 2; ++time) line[time] = tail(time);
            for (i32 time = o - W / 2, k = 0; time < o; ++time, ++k)
                line[time] = tail(time) * rise[W - 1 - k] + u[time - o + N] * rise[k];
            for (i32 time = o, k = W / 2; time < o + W / 2; ++time, ++k)
                line[time] = tail(time) * rise[W - 1 - k] - u[o + N - 1 - time] * rise[k];
            for (i32 time = o + W / 2; time < o + N / 2; ++time) line[time] = -u[o + N - 1 - time];
            // The new tail: y[N .. 2N), -u[3N/2 - 1 - n] for n < 3N/2, else -u[n - 3N/2].
            for (i32 j = 0; j < N; ++j) {
                const i32 n = N + j;
                c.tail[j] = n < 3 * N / 2 ? -u[3 * N / 2 - 1 - n] : -u[n - 3 * N / 2];
            }
            c.tail_length = len;
            c.done += len;
            ++c.next;
        }
        if (r.over) return broken("the frame ends inside a subframe");
    }

    // One bit unread, then the last: whether another frame follows in this packet.
    if (r.pos + 2 != first + length) {
        const u64 used = r.pos - first;
        clear();
        std::memset(out, 0, sizeof(float) * 2 * FRAME_SAMPLES);
        std::snprintf(why, why_size, "the frame's decoding ended at bit %llu of %u, not two before its end",
                      static_cast<unsigned long long>(used), length);
        return false;
    }
    r.skip(1);
    more = r.bit();

    for (u32 c = 0; c < channels; ++c) {
        std::memcpy(out[c], ch[c].line, sizeof(float) * FRAME_SAMPLES);
        std::memmove(ch[c].line, ch[c].line + FRAME_SAMPLES, sizeof(float) * FRAME_SAMPLES / 2);
        // Those the next frame's first block writes over (its overlap with the last block's
        // tail), never read: zeroed, so that the state carried is the same for the same history.
        std::fill(ch[c].line + FRAME_SAMPLES / 2 - ch[c].tail_length / 2, ch[c].line + FRAME_SAMPLES, 0.0f);
    }
    return true;
}

} // namespace XMA
