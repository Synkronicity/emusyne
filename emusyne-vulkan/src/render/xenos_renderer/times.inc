void xenos_renderer::census_pass(u32 kind, VkExtent2D extent, const target *const *attachments, u32 count) {
    static const bool on = test_env("XBOX360_PASS_CENSUS") != nullptr;
    if (!on) return;
    static std::array<u64, 3> passes{}, bytes{};
    static std::map<std::pair<u32, u32>, u64> sizes; // draws' framebuffers by extent
    static u64 last_batch = 0;
    u64 b = 0;
    for (u32 i = 0; i < count; ++i) {
        const target *t = attachments[i];
        if (!t) continue;
        const u64 bpp = t->depth ? (depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ? 5 : 4)
                        : t->img.format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16 : t->img.format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
        b += u64{extent.width} * extent.height * bpp * static_cast<u64>(t->samples);
    }
    ++passes[kind];
    bytes[kind] += b;
    if (kind == 2) ++sizes[{extent.width, extent.height}];
    if (batch_number >= last_batch + 600) {
        last_batch = batch_number;
        std::fprintf(stderr, "[xenos passes] the last 600 batches: EDRAM copies %llu (%.0f MB), clears %llu (%.0f MB), draws %llu (%.0f MB); draws' extents:",
                     static_cast<unsigned long long>(passes[0]), bytes[0] / 1e6, static_cast<unsigned long long>(passes[1]), bytes[1] / 1e6,
                     static_cast<unsigned long long>(passes[2]), bytes[2] / 1e6);
        for (const auto &[e, n] : sizes) std::fprintf(stderr, " %ux%u:%llu", e.first, e.second, static_cast<unsigned long long>(n));
        std::fprintf(stderr, "\n");
        passes.fill(0);
        bytes.fill(0);
        sizes.clear();
    }
}

void xenos_renderer::job_ended(u64 ns) {
    static const u64 limit = [] {
        const char *e = test_env("XBOX360_JOB_MS");
        return (e ? std::strtoull(e, nullptr, 0) : 100) * 1'000'000ull;
    }();
    if (!limit || ns < limit || job_lines >= 2000) return;
    ++job_lines;
    char stamp[16];
    wall_stamp(stamp);
    const job_account &j = job_now;
    const u64 known = j.fence_ns + j.parts_ns + j.results_ns + j.built_ns + j.waited_ns + j.moment_ns + j.state_ns + j.helpers_ns;
    const auto ms = [](u64 t) { return static_cast<double>(t) / 1e6; };
    std::fprintf(stderr,
                 "[xenos] %s a render job took %.0f ms: %.0f ms for the GPU to end %u earlier batches (interpreted draws in them at cost %llu, in %u "
                 "further parts), %.0f ms for its own earlier parts, %.0f ms taking results into RAM; %.0f ms building %u pipelines here, %.0f ms "
                 "waiting for %u, %.0f ms in %u moments for pipelines a compile thread had (%u ended without), %.0f ms for %u of the interpreter's "
                 "states; %.0f ms for the textures' helpers; the rest %.0f ms. %u commands, %u draws by the interpreter at cost %llu in %u further parts, %u "
                 "too costly for it, %u left out. Its phases: %.0f ms before recording, %.0f ms textures, %.0f ms looking ahead for pipelines, %.0f ms "
                 "for %u a thread had in some ms, %.0f ms passes and draws, %.0f ms making %u pipelines for copies between targets\n",
                 stamp, ms(ns), ms(j.fence_ns), j.fences, static_cast<unsigned long long>(j.fence_cost), j.fence_parts, ms(j.parts_ns), ms(j.results_ns),
                 ms(j.built_ns), j.built, ms(j.waited_ns), j.waited, ms(j.moment_ns), j.moments, j.moments_without, ms(j.state_ns), j.states,
                 ms(j.helpers_ns), ms(ns > known ? ns - known : 0), j.commands, j.interpreted, static_cast<unsigned long long>(j.cost), j.parts, j.costly,
                 j.left_out, ms(j.before_ns), ms(j.textures_ns), ms(j.ahead_ns), ms(j.settle_ns), j.settled, ms(j.draws_ns), ms(j.copies_ns), j.copies);
}

namespace {
// The batch being recorded's makeup (in_flight::makeup): 0 draws, 1 resolves, 2 render passes
// begun, 3 EDRAM copy regions, 4 EDRAM copy commands, 5 texture decodes, 6 resolve encodes, 7 texture
// uploads.
std::array<u32, 8> recording_makeup{};

struct clock_point_holder {
    std::chrono::steady_clock::time_point at{};
    bool set{};
};

// XBOX360_RENDER_TIMES set: each job's phases timed, summed and printed every 500 jobs.
struct job_times {
    bool on = test_env("XBOX360_RENDER_TIMES") != nullptr;
    bool empty = on && test_env("XBOX360_RENDER_TIMES")[0] == '2';
    bool each = on && test_env("XBOX360_RENDER_TIMES")[0] == '3';
    // =4: a timestamp at each end of a batch only (one after every command splits each render pass
    // on a tiling GPU, Apple's, and the time measured is mostly that): the GPU's busy time.
    // =5: as 4, and a timestamp wherever the work changes kind with no pass open: the GPU's time by
    // kind (passes by their targets, EDRAM copies, readbacks, encodes, decodes).
    bool phases = on && test_env("XBOX360_RENDER_TIMES")[0] == '5';
    bool whole = on && (test_env("XBOX360_RENDER_TIMES")[0] == '4' || phases);
    // A replay repeating its dump (XBOX360_REPLAY_REPEAT): reported once a pass, not every 500 jobs.
    bool quiet{};
    std::array<double, 8> phase_ms{};
    std::array<u64, 8> phase_n{};
    // Why draw passes ended: a resolve, a texture's decode, an EDRAM sync, other targets, the batch's end.
    std::array<u64, 6> pass_ends{};
    // Decodes of textures read from a resolve's GPU copy (=5): how many, and how many repeat a key (the
    // copy, its write, the address, the layout) an earlier batch decoded: work a cache across batches
    // would save. The keys of the last 65,536 decodes.
    u64 decodes_n{}, decodes_repeat{};
    // The renderer's encode census (XBOX360_ENCODE_CENSUS) since the last print, handed in before each.
    std::array<u64, 6> census_counts{};
    bool census_on{};
    // And by texture format, size and whether tiled (the format's number, width, height, tiled): count.
    std::map<std::tuple<u32, u32, u32, u32>, u64> decode_shapes;
    std::unordered_set<u64> decode_keys;
    std::deque<u64> decode_order;
    void note_decode(u64 key) {
        ++decodes_n;
        if (decode_keys.count(key)) {
            ++decodes_repeat;
            return;
        }
        decode_keys.insert(key);
        decode_order.push_back(key);
        if (decode_order.size() > 65536) decode_keys.erase(decode_order.front()), decode_order.pop_front();
    }
    // Passes by target (width, height, samples, formats) and draws a pass: time and count.
    std::map<std::tuple<u32, u32, u32, u32, u32>, std::pair<double, u64>> pass_ms;
    // =3: draws' GPU time by their shaders (pixel, vertex), since the last print.
    struct shader_time { double ms{}, longest{}; u64 n{}; u32 ps_words{}; };
    std::map<std::pair<u64, u64>, shader_time> by_shader;
    double batches_gpu{}, batches_gpu_printed{};
    clock_point_holder last_print{};
    double targets{}, record{}, gpu{}, readback{}, empty_ms{}, waited{};
    // Of record: binding the draws' textures (decodes, uploads, sets) and the loop recording the passes and draws.
    double rec_textures{}, rec_draws{};
    // GPU timestamps (each slot's query pool): 0 at the start, 1 after the texture uploads, 2 + n
    // after command n.
    double period{};
    double uploads_gpu{}, draws_gpu{}, resolves_gpu{}, clears_gpu{};
    u64 draws{}, edram_copies{};
    u64 jobs{}, commands{}, resolves{};
    using clock = std::chrono::steady_clock;
    static double ms(clock::time_point a, clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }
    // (In one write: on the render thread, some hundred lines each written by itself took it 60 to 130 ms on Windows, every 500 jobs.)
    std::string report;
    void say(const char *format, ...) __attribute__((format(printf, 2, 3))) {
        char line[1024];
        va_list args;
        va_start(args, format);
        const int n = std::vsnprintf(line, sizeof line, format, args);
        va_end(args);
        if (n > 0) report.append(line, std::min<size_t>(static_cast<size_t>(n), sizeof line - 1));
    }
    void print() {
        report.clear();
        if (each && !by_shader.empty()) {
            std::vector<std::pair<std::pair<u64, u64>, shader_time>> v(by_shader.begin(), by_shader.end());
            std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second.ms > b.second.ms; });
            double all = 0, interpreted = 0;
            for (const auto &e : v) all += e.second.ms, interpreted += e.second.ps_words >> 31 ? e.second.ms : 0;
            say("[xenos draw times] draws' GPU time %.0f ms since the last, %.0f ms of it interpreted, by shaders (pixel, vertex):\n", all, interpreted);
            for (size_t i = 0; i < v.size() && i < 12; ++i)
                say("[xenos draw times]   %s ps %016llx (%u words) vs %016llx: %.1f ms in %llu draws (%.3f ms each, the longest %.3f)\n",
                             v[i].second.ps_words >> 31 ? "interpreted" : "own", static_cast<unsigned long long>(v[i].first.first), v[i].second.ps_words & ~(1u << 31),
                             static_cast<unsigned long long>(v[i].first.second), v[i].second.ms,
                             static_cast<unsigned long long>(v[i].second.n), v[i].second.ms / std::max<u64>(1, v[i].second.n), v[i].second.longest);
            by_shader.clear();
        }
        say("[xenos times] %llu jobs, %llu commands, %llu resolves: targets %.0f ms, record %.0f ms (textures %.0f, passes and draws %.0f), submit %.0f ms, fence waits %.0f ms, readback %.0f ms, empty submits %.0f ms; "
                     "GPU: uploads %.0f ms, %llu draws %.0f ms, resolves %.0f ms, clears %.0f ms; EDRAM copy regions %llu\n",
                     (unsigned long long)jobs, (unsigned long long)commands, (unsigned long long)resolves, targets, record, rec_textures, rec_draws, gpu, waited, readback, empty_ms,
                     uploads_gpu, (unsigned long long)draws, draws_gpu, resolves_gpu, clears_gpu, (unsigned long long)edram_copies);
        if (whole) {
            const auto now = clock::now();
            if (last_print.set) {
                const double wall = ms(last_print.at, now), busy = batches_gpu - batches_gpu_printed;
                say("[xenos times] the GPU busy %.0f ms of the last %.0f ms (%.0f%%)\n", busy, wall, wall > 0 ? 100.0 * busy / wall : 0.0);
            }
            last_print = {now, true};
            batches_gpu_printed = batches_gpu;
        }
        if (phases) {
            static const char *names[] = {"other", "passes", "clears", "EDRAM copies", "copies into resolves' pictures and buffers", "encodes", "decodes", "uploads"};
            say("[xenos phases] GPU by kind since the last:");
            for (u32 k = 0; k < 8; ++k) say(" %s %.0f ms (%llu)", names[k], phase_ms[k], (unsigned long long)phase_n[k]);
            say("; passes ended by a resolve %llu, a decode %llu, an EDRAM sync %llu, other targets %llu, the batch's end %llu, "
                         "a part's end %llu\n",
                         (unsigned long long)pass_ends[0], (unsigned long long)pass_ends[1], (unsigned long long)pass_ends[2],
                         (unsigned long long)pass_ends[3], (unsigned long long)pass_ends[4], (unsigned long long)pass_ends[5]);
            pass_ends.fill(0);
            say("[xenos phases]   decodes from a resolve's GPU copy: %llu, %llu of them a key an earlier batch decoded\n",
                         (unsigned long long)decodes_n, (unsigned long long)decodes_repeat);
            if (census_on) {
                const auto &k = census_counts;
                say("[xenos encode census] encodes %llu, kept %llu, kept and replaced unread %llu; reads: decodes %llu, display %llu, releases %llu\n",
                             (unsigned long long)k[0], (unsigned long long)k[1], (unsigned long long)k[2], (unsigned long long)k[3],
                             (unsigned long long)k[4], (unsigned long long)k[5]);
            }
            decodes_n = decodes_repeat = 0;
            {
                std::vector<std::pair<u64, std::tuple<u32, u32, u32, u32>>> by;
                for (const auto &[k, n] : decode_shapes) by.emplace_back(n, k);
                std::sort(by.rbegin(), by.rend());
                say("[xenos phases]   their shapes (format width x height, tiled):");
                for (size_t i = 0; i < by.size() && i < 10; ++i)
                    say(" %u %ux%u%s %llu;", std::get<0>(by[i].second), std::get<1>(by[i].second), std::get<2>(by[i].second),
                                 std::get<3>(by[i].second) ? " t" : "", (unsigned long long)by[i].first);
                say("\n");
                decode_shapes.clear();
            }
            std::vector<std::pair<double, std::tuple<u32, u32, u32, u32, u32>>> top;
            for (const auto &[key, v] : pass_ms) top.emplace_back(v.first, key);
            std::sort(top.rbegin(), top.rend());
            for (size_t i = 0; i < top.size() && i < 16; ++i) {
                const auto &[w, h, samples, formats, draws] = top[i].second;
                const auto &v = pass_ms[top[i].second];
                static const char *what[] = {"pass", "clear", "EDRAM copy into"};
                say("[xenos phases]   %s %ux%u x%u formats %08x, %u %s: %.1f ms in %llu (%.3f ms each)\n", what[std::min(w >> 16, 2u)],
                             w & 0xffff, h, samples, formats, draws, w >> 16 == 2 ? "regions" : "draws", v.first, (unsigned long long)v.second,
                             v.first / double(v.second));
            }
            phase_ms.fill(0);
            phase_n.fill(0);
            pass_ms.clear();
        }
        std::fwrite(report.data(), 1, report.size(), stderr);
    }
} times;

// At teardown: the jobs since the last report (every 500), so a replay's few are reported too (a benchmark).
void print_phase_times() {
    if (times.phases || (times.on && (times.jobs % 500 || times.quiet))) times.print();
}
} // namespace

// A replay's passes over its dump (XBOX360_REPLAY_REPEAT, a benchmark with the GPU warm): the timing report
// once a pass, begun again after each (the last at teardown).
void xenos_render_times_quiet() { times.quiet = true; }

void xenos_render_times_pass(unsigned pass) {
    if (!times.on) return;
    std::fprintf(stderr, "[xenos times] replay pass %u:\n", pass);
    times.print();
}
