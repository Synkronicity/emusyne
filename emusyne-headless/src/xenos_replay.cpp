// xenos-replay: a Xenos draw dump (XBOX360_DUMP, xenos_dump.h) run again on a command processor
// and renderer of its own, from the dump's inputs alone (xenos_replay_vk.h), EDRAM seeded as the dump
// began where it has seeds. Writes results.txt (an event a line: its frame, what it was, and for a
// resolve the hash of its destination afterwards) and each frame's front buffer as a PNG.
// XBOX360_REPLAY_NO_SEEDS=1 starts EDRAM from zeros; XBOX360_REPLAY_WIREFRAME=1 draws many-triangle
// draws as their edges; XBOX360_REPLAY_RESOLVES=1 writes every 8:8:8:8 resolve's picture too; XBOX360_REPLAY_BEFORE=dump replays
// another one first in the same process.
#include "headless.h"

#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(xbox360)
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

#include "render/xenos_replay_vk.h"
#include "stb_image_write.h"

namespace headless {

i32 xenos_replay(i32 argc, char **argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s xenos-replay <dump> <out dir> [frames to write as PNGs: all|none|first,last]\n", argv[0]);
        return 2;
    }
    const std::string out_dir = argv[3];
    u64 png_from = 0, png_to = ~0ull;
    if (argc > 4) {
        if (!std::strcmp(argv[4], "none")) png_to = 0;
        else if (std::strcmp(argv[4], "all") != 0) {
            char *end{};
            png_from = std::strtoull(argv[4], &end, 10);
            png_to = end && *end == ',' ? std::strtoull(end + 1, nullptr, 10) : png_from;
        }
    }
    std::filesystem::create_directories(out_dir);
    xenos_replay_options o;
    o.dump = argv[2];
    o.seeds = std::getenv("XBOX360_REPLAY_NO_SEEDS") == nullptr;
    o.wireframe = std::getenv("XBOX360_REPLAY_WIREFRAME") != nullptr;
    // XBOX360_RESOLVE_TRACE as the machine reads it at its reset (with XBOX360_RESOLVE_DUMP: each
    // resolve's image).
    o.resolve_trace = std::getenv("XBOX360_RESOLVE_TRACE") != nullptr;
    o.draw_trace = o.resolve_trace && std::getenv("XBOX360_RESOLVE_TRACE")[0] == '2';
    // XBOX360_REPLAY_SHOW=a,b-c,...: those events shown (results.txt gives each draw event its draw number).
    for (const char *p = std::getenv("XBOX360_REPLAY_SHOW"); p && *p;) {
        char *end{};
        const long a = std::strtol(p, &end, 10);
        if (end == p) break;
        const long b = *end == '-' ? std::strtol(end + 1, &end, 10) : a;
        o.show.push_back({a, b});
        p = *end == ',' ? end + 1 : end;
        if (!*end) break;
    }
    o.own_resolves = std::getenv("XBOX360_REPLAY_OWN_RESOLVES") != nullptr;
    o.sync = std::getenv("XBOX360_REPLAY_SYNC") && std::getenv("XBOX360_REPLAY_SYNC")[0] == '1';
    if (const char *e = std::getenv("XBOX360_REPLAY_PICTURE")) {
        char *end{};
        o.picture_address = static_cast<u32>(std::strtoul(e, &end, 16));
        if (*end == ',') o.picture_pitch = static_cast<u32>(std::strtoul(end + 1, &end, 0));
        if (*end == ',') o.picture_height = static_cast<u32>(std::strtoul(end + 1, &end, 0));
    }
    // XBOX360_REPLAY_SKIP=a-b,c,...: the draws among those events not run.
    if (const char *e = std::getenv("XBOX360_REPLAY_SKIP")) {
        for (const char *p = e; *p;) {
            char *end{};
            const size_t a = std::strtoull(p, &end, 10);
            size_t b = a;
            if (*end == '-') b = std::strtoull(end + 1, &end, 10);
            o.skip.emplace_back(a, b);
            p = *end == ',' ? end + 1 : end;
            if (end == p && *p) break;
        }
    }
    o.results = std::fopen((out_dir + "/results.txt").c_str(), "w");
    if (!o.results) {
        std::fprintf(stderr, "xenos-replay: %s/results.txt could not be written\n", out_dir.c_str());
        return 1;
    }
    u64 pngs = 0;
    o.frame_done = [&](u64 frame, u32 width, u32 height, const std::vector<u32> &rgba) {
        if (frame < png_from || frame > png_to) return;
        char name[64];
        std::snprintf(name, sizeof name, "/frame_%06llu.png", static_cast<unsigned long long>(frame));
        if (stbi_write_png((out_dir + name).c_str(), static_cast<int>(width), static_cast<int>(height), 4, rgba.data(),
                           static_cast<int>(width * 4)))
            ++pngs;
    };
    // XBOX360_REPLAY_RESOLVES=1: each 8:8:8:8 resolve's destination too, as r<event>_<address>.png, and
    // every resolve's destination bytes as RAM holds them, any format, as r<event>_<address>.bin.
    if (std::getenv("XBOX360_REPLAY_RESOLVES"))
        o.resolve_bytes = [&](size_t event, u32 address, const u8 *bytes, u32 size) {
            char name[64];
            std::snprintf(name, sizeof name, "/r%05zu_%08x.bin", event, address);
            if (FILE *f = std::fopen((out_dir + name).c_str(), "wb")) {
                std::fwrite(bytes, 1, size, f);
                std::fclose(f);
            }
        };
    if (std::getenv("XBOX360_REPLAY_RESOLVES"))
        o.resolve_done = [&](size_t event, u64, u32 address, u32 width, u32 height, bool, const std::vector<u32> &rgba) {
            char name[64];
            std::snprintf(name, sizeof name, "/r%05zu_%08x.png", event, address);
            stbi_write_png((out_dir + name).c_str(), static_cast<int>(width), static_cast<int>(height), 4, rgba.data(), static_cast<int>(width * 4));
        };
    xenos_replay_summary summary;
    std::string error;
    // XBOX360_REPLAY_BEFORE=dump: another dump (or the same) replayed first, on a machine of its own that has ended when this
    // one begins, as when one game follows another in the app. The pictures must be what they are without it: something kept
    // outside a machine had taken the first one's shadow maps for the second's.
    if (const char *e = std::getenv("XBOX360_REPLAY_BEFORE"); e && *e) {
        xenos_replay_options first;
        first.dump = e, first.seeds = o.seeds;
        xenos_replay_summary done;
        const int before = xenos_replay_run(first, done, error);
        std::fprintf(stderr, "xenos-replay: %s first: %llu draws, %llu resolves%s%s\n", e, static_cast<unsigned long long>(done.draws),
                     static_cast<unsigned long long>(done.resolves), before == 1 ? ", " : "", before == 1 ? error.c_str() : "");
        error.clear();
    }
    const int status = xenos_replay_run(o, summary, error);
    std::fclose(o.results);
    if (status == 1) std::fprintf(stderr, "xenos-replay: %s\n", error.c_str());
    std::fprintf(stderr, "xenos-replay: %llu draws, %llu resolves, %llu frames written to %s%s\n", static_cast<unsigned long long>(summary.draws),
                 static_cast<unsigned long long>(summary.resolves), static_cast<unsigned long long>(pngs), out_dir.c_str(),
                 summary.seeded ? " (EDRAM seeded as the dump began)" : "");
    if (summary.own_reads)
        std::fprintf(stderr, "xenos-replay: %llu reads of its own resolves, %llu bytes: %llu differ from the dumped run's (%.2f%%)\n",
                     static_cast<unsigned long long>(summary.own_reads), static_cast<unsigned long long>(summary.own_bytes),
                     static_cast<unsigned long long>(summary.own_differ), 100.0 * double(summary.own_differ) / double(summary.own_bytes));
    return status;
}

} // namespace headless
#endif
