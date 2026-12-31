#include "render/nvxx_renderer_vk.h"
#include "helpers/console_diagnostics.h"
#include "helpers/work_pool.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <type_traits>
#include <vector>

// A game's shader pack: what made each specialized pipeline its draws asked for, kept across runs in the
// game's folder, so the pipelines are built again before play after a driver or emulator update, or on
// another machine. It holds what makes a pipeline on any device (a draw's render state, topology, target
// blend and fragment words; a transform program's words), never a device's keys: generic_key is this
// device's.
namespace {
// The file: this header, then its draws (pipeline_compiler::pack_draw each), then its transforms (a length
// in words, then the program's words: its instruction count, then six words an instruction), all as the
// host stores them. A file that is anything else is not used, and a new pack replaces it.
struct pack_header {
    u32 magic{}, version{};
    u32 state_bytes{}, fragment_bytes{}; // sizeof render_state_t and fragment_words where it was written
    u32 draws{}, transforms{};
    u64 check{}; // FNV-1a over the words after the header
};
static_assert(sizeof(pack_header) == 32);
constexpr u32 pack_magic = 0x5053564e; // "NVSP"
// A new version for each change in what an entry's words mean: render_state_t's fields, the fragment
// words, the transform words.
constexpr u32 pack_version = 1;
constexpr u32 pack_draws_most = 65536, pack_transforms_most = 16384;
constexpr u32 pack_program_words_most = 1 + 136 * 6; // the XF holds 136 instructions
constexpr u64 check_basis = 0xcbf29ce484222325ull;
constexpr const char *pack_name = "nvxx-shader-pack.bin";

u64 pack_check(u64 hash, const void *data, size_t bytes) {
    const auto *at = static_cast<const u8 *>(data);
    for (size_t n = 0; n + sizeof(u32) <= bytes; n += sizeof(u32)) {
        u32 word;
        std::memcpy(&word, at + n, sizeof word);
        hash = (hash ^ word) * 0x100000001b3ull;
    }
    return hash;
}

// The folder's name is UTF-8, as the frontend gives it.
std::filesystem::path utf8_path(const std::string &text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}
}

void NVxx_renderer::open_shader_pack() {
    if (shader_pack_folder.empty() || !specializing) return;
    using pack_draw = pipeline_compiler::pack_draw;
    using render_state = NVxx::graphics::render_state_t;
    static_assert(std::is_trivially_copyable_v<pack_draw> &&
                      sizeof(pack_draw) == sizeof(render_state) + 4 + sizeof(fragment_words),
                  "a pack_draw is stored as it is held");
    const std::filesystem::path path = utf8_path(shader_pack_folder) / pack_name;
    const std::u8string name = path.u8string();
    shader_pack_path.assign(name.begin(), name.end());
    std::vector<pack_draw> draws;
    std::vector<std::vector<u32>> transforms;
    // Another machine's pack is data from anywhere: every count and length is checked before it is used.
    const auto read = [&]() -> const char * {
        std::error_code error;
        const std::uintmax_t size = std::filesystem::file_size(path, error);
        if (error) return nullptr; // none yet
        constexpr std::uintmax_t most = sizeof(pack_header) + std::uintmax_t{pack_draws_most} * sizeof(pack_draw) +
                                        std::uintmax_t{pack_transforms_most} * (1 + pack_program_words_most) * sizeof(u32);
        if (size > most) return "too large";
        if (size < sizeof(pack_header)) return "truncated";
        std::vector<u8> bytes(static_cast<size_t>(size));
        std::ifstream in(path, std::ios::binary);
        if (!in.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) return "unreadable";
        pack_header header;
        std::memcpy(&header, bytes.data(), sizeof header);
        if (header.magic != pack_magic) return "not a shader pack";
        if (header.version != pack_version || header.state_bytes != sizeof(render_state) ||
            header.fragment_bytes != sizeof(fragment_words))
            return "another version's";
        if (header.draws > pack_draws_most || header.transforms > pack_transforms_most) return "too many entries";
        size_t at = sizeof header;
        const size_t draw_bytes = size_t{header.draws} * sizeof(pack_draw);
        if (bytes.size() - at < draw_bytes) return "truncated";
        draws.resize(header.draws);
        std::memcpy(draws.data(), bytes.data() + at, draw_bytes);
        at += draw_bytes;
        for (const pack_draw &draw : draws)
            if (draw.assembly > static_cast<u8>(topology::line_quads) ||
                draw.blend > static_cast<u8>(NVxx::target_blend::pixel) || draw.blender > 1 || draw.unused)
                return "damaged";
        transforms.reserve(header.transforms);
        for (u32 n = 0; n < header.transforms; ++n) {
            u32 length = 0;
            if (bytes.size() - at < sizeof length) return "truncated";
            std::memcpy(&length, bytes.data() + at, sizeof length);
            at += sizeof length;
            if (!length || length > pack_program_words_most) return "damaged";
            if ((bytes.size() - at) / sizeof(u32) < length) return "truncated";
            std::vector<u32> &words = transforms.emplace_back(length);
            std::memcpy(words.data(), bytes.data() + at, size_t{length} * sizeof(u32));
            at += size_t{length} * sizeof(u32);
            if (u64{words[0]} * 6 + 1 != length) return "damaged";
        }
        if (at != bytes.size()) return "damaged";
        if (pack_check(check_basis, bytes.data() + sizeof header, bytes.size() - sizeof header) != header.check)
            return "damaged";
        return nullptr;
    };
    if (const char *refused = read()) {
        std::fprintf(stderr, "\nNVxx_renderer: shader pack %s is not used (%s); a new one starts", shader_pack_path.c_str(),
                     refused);
        draws.clear();
        transforms.clear();
    }
    // Draws whose pipelines are one on this device are built once; the file keeps each, for the devices
    // where they differ.
    std::lock_guard guard(compiler->lock);
    for (const pack_draw &draw : draws) {
        const auto assembly = static_cast<topology>(draw.assembly);
        const auto blend = static_cast<NVxx::target_blend>(draw.blend);
        const specialized_key key{generic_key(draw.state, assembly, blend, draw.blender != 0), draw.fragment};
        if (compiler->packed.insert(key).second)
            compiler->preload[pipeline_compiler::draws].push_back({key, draw.state, assembly, {}, blend, draw.blender != 0});
    }
    // A program longer than this device's specialized transforms hold runs in the transform shader that
    // reads its words, and has no pipeline of its own here.
    for (const std::vector<u32> &words : transforms)
        if (compiler->packed_transforms.insert(words).second && words.size() > 1 &&
            static_cast<i64>(words[0]) <= transform_words_most)
            compiler->preload[pipeline_compiler::transforms].push_back({{}, {}, {}, words});
    compiler->preload_total = compiler->preload[pipeline_compiler::draws].size() + compiler->preload[pipeline_compiler::transforms].size();
    compiler->pack_entries[pipeline_compiler::draws] = draws.size();
    compiler->pack_entries[pipeline_compiler::transforms] = transforms.size();
    compiler->pack_draws = std::move(draws);
    compiler->pack_transforms = std::move(transforms);
}

// Once the generic pipelines are built. The machine waits for the pack as for those (prebuild_progress): a game's
// known pipelines are built before it runs, not beside its first seconds.
void NVxx_renderer::queue_shader_pack() {
    std::lock_guard guard(compiler->lock);
    if (compiler->preloading || compiler->stopping) return;
    const size_t draws = compiler->preload[pipeline_compiler::draws].size(),
                 transforms = compiler->preload[pipeline_compiler::transforms].size();
    if (!draws && !transforms) return;
    compiler->preloading = true;
    compiler->preload_left = draws + transforms;
    compiler->preload_started = std::chrono::steady_clock::now();
    std::fprintf(stderr, "\nNVxx_renderer: shader pack: %zu draws, %zu transforms queued", draws, transforms);
    for (auto kind : {pipeline_compiler::draws, pipeline_compiler::transforms})
        if (!compiler->preload[kind].empty()) {
            start_compiling(kind);
            compiler->wake[kind].notify_one();
        }
    // On the cores the machine is not using yet (the generic ones are built so).
    const size_t most = static_cast<size_t>(std::max(WorkPool::physical_cores() - 2, 0));
    const size_t count = std::min({draws + transforms, most, size_t{6}});
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, static_cast<size_t>(16) << 20);
    for (size_t n = 0; n < count; ++n) {
        pthread_t thread;
        if (pthread_create(&thread, &attributes, [](void *self) -> void * {
                static_cast<NVxx_renderer *>(self)->help_shader_pack();
                return nullptr;
            }, this) == 0)
            compiler->helpers.push_back(thread);
    }
    pthread_attr_destroy(&attributes);
}

// The caller holds compiler->lock. A job a draw queued, kept for the pack where its pipeline is new to it.
// The program without instructions is built at every start (warm_transforms).
void NVxx_renderer::note_in_pack(const pipeline_compiler::job &job, pipeline_compiler::kind kind) {
    if (kind == pipeline_compiler::transforms && job.program.size() == 1) return;
    ++compiler->asked_count[kind];
    if (kind == pipeline_compiler::draws) {
        if (compiler->pack_entries[kind] >= pack_draws_most || !compiler->packed.insert(job.key).second) return;
        compiler->new_draws.push_back({job.state, static_cast<u8>(job.assembly), static_cast<u8>(job.blend),
                                       static_cast<u8>(job.blender), 0, job.key.fragment});
    } else {
        if (compiler->pack_entries[kind] >= pack_transforms_most || job.program.size() > pack_program_words_most ||
            !compiler->packed_transforms.insert(job.program).second)
            return;
        compiler->new_transforms.push_back(job.program);
    }
    ++compiler->pack_entries[kind];
    ++compiler->new_count[kind];
}

// The caller holds compiler->lock. One of the pack's jobs built, or dropped for a draw's own.
void NVxx_renderer::preload_finished(pipeline_compiler::kind kind, bool built) {
    if (built) ++compiler->preload_built[kind];
    else ++compiler->preload_dropped[kind];
    if (--compiler->preload_left) return;
    const auto &made = compiler->preload_built, &dropped = compiler->preload_dropped;
    std::fprintf(stderr, "\nNVxx_renderer: shader pack: %llu draws, %llu transforms built in %.0f ms (%llu, %llu asked for by draws first)",
                 static_cast<unsigned long long>(made[pipeline_compiler::draws]),
                 static_cast<unsigned long long>(made[pipeline_compiler::transforms]),
                 std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - compiler->preload_started).count(),
                 static_cast<unsigned long long>(dropped[pipeline_compiler::draws]),
                 static_cast<unsigned long long>(dropped[pipeline_compiler::transforms]));
}

// Written whole to a file beside it, which then takes its place.
void NVxx_renderer::save_shader_pack() {
    if (shader_pack_path.empty()) return;
    const std::lock_guard saving(compiler->pack_saving);
    {
        std::lock_guard guard(compiler->lock);
        if (compiler->new_draws.empty() && compiler->new_transforms.empty()) return;
        compiler->pack_draws.insert(compiler->pack_draws.end(), compiler->new_draws.begin(), compiler->new_draws.end());
        compiler->new_draws.clear();
        for (std::vector<u32> &words : compiler->new_transforms) compiler->pack_transforms.push_back(std::move(words));
        compiler->new_transforms.clear();
    }
    const auto &draws = compiler->pack_draws;
    const auto &transforms = compiler->pack_transforms;
    pack_header header{pack_magic, pack_version, sizeof(NVxx::graphics::render_state_t), sizeof(fragment_words),
                       static_cast<u32>(draws.size()), static_cast<u32>(transforms.size()), check_basis};
    header.check = pack_check(header.check, draws.data(), draws.size() * sizeof(draws[0]));
    for (const std::vector<u32> &words : transforms) {
        const auto length = static_cast<u32>(words.size());
        header.check = pack_check(header.check, &length, sizeof length);
        header.check = pack_check(header.check, words.data(), words.size() * sizeof(u32));
    }
    const std::filesystem::path path = utf8_path(shader_pack_path);
    std::filesystem::path partial = path;
    partial += ".part";
    std::error_code ignored;
    std::filesystem::create_directories(path.parent_path(), ignored);
    bool written = false;
    {
        std::ofstream out(partial, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(&header), sizeof header);
        out.write(reinterpret_cast<const char *>(draws.data()), static_cast<std::streamsize>(draws.size() * sizeof(draws[0])));
        for (const std::vector<u32> &words : transforms) {
            const auto length = static_cast<u32>(words.size());
            out.write(reinterpret_cast<const char *>(&length), sizeof length);
            out.write(reinterpret_cast<const char *>(words.data()), static_cast<std::streamsize>(words.size() * sizeof(u32)));
        }
        out.close();
        written = static_cast<bool>(out);
    }
    if (written) std::filesystem::rename(partial, path, ignored);
    if (!written || ignored) {
        std::filesystem::remove(partial, ignored);
        std::fprintf(stderr, "\nNVxx_renderer: shader pack %s could not be written", shader_pack_path.c_str());
    }
}

// At teardown, after the compile threads have stopped.
void NVxx_renderer::close_shader_pack() {
    if (shader_pack_path.empty()) return;
    save_shader_pack();
    if (console_diagnostics)
        std::fprintf(stderr, "\nNVxx_renderer: shader pack: %zu draws, %zu transforms; draws asked for %llu and %llu, "
                             "%llu and %llu of them new to it",
                     compiler->pack_draws.size(), compiler->pack_transforms.size(),
                     static_cast<unsigned long long>(compiler->asked_count[pipeline_compiler::draws]),
                     static_cast<unsigned long long>(compiler->asked_count[pipeline_compiler::transforms]),
                     static_cast<unsigned long long>(compiler->new_count[pipeline_compiler::draws]),
                     static_cast<unsigned long long>(compiler->new_count[pipeline_compiler::transforms]));
    compiler->pack_draws.clear();
    compiler->pack_transforms.clear();
    compiler->packed.clear();
    compiler->packed_transforms.clear();
    for (auto kind : {pipeline_compiler::draws, pipeline_compiler::transforms}) {
        compiler->pack_entries[kind] = 0;
        compiler->asked_count[kind] = compiler->new_count[kind] = 0;
        compiler->preload_built[kind] = compiler->preload_dropped[kind] = 0;
    }
    compiler->preload_left = compiler->preload_total = 0;
    shader_pack_path.clear();
}
#endif
