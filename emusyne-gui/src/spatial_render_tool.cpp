#include "spatial_audio_mac.h"
#include "head_pose.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {
constexpr u32 block = 512;
const char *const names[6]{"L", "C", "R", "Ls", "Rs", "LFE"};

spatial_renderer::output parse_output(const std::string &text) {
    if (text == "builtin") return spatial_renderer::output::built_in_speakers;
    if (text == "external") return spatial_renderer::output::external_speakers;
    return spatial_renderer::output::headphones;
}

f64 db(f64 v) { return v > 0 ? 20.0 * std::log10(v) : -999.0; }

const char *output_label(spatial_renderer::output kind) {
    return kind == spatial_renderer::output::headphones       ? "headphones"
           : kind == spatial_renderer::output::built_in_speakers ? "builtin"
                                                                 : "external";
}

struct levels { f64 left, right; bool ok, finite; };
levels measure(spatial_renderer &renderer, u32 channel) {
    constexpr f64 rate = 48000.0;
    constexpr u32 frames = 48000;
    std::vector<f32> in[6], left(frames), right(frames);
    for (auto &c : in) c.assign(frames, 0.0f);
    for (u32 k = 0; k < frames; k++) in[channel][k] = 0.25f * static_cast<f32>(std::sin(2.0 * M_PI * 1000.0 * k / rate));
    levels out{0, 0, true, true};
    for (u32 at = 0; at < frames; at += block) {
        const f32 *blocks[6];
        for (u32 c = 0; c < 6; c++) blocks[c] = in[c].data() + at;
        out.ok &= renderer.render(blocks, left.data() + at, right.data() + at, block);
    }
    f64 sl = 0, sr = 0;
    for (u32 k = frames / 4; k < frames; k++) {
        sl += static_cast<f64>(left[k]) * left[k];
        sr += static_cast<f64>(right[k]) * right[k];
        out.finite &= std::isfinite(left[k]) && std::isfinite(right[k]);
    }
    const f64 n = frames - frames / 4;
    out.left = std::sqrt(sl / n);
    out.right = std::sqrt(sr / n);
    return out;
}

i32 run_test(spatial_renderer::output kind) {
    for (u32 channel = 0; channel < 6; channel++) {
        spatial_renderer renderer;
        if (!renderer.init(48000.0, block, kind)) return 2;
        const levels l = measure(renderer, channel);
        std::printf("%-3s alone: left %6.1f dBFS  right %6.1f dBFS  (L-R %+5.1f dB)%s%s  latency %.4f s\n",
                    names[channel], db(l.left), db(l.right), db(l.left) - db(l.right), l.ok ? "" : "  RENDER FAILED",
                    l.finite ? "" : "  NOT FINITE", renderer.latency());
    }
    constexpr spatial_renderer::output kinds[3]{spatial_renderer::output::headphones,
                                                spatial_renderer::output::built_in_speakers,
                                                spatial_renderer::output::external_speakers};
    i32 failures = 0;
    for (auto to : kinds)
        for (u32 channel : {0u, 3u}) {
            spatial_renderer fresh;
            if (!fresh.init(48000.0, block, to)) return 2;
            const levels want = measure(fresh, channel);
            for (auto from : kinds)
                for (auto via : kinds) {
                    if (via == from || via == to) continue;
                    spatial_renderer renderer;
                    if (!renderer.init(48000.0, block, from)) return 2;
                    measure(renderer, 1);
                    const bool switched = renderer.set_output(via) && (measure(renderer, 1), renderer.set_output(to));
                    const levels got = measure(renderer, channel);
                    const bool same = switched && got.ok && got.finite && std::fabs(db(got.left) - db(want.left)) < 0.1 &&
                                      std::fabs(db(got.right) - db(want.right)) < 0.1;
                    if (!same) {
                        failures++;
                        std::printf("SWITCH FAIL %s -> %s -> %s, %s alone: left %.1f right %.1f, fresh %.1f %.1f\n",
                                    output_label(from), output_label(via), output_label(to), names[channel],
                                    db(got.left), db(got.right), db(want.left), db(want.right));
                    }
                }
        }
    std::printf("output switches: %s\n", failures ? "FAILED" : "each renders as a renderer built for its output");
    // CoreMotion's attitude, turned left: + about the up axis. The front right speaker is 30 to the
    // right of the face.
    {
        const i32 before = failures;
        auto turned = [](f64 degrees_left) {
            const f64 h = degrees_left * M_PI / 360.0;
            return head_quat{std::cos(h), 0.0, 0.0, std::sin(h)};
        };
        auto same = [](const levels &a, const levels &b) {
            return a.ok && b.ok && a.finite && b.finite && std::fabs(db(a.left) - db(b.left)) < 0.1 &&
                   std::fabs(db(a.right) - db(b.right)) < 0.1;
        };
        struct head_case { const char *what; f64 left; bool tracked; spatial_renderer::output out; u32 channel, sounds_as; };
        const head_case cases[]{
            {"turned left 30, C", 30, true, spatial_renderer::output::headphones, 1, 2},
            {"turned left 30, L", 30, true, spatial_renderer::output::headphones, 0, 1},
            {"turned right 30, C", -30, true, spatial_renderer::output::headphones, 1, 0},
            {"no tracked head, C", 30, false, spatial_renderer::output::headphones, 1, 1},
            {"built-in speakers, turned left 30, C", 30, true, spatial_renderer::output::built_in_speakers, 1, 1},
        };
        for (const head_case &c : cases) {
            const head_angles a = mixer_head_angles(turned(c.left));
            spatial_renderer::publish_head(c.tracked, a.yaw, a.pitch, a.roll);
            spatial_renderer follower, plain;
            if (!follower.init(48000.0, block, c.out) || !plain.init(48000.0, block, c.out)) return 2;
            follower.follow_head();
            const levels got = measure(follower, c.channel), want = measure(plain, c.sounds_as);
            if (!same(got, want)) {
                failures++;
                std::printf("HEAD FAIL %s: left %.2f right %.2f, want %s's %.2f %.2f\n", c.what, db(got.left),
                            db(got.right), names[c.sounds_as], db(want.left), db(want.right));
            }
        }
        // The mixer builds the filters for a turned head while it plays: its first fraction of a
        // second differs from one renderer to the next.
        struct head_set { f32 yaw, pitch, roll; u32 channel; };
        const head_set sets[]{{0.0f, 35.0f, 0.0f, 0}, {0.0f, 0.0f, -40.0f, 0}, {20.0f, -25.0f, 30.0f, 3}};
        auto render_tone = [](spatial_renderer &renderer, u32 channel) {
            constexpr u32 frames = 48000;
            std::vector<f32> in[6], out(frames * 2);
            for (auto &c : in) c.assign(frames, 0.0f);
            u32 seed = 7;
            for (u32 k = 0; k < frames; k++) {
                seed = seed * 1664525u + 1013904223u;
                in[channel][k] = 0.2f * (static_cast<f32>(seed >> 8) / 16777216.0f - 0.5f);
            }
            for (u32 at = 0; at < frames; at += block) {
                const f32 *blocks[6];
                for (u32 c = 0; c < 6; c++) blocks[c] = in[c].data() + at;
                renderer.render(blocks, out.data() + at, out.data() + frames + at, block);
            }
            return out;
        };
        auto largest_difference = [](const std::vector<f32> &a, const std::vector<f32> &b) {
            const size_t frames = a.size() / 2, from = frames - 12000;
            f32 d = 0.0f;
            for (size_t ear = 0; ear < 2; ear++)
                for (size_t k = from; k < frames; k++) d = std::max(d, std::fabs(a[ear * frames + k] - b[ear * frames + k]));
            return d;
        };
        for (const head_set &h : sets) {
            spatial_renderer::publish_head(true, h.yaw, h.pitch, h.roll);
            spatial_renderer follower, plain, swapped;
            if (!follower.init(48000.0, block, spatial_renderer::output::headphones) ||
                !plain.init(48000.0, block, spatial_renderer::output::headphones) ||
                !swapped.init(48000.0, block, spatial_renderer::output::headphones))
                return 2;
            follower.follow_head();
            plain.set_head(h.yaw, h.pitch, h.roll);
            swapped.set_head(h.yaw, h.roll, h.pitch);
            const auto got = render_tone(follower, h.channel), want = render_tone(plain, h.channel),
                       other = render_tone(swapped, h.channel);
            if (largest_difference(got, want) > 1e-6f || largest_difference(want, other) < 1e-3f) {
                failures++;
                std::printf("HEAD FAIL published yaw %.0f pitch %.0f roll %.0f: off set_head's by %g (a swap by %g)\n",
                            h.yaw, h.pitch, h.roll, largest_difference(got, want), largest_difference(want, other));
            }
        }
        spatial_renderer::publish_head(false, 0.0f, 0.0f, 0.0f);
        std::printf("head: %s\n", failures != before ? "FAILED" : "the room turns against the listener's head");
    }
    {
        const i32 before = failures;
        auto block_of = [](spatial_renderer &renderer) {
            std::vector<f32> silence(block, 0.0f), left(block), right(block);
            const f32 *blocks[6];
            for (auto &b : blocks) b = silence.data();
            return renderer.render(blocks, left.data(), right.data(), block) && renderer.ready();
        };
        constexpr u64 published = (1ull << 63) | 3000ull | 1000ull << 16 | 500ull << 32;
        auto expect = [&](bool good, const char *what) {
            if (!good) {
                failures++;
                std::printf("MIXER TRACKING FAIL: %s\n", what);
            }
        };
        spatial_renderer phones, speakers;
        if (!phones.init(48000.0, block, spatial_renderer::output::headphones) ||
            !speakers.init(48000.0, block, spatial_renderer::output::built_in_speakers))
            return 2;
        phones.follow_head();
        expect(block_of(phones) && block_of(speakers), "renders before the switch");
        expect(!phones.mixer_tracking_active() && !speakers.mixer_tracking_active(), "off until asked for");
        spatial_renderer::set_mixer_head_tracking(true);
        spatial_renderer::publish_head(true, 30.0f, 10.0f, 5.0f);
        expect(block_of(phones) && block_of(speakers), "renders across the switch on");
        expect(phones.mixer_tracking_active(), "on at the next block on headphones");
        expect(!speakers.mixer_tracking_active(), "never on speakers");
        expect(phones.applied_head == 0, "a published head is not applied over the mixer's own tracking");
        spatial_renderer fresh;
        if (!fresh.init(48000.0, block, spatial_renderer::output::headphones)) return 2;
        expect(fresh.mixer_tracking_active(), "on in a renderer built while asked for");
        spatial_renderer::set_mixer_head_tracking(false);
        expect(block_of(phones) && block_of(speakers), "renders across the switch off");
        expect(!phones.mixer_tracking_active(), "off again at the next block");
        expect(phones.applied_head == published, "the published head again once the mixer stops tracking");
        spatial_renderer::publish_head(false, 0.0f, 0.0f, 0.0f);
        std::printf("mixer head tracking: %s\n", failures != before ? "FAILED" : "follows the switch, headphones only");
    }
    std::printf("the default output is %s\n", output_label(spatial_renderer::default_output()));
    return failures ? 1 : 0;
}

bool read_wav51(const char *path, std::vector<f32> (&out)[6], u32 &rate) {
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    std::vector<u8> bytes;
    u8 buffer[65536];
    for (size_t n; (n = std::fread(buffer, 1, sizeof buffer, f)) > 0;) bytes.insert(bytes.end(), buffer, buffer + n);
    std::fclose(f);
    if (bytes.size() < 12 || std::memcmp(bytes.data(), "RIFF", 4) || std::memcmp(bytes.data() + 8, "WAVE", 4)) return false;
    u32 channels = 0, bits = 0;
    const u8 *data = nullptr;
    size_t data_bytes = 0;
    for (size_t at = 12; at + 8 <= bytes.size();) {
        u32 size;
        std::memcpy(&size, bytes.data() + at + 4, 4);
        if (!std::memcmp(bytes.data() + at, "fmt ", 4)) {
            u16 c, b;
            std::memcpy(&c, bytes.data() + at + 10, 2);
            std::memcpy(&rate, bytes.data() + at + 12, 4);
            std::memcpy(&b, bytes.data() + at + 22, 2);
            channels = c;
            bits = b;
        } else if (!std::memcmp(bytes.data() + at, "data", 4)) {
            data = bytes.data() + at + 8;
            data_bytes = std::min<size_t>(size, bytes.size() - at - 8);
        }
        at += 8 + size + (size & 1);
    }
    if (channels != 6 || bits != 16 || !data) return false;
    const size_t frames = data_bytes / 12;
    // The file's L R C LFE Ls Rs to the renderer's L C R Ls Rs LFE.
    static const u32 from[6]{0, 2, 1, 4, 5, 3};
    for (u32 c = 0; c < 6; c++) {
        out[c].resize(frames);
        for (size_t k = 0; k < frames; k++) {
            i16 v;
            std::memcpy(&v, data + k * 12 + from[c] * 2, 2);
            out[c][k] = static_cast<f32>(v) / 32768.0f;
        }
    }
    return true;
}

bool write_wav_stereo(const char *path, const std::vector<f32> &left, const std::vector<f32> &right, u32 rate) {
    FILE *f = std::fopen(path, "wb");
    if (!f) return false;
    const u32 ndata = static_cast<u32>(left.size() * 4), riff = 36 + ndata, fmtlen = 16, byterate = rate * 4;
    const u16 fmt = 1, ch = 2, align = 4, bits = 16;
    std::fwrite("RIFF", 1, 4, f); std::fwrite(&riff, 4, 1, f); std::fwrite("WAVE", 1, 4, f);
    std::fwrite("fmt ", 1, 4, f); std::fwrite(&fmtlen, 4, 1, f); std::fwrite(&fmt, 2, 1, f); std::fwrite(&ch, 2, 1, f);
    std::fwrite(&rate, 4, 1, f); std::fwrite(&byterate, 4, 1, f); std::fwrite(&align, 2, 1, f); std::fwrite(&bits, 2, 1, f);
    std::fwrite("data", 1, 4, f); std::fwrite(&ndata, 4, 1, f);
    for (size_t k = 0; k < left.size(); k++) {
        const f32 pair[2]{left[k], right[k]};
        for (f32 v : pair) {
            v = v < -1.0f ? -1.0f : v > 1.0f ? 1.0f : v;
            const i16 s = static_cast<i16>(std::lrint(v * 32767.0f));
            std::fwrite(&s, 2, 1, f);
        }
    }
    std::fclose(f);
    return true;
}
}

int main(int argc, char **argv) {
    std::string output = "headphones";
    f32 yaw = 0.0f;
    std::vector<std::string> files;
    bool test = false;
    for (i32 a = 1; a < argc; a++) {
        const std::string arg = argv[a];
        if (arg == "--test") test = true;
        else if (arg == "--output" && a + 1 < argc) output = argv[++a];
        else if (arg == "--yaw" && a + 1 < argc) yaw = std::strtof(argv[++a], nullptr);
        else files.push_back(arg);
    }
    if (test) return run_test(parse_output(output));
    if (files.size() != 2) {
        std::fprintf(stderr, "usage: spatial-render --test [--output headphones|builtin|external]\n"
                             "       spatial-render IN51.wav OUT.wav [--output ...] [--yaw DEGREES]\n");
        return 2;
    }
    std::vector<f32> in[6];
    u32 rate = 0;
    if (!read_wav51(files[0].c_str(), in, rate)) {
        std::fprintf(stderr, "spatial-render: %s is not a 16-bit 6-channel WAV\n", files[0].c_str());
        return 1;
    }
    spatial_renderer renderer;
    if (!renderer.init(rate, block, parse_output(output))) return 1;
    renderer.set_head(yaw, 0.0f, 0.0f);
    const size_t frames = in[0].size() / block * block;
    std::vector<f32> left(frames), right(frames);
    for (size_t at = 0; at < frames; at += block) {
        const f32 *blocks[6];
        for (u32 c = 0; c < 6; c++) blocks[c] = in[c].data() + at;
        renderer.render(blocks, left.data() + at, right.data() + at, block);
    }
    if (!write_wav_stereo(files[1].c_str(), left, right, rate)) return 1;
    std::printf("spatial-render: %zu frames at %u Hz -> %s (latency %.4f s)\n", frames, rate, files[1].c_str(),
                renderer.latency());
    return 0;
}
