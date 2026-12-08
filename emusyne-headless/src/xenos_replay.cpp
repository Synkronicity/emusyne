// xenos-replay: a Xenos draw dump (XBOX360_DUMP, xenos_dump.h) run again on a command processor
// and renderer of its own, from the dump's inputs alone. Each event's registers and shaders are set,
// the RAM it read put back as the dump holds it, and its draw packet run (xenos::core::draw): what
// the capture and renderer do with it now. Writes results.txt (an event a line: its frame, what it
// was, and for a resolve the hash of its destination afterwards) and each frame's front buffer as a
// PNG. A dump that stopped the machine ends at that event: the replay says whether it stops there
// the same way, or draws it now.
#include "headless.h"

#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(xbox360)
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>

#include "render/xenos_host_renderer_vk.h"
#include "stb_image_write.h"
#include "system/xbox360/xenos_cp.h"
#include "system/xbox360/xenos_draw.h"
#include "system/xbox360/xenos_dump.h"
#include "system/xbox360/xenos_tiling.h"
#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"

namespace headless {
namespace X = XBOX360::XENOS;

namespace {
constexpr u64 RAM_BYTES = 512ull << 20;

// The front buffer as the scan-out reads it: 32-bit pixels, tiled, blue in the first byte.
bool write_front(const std::string &path, const u8 *ram, u32 address, u32 pitch, u32 height) {
    if (!pitch || !height || pitch > 8192 || height > 8192) return false;
    std::vector<u8> rgba(size_t{pitch} * height * 4);
    for (u32 y = 0; y < height; ++y)
        for (u32 x = 0; x < pitch; ++x) {
            const u64 at = address + 4ull * X::tiled_offset_2d(x, y, pitch, 2);
            u8 *o = &rgba[(size_t{y} * pitch + x) * 4];
            if (at + 4 > RAM_BYTES) continue;
            o[0] = ram[at + 2], o[1] = ram[at + 1], o[2] = ram[at], o[3] = 255;
        }
    return stbi_write_png(path.c_str(), static_cast<int>(pitch), static_cast<int>(height), 4, rgba.data(), static_cast<int>(pitch * 4)) != 0;
}
} // namespace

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
    X::dump_file dump;
    std::string error;
    if (!dump.load(argv[2], error)) {
        std::fprintf(stderr, "xenos-replay: %s\n", error.c_str());
        return 1;
    }
    if (dump.register_count != X::REG::REGISTER_COUNT) {
        std::fprintf(stderr, "xenos-replay: the dump's register file is %u words, this build's %u\n", dump.register_count, X::REG::REGISTER_COUNT);
        return 1;
    }
    std::fprintf(stderr, "xenos-replay: %zu events, %zu blobs\n", dump.events.size(), dump.blobs.size());
    // RAM as the console's: zeros (pages made as written), each event's reads put back.
    u8 *ram = static_cast<u8 *>(std::calloc(RAM_BYTES, 1));
    if (!ram) {
        std::fprintf(stderr, "xenos-replay: no memory for RAM\n");
        return 1;
    }
    struct ram_owner {
        u8 *p;
        ~ram_owner() { std::free(p); }
    } owner{ram};
    auto cp = std::make_unique<X::core>();
    cp->port.ram = ram;
    cp->port.ram_size = RAM_BYTES;
    // XBOX360_RESOLVE_TRACE as the machine reads it at its reset (with XBOX360_RESOLVE_DUMP: each
    // resolve's image).
    cp->resolve_trace = std::getenv("XBOX360_RESOLVE_TRACE") != nullptr;
    cp->draw_trace = cp->resolve_trace && std::getenv("XBOX360_RESOLVE_TRACE")[0] == '2';
    xenos_host_renderer renderer;
    if (!renderer.attach(*cp)) {
        std::fprintf(stderr, "xenos-replay: no renderer\n");
        return 1;
    }
    std::unordered_map<u64, std::shared_ptr<const X::shader>> shaders;
    const auto shader = [&](u64 blob, bool pixel) -> std::shared_ptr<const X::shader> {
        if (!blob) return nullptr;
        auto &s = shaders[blob ^ pixel];
        if (!s) {
            const auto &bytes = dump.blobs[blob];
            std::vector<u32> words(bytes.size() / 4);
            std::memcpy(words.data(), bytes.data(), words.size() * 4);
            s = X::load_shader(pixel, std::move(words));
        }
        return s;
    };
    FILE *results = std::fopen((out_dir + "/results.txt").c_str(), "w");
    if (!results) {
        std::fprintf(stderr, "xenos-replay: %s/results.txt could not be written\n", out_dir.c_str());
        return 1;
    }
    // Each frame's picture: the resolve into the surface the scan-out shows (its base, and the
    // pitch and height the resolve gives: a tiled resolve gives the whole surface's); else, where the
    // frame draws into the other of two buffers, its last 8:8:8:8 resolve of at least 640x360.
    struct front_surface {
        u32 address{}, pitch{}, height{};
    } front, last_big;
    u64 frame = dump.events.empty() ? 0 : dump.events[0].frame, pngs = 0;
    const auto frame_done = [&] {
        const front_surface &shown = front.pitch ? front : last_big;
        if (!shown.pitch || frame < png_from || frame > png_to) return;
        char name[64];
        std::snprintf(name, sizeof name, "/frame_%06llu.png", static_cast<unsigned long long>(frame));
        if (write_front(out_dir + name, ram, shown.address, shown.pitch, shown.height)) ++pngs;
    };
    // XBOX360_REPLAY_SKIP=a-b,c,...: the draws among those events not run (their registers and reads
    // still set; resolves run): which draws make what, by halves.
    std::vector<std::pair<size_t, size_t>> skip;
    if (const char *e = std::getenv("XBOX360_REPLAY_SKIP")) {
        for (const char *p = e; *p;) {
            char *end{};
            const size_t a = std::strtoull(p, &end, 10);
            size_t b = a;
            if (*end == '-') b = std::strtoull(end + 1, &end, 10);
            skip.emplace_back(a, b);
            p = *end == ',' ? end + 1 : end;
            if (end == p && *p) break;
        }
    }
    const auto skipped = [&](size_t n) {
        for (const auto &[a, b] : skip)
            if (n >= a && n <= b) return true;
        return false;
    };
    std::vector<std::pair<u32, u32>> resolved;
    char why[1024];
    u64 resolves = 0, draws = 0;
    i32 status = 0;
    for (size_t n = 0; n < dump.events.size(); ++n) {
        const X::dump_event &e = dump.events[n];
        if (e.frame != frame) {
            char settle_why[512] = {};
            if (!cp->finish_commands(settle_why, sizeof settle_why)) std::fprintf(stderr, "xenos-replay: %s\n", settle_why);
            frame_done();
            frame = e.frame;
            front = last_big = {};
        }
        for (const auto &[index, value] : e.registers)
            if (index < cp->file.size()) cp->file[index] = value;
        cp->set_shaders(shader(e.vs, false), shader(e.ps, true));
        static const long show_reads = std::getenv("XBOX360_REPLAY_SHOW") ? std::atol(std::getenv("XBOX360_REPLAY_SHOW")) : -1;
        for (const auto &r : e.reads) {
            const auto found = dump.blobs.find(r.blob);
            if (found == dump.blobs.end() || found->second.size() != r.bytes || u64{r.address} + r.bytes > RAM_BYTES) continue;
            if (static_cast<long>(n) == show_reads) {
                // How the dumped run's bytes differ from what this replay's own work left there.
                size_t differ = 0, first = ~size_t{0};
                for (size_t i = 0; i < r.bytes; ++i)
                    if (ram[r.address + i] != found->second[i]) {
                        ++differ;
                        if (first == ~size_t{0}) first = i;
                    }
                std::fprintf(stderr, "[replay show] event %zu reads %08x, %u bytes: %zu differ from the replay's RAM (first at +%zx)\n", n,
                             r.address, r.bytes, differ, first == ~size_t{0} ? size_t{0} : first);
            }
            // XBOX360_REPLAY_OWN_RESOLVES=1: a read inside a destination this replay resolved keeps the
            // replay's bytes (what its own resolves made), not the dumped run's.
            static const bool own = std::getenv("XBOX360_REPLAY_OWN_RESOLVES") != nullptr;
            if (own && std::any_of(resolved.begin(), resolved.end(), [&](const auto &d) {
                    return u64{r.address} < u64{d.first} + d.second && u64{d.first} < u64{r.address} + r.bytes;
                }))
                continue;
            std::memcpy(ram + r.address, found->second.data(), r.bytes);
        }
        cp->forget_texture_reads();
        cp->last_resolve = {};
        why[0] = 0;
        const u32 mode = cp->file[X::CTX::RB_MODECONTROL] & 7;
        // XBOX360_REPLAY_SHOW=n: that event's shaders (their words, for a SPIR-V look), each texture
        // fetch's constant, and the pixel shader's float constants it may read (c0-c31).
        static const long show = std::getenv("XBOX360_REPLAY_SHOW") ? std::atol(std::getenv("XBOX360_REPLAY_SHOW")) : -1;
        if (static_cast<long>(n) == show) {
            for (u32 k = 0; k < 2; ++k) {
                const auto sh = shader(k ? e.ps : e.vs, k);
                if (!sh) continue;
                std::fprintf(stderr, "[replay show] event %zu %s shader, %zu words:", n, k ? "pixel" : "vertex", sh->words.size());
                for (size_t i = 0; i < sh->words.size(); ++i) std::fprintf(stderr, "%s%08x", i % 12 ? " " : "\n", sh->words[i]);
                std::fprintf(stderr, "\n");
                for (const auto &st : sh->program.steps) {
                    if (st.what != X::UCODE::step::kind::texture_fetch) continue;
                    const u32 *f = &cp->file[X::render_command::FETCH_BASE + 6 * st.tfetch.slot];
                    std::fprintf(stderr, "[replay show] %s texture fetch slot %u (dimension %u): %08x %08x %08x %08x %08x %08x\n",
                                 k ? "pixel" : "vertex", st.tfetch.slot, st.tfetch.dimension, f[0], f[1], f[2], f[3], f[4], f[5]);
                }
            }
            for (u32 c = 0; c < 32; ++c) {
                const u32 *v = &cp->file[X::render_command::ALU_BASE + 4 * (256 + c)];
                std::fprintf(stderr, "[replay show] ps c%u: %g %g %g %g\n", c, std::bit_cast<float>(v[0]), std::bit_cast<float>(v[1]),
                             std::bit_cast<float>(v[2]), std::bit_cast<float>(v[3]));
            }
        }
        if (mode != 6 && skipped(n)) {
            std::fprintf(results, "%zu frame %llu draw (skipped)\n", n, static_cast<unsigned long long>(e.frame));
            continue;
        }
        const bool ran = cp->draw(e.initiator, e.dma_base, e.dma_size, why, sizeof why);
        if (!ran) {
            const bool same = !e.ran && e.why == why;
            std::fprintf(results, "%zu frame %llu stopped: %s%s\n", n, static_cast<unsigned long long>(e.frame), why,
                         e.ran ? " (the dump ran it)" : same ? " (as dumped)" : "");
            std::fprintf(stderr, "xenos-replay: event %zu (frame %llu) stopped: %s%s\n", n, static_cast<unsigned long long>(e.frame), why,
                         e.ran ? " (the dump ran it)" : same ? " (as the dump did)" : "");
            if (!e.ran && !same) std::fprintf(stderr, "xenos-replay: the dump stopped it with: %s\n", e.why.c_str());
            status = e.ran ? 3 : 0;
            break;
        }
        if (cp->last_resolve.second) {
            // Its destination as it is now: waited for, its bytes in RAM (the replay's resolves are
            // not left pending).
            const auto [at, bytes] = cp->last_resolve;
            resolved.emplace_back(at, bytes);
            const u64 hash = u64{at} + bytes <= RAM_BYTES ? XXH3_64bits(ram + at, bytes) : 0;
            std::fprintf(results, "%zu frame %llu resolve %08x %u bytes %016llx\n", n, static_cast<unsigned long long>(e.frame), at, bytes,
                         static_cast<unsigned long long>(hash));
            ++resolves;
            const u32 base = cp->file[X::CTX::RB_COPY_DEST_BASE] & 0x1ffff000u, pitch = cp->file[X::CTX::RB_COPY_DEST_PITCH] & 0x3fff,
                      height = (cp->file[X::CTX::RB_COPY_DEST_PITCH] >> 16) & 0x3fff;
            if (e.front && base == e.front) front = {base, pitch, height};
            if (((cp->file[X::CTX::RB_COPY_DEST_INFO] >> 7) & 0x3f) == 6 && pitch >= 640 && height >= 360) last_big = {base, pitch, height};
        } else {
            std::fprintf(results, "%zu frame %llu %s\n", n, static_cast<unsigned long long>(e.frame), mode == 6 ? "resolve (no copy)" : "draw");
            ++draws;
        }
        if (!e.ran) {
            std::fprintf(results, "%zu: the dump stopped here (%s); the replay ran it\n", n, e.why.c_str());
            std::fprintf(stderr, "xenos-replay: event %zu stopped the dumped run (%s); it runs now\n", n, e.why.c_str());
        }
    }
    if (!cp->finish_commands(why, sizeof why)) {
        std::fprintf(stderr, "xenos-replay: %s\n", why);
        status = 1;
    }
    frame_done();
    std::fclose(results);
    std::fprintf(stderr, "xenos-replay: %llu draws, %llu resolves, %llu frames written to %s\n", static_cast<unsigned long long>(draws),
                 static_cast<unsigned long long>(resolves), static_cast<unsigned long long>(pngs), out_dir.c_str());
    renderer.detach();
    return status;
}

} // namespace headless
#endif
