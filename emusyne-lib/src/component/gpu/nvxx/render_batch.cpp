#include "render_batch.h"
#include "nvxx.h"
#include "texture/format.h"
#include "helpers/work_pool.h"
#include "helpers/ram_write_log.h"
#include <algorithm>
#include <cstring>
#include <cstdio>
#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"

namespace NVxx {
texture_key texture_key_of(const graphics::tex_stage_t &stage) {
    const u32 color = (stage.format >> 8) & 0xff;
    return {stage.offset, stage.format, stage.control1, stage.image_rect, color == 0x0b ? stage.palette : 0};
}

texture_content texture_content_of(const std::vector<u8> &bytes) {
    const XXH128_hash_t hash = XXH3_128bits_withSeed(bytes.data(), bytes.size(), bytes.size());
    return {hash.low64, hash.high64};
}

namespace {
template<class T> void keep_storage(std::vector<std::vector<T>> &to, std::vector<std::vector<T>> &from) {
    if (to.empty()) to.swap(from);
    for (size_t i = 0; i < from.size() && to.size() < command_spares::raw_kept; ++i) to.push_back(std::move(from[i]));
    from.clear();
}
}

render_batch::~render_batch() {
    if (!spares || !commands.capacity()) return;
    std::vector<std::vector<graphics::draw_capture_t::draw_part>> parts;
    for (auto &command : commands)
        if (auto *draw = std::get_if<graphics::draw_capture_t>(&command); draw && draw->parts.capacity())
            parts.emplace_back().swap(draw->parts);
    commands.clear();
    std::lock_guard hold(spares->lock);
    if (spares->lists.size() < command_spares::kept) spares->lists.push_back(std::move(commands));
    keep_storage(spares->parts, parts);
#if defined(NVXX_KEPT_VERTICES)
    if (raw_table.runs.capacity() && spares->raw_tables.size() < command_spares::kept) {
        raw_table.clear();
        spares->raw_tables.push_back(std::move(raw_table));
    }
#endif
}

#if defined(NVXX_KEPT_VERTICES)
static const graphics::raw_span *kept_raw(const render_batch &batch, const graphics::draw_capture_t &draw) {
    if (draw.raw_span == ~0u || !draw.raw_parts.empty()) return nullptr;
    const graphics::raw_span &span = batch.raw_table.spans[draw.raw_span];
    for (u32 r = span.first; r < span.first + span.count; ++r)
        if (!batch.raw_table.runs[r].block) return nullptr;
    return &span;
}
#endif

template<bool kept>
static bool same_raw(const render_batch &batch, const graphics::draw_capture_t &a, const graphics::draw_capture_t &b) {
#if defined(NVXX_KEPT_VERTICES)
    if constexpr (kept)
        if (const graphics::raw_span *const x = kept_raw(batch, a))
            if (const graphics::raw_span *const y = kept_raw(batch, b); y && x->count == y->count) {
                const auto *const runs = batch.raw_table.runs.data();
                bool same = true;
                for (u32 r = 0; r < x->count; ++r)
                    same &= runs[x->first + r].block == runs[y->first + r].block && runs[x->first + r].bytes == runs[y->first + r].bytes;
                if (same) return true;
            }
#endif
    (void)batch;
    return !std::memcmp(a.raw.data(), b.raw.data(), a.raw.size());
}

template<bool kept>
static bool same_inputs(const render_batch &batch, const graphics::draw_capture_t &a, const graphics::draw_capture_t &b) {
    return a.raw_format == b.raw_format && a.raw_at == b.raw_at && a.raw_low == b.raw_low && a.raw_high == b.raw_high &&
           a.raw_first == b.raw_first && a.count == b.count && a.stride == b.stride && a.slot == b.slot &&
           a.raw.size() == b.raw.size() && a.raw_indices.size() == b.raw_indices.size() &&
           a.raw_parts.size() == b.raw_parts.size() && a.raw_layouts == b.raw_layouts &&
           !std::memcmp(a.raw_parts.data(), b.raw_parts.data(), a.raw_parts.size() * sizeof(a.raw_parts[0])) &&
           same_raw<kept>(batch, a, b) &&
           !std::memcmp(a.raw_indices.data(), b.raw_indices.data(), a.raw_indices.size() * sizeof(u32));
}

template<bool kept>
static void decode_draws_of(render_batch &batch, std::vector<std::array<f32, 4>> *into, raw_layout *raw_out, bool cpu_too) {
    std::vector<std::vector<u8>> raw;
    std::vector<std::vector<u32>> raw_indices;
    struct decoded_draws {
        std::array<graphics::draw_capture_t *, 8> draws{};
        u32 next{};
    };
    static thread_local std::unordered_map<u64, decoded_draws> decoded;
    decoded.clear();
    for (auto &command : batch.commands) {
        auto *draw = std::get_if<graphics::draw_capture_t>(&command);
        if (!draw || !draw->raw_pending) continue;
        u64 key = (static_cast<u64>(draw->count) << 32 ^ draw->raw_low ^ static_cast<u64>(draw->raw.size()) << 40 ^
                   static_cast<u64>(draw->raw_indices.size()) << 16 ^ draw->raw_first) * 0x9E3779B97F4A7C15ull ^
                  (static_cast<u64>(draw->raw_high) << 32 | draw->raw_format[0]);
        const auto sample = [&](const u8 *bytes, size_t size, size_t at) {
            u64 words[2]{};
            std::memcpy(words, bytes + at, std::min<size_t>(sizeof words, size - at));
            key = ((key ^ words[0]) * 0x100000001b3ull ^ words[1]) * 0x9E3779B97F4A7C15ull;
        };
#if defined(NVXX_KEPT_VERTICES)
        if (const graphics::raw_span *const span = kept ? kept_raw(batch, *draw) : nullptr)
            for (u32 r = span->first; r < span->first + span->count; ++r)
                key = ((key ^ batch.raw_table.runs[r].block) * 0x100000001b3ull ^ batch.raw_table.runs[r].bytes) *
                      0x9E3779B97F4A7C15ull;
        else
#endif
        if (const size_t size = draw->raw.size()) {
            sample(draw->raw.data(), size, 0);
            sample(draw->raw.data(), size, size / 2 & ~size_t{15});
            sample(draw->raw.data(), size, size > 16 ? size - 16 : 0);
        }
        if (!draw->raw_indices.empty())
            key = (key ^ (static_cast<u64>(draw->raw_indices.front()) << 32 | draw->raw_indices.back())) * 0x9E3779B97F4A7C15ull;
        decoded_draws &earlier = decoded[key];
        const graphics::draw_capture_t *same = nullptr;
        for (const graphics::draw_capture_t *candidate : earlier.draws)
            if (candidate && same_inputs<kept>(batch, *candidate, *draw)) {
                same = candidate;
                break;
            }
        if (!same) earlier.draws[earlier.next++ % earlier.draws.size()] = draw;
        if (same) {
            draw->input_provider = same;
            draw->records = same->records;
            draw->elements = same->elements;
            draw->vertices.clear();
            draw->raw_pending = false;
            if (draw->raw.capacity()) raw.emplace_back().swap(draw->raw);
            if (draw->raw_indices.capacity()) raw_indices.emplace_back().swap(draw->raw_indices);
            continue;
        }
        if (!raw_out) {
            decode_vertices(*draw, into);
            continue;
        }
        lay_out_records(*draw, *raw_out);
        if (cpu_too) decode_vertices(*draw);
        draw->raw_pending = false;
    }
    batch.give_back_raw(raw, raw_indices, !raw_out);
}

void render_batch::decode_draws(std::vector<std::array<f32, 4>> *into, raw_layout *raw_out, bool cpu_too) {
#if defined(NVXX_KEPT_VERTICES)
    if (!raw_table.runs.empty()) return decode_draws_of<true>(*this, into, raw_out, cpu_too);
#endif
    decode_draws_of<false>(*this, into, raw_out, cpu_too);
}

void render_batch::give_back_raw() {
    std::vector<std::vector<u8>> raw;
    std::vector<std::vector<u32>> raw_indices;
    give_back_raw(raw, raw_indices, true);
}

void render_batch::give_back_raw(std::vector<std::vector<u8>> &raw, std::vector<std::vector<u32>> &raw_indices, bool draws) {
    if (draws) for (auto &command : commands)
        if (auto *draw = std::get_if<graphics::draw_capture_t>(&command)) {
            if (draw->raw.capacity()) raw.emplace_back().swap(draw->raw);
            if (draw->raw_indices.capacity()) raw_indices.emplace_back().swap(draw->raw_indices);
        }
    if (!spares || (raw.empty() && raw_indices.empty())) return;
    std::lock_guard hold(spares->lock);
    for (auto &v : raw) spares->budget.keep(spares->raw, v);
    for (auto &v : raw_indices) spares->budget.keep(spares->raw_indices, v);
}

render_batch render_source::take(core &gpu, bool display) {
    render_batch batch;
    batch.spares = spares;
    if (gpu.host.spares_budget.get() != &spares->budget) {
        // Another renderer's, or the first: the buffers kept so far are in no count of this one's.
        gpu.host.raw_spares.clear();
        gpu.host.raw_index_spares.clear();
        gpu.host.spares_budget = std::shared_ptr<spare_budget>(spares, &spares->budget);
    }
    batch.commands = std::move(gpu.host.render_commands);
    gpu.host.render_commands.clear();
    gpu.host.composed_reads.clear();
#if defined(NVXX_KEPT_VERTICES)
    batch.raw_table = std::move(gpu.host.raw_table);
    gpu.host.raw_table.clear();
#endif
    {
        std::lock_guard hold(spares->lock);
        auto &lists = spares->lists;
        if (!lists.empty()) {
            auto largest = std::max_element(lists.begin(), lists.end(),
                                            [](const auto &a, const auto &b) { return a.capacity() < b.capacity(); });
            gpu.host.render_commands.swap(*largest);
            lists.erase(largest);
        }
#if defined(NVXX_KEPT_VERTICES)
        if (!spares->raw_tables.empty()) {
            gpu.host.raw_table = std::move(spares->raw_tables.back());
            spares->raw_tables.pop_back();
        }
#endif
        spares->budget.move(gpu.host.raw_spares, spares->raw);
        spares->budget.move(gpu.host.raw_index_spares, spares->raw_indices);
        keep_storage(gpu.host.part_spares, spares->parts);
    }
    gpu.host.flipped_at = ~0u;
    gpu.host.merged_draws = 0;
    gpu.host.same_state_serial = 0;
    draws = gpu.host.draws;
    same_state_joins = gpu.host.same_state_joins;
    compared_joins = gpu.host.compared_joins;
    kept_textures = gpu.host.kept_textures;
    gpu.host.recorded_writes.clear();
    gpu.host.recorded_reads.clear();
    ++generation;
    seen.clear();
    if (!gpu.host.texture_snapshots.empty())
        add_snapshots(gpu, batch);
    else
        for (const auto &command : batch.commands)
            if (const auto *draw = std::get_if<graphics::draw_capture_t>(&command); draw && !draw->alike_last)
                for (const auto &stage : draw->stages) note_texture(gpu, stage);
    gpu.forget_texture_reads();
    read_textures(gpu, batch);
    if (kept_bytes > texture_budget) drop_longest_unused(batch);
    if (display) add_display(gpu, batch);
    return batch;
}

void render_source::drop_longest_unused(render_batch &batch) {
    std::vector<std::pair<u64, const texture_key *>> by_use;
    by_use.reserve(textures.size());
    for (const auto &[key, record] : textures)
        if (record.used != generation) by_use.emplace_back(record.used, &key);
    std::sort(by_use.begin(), by_use.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    for (const auto &[used, key] : by_use) {
        if (kept_bytes <= texture_budget / 4 * 3) break;
        const auto found = textures.find(*key);
        kept_bytes -= found->second.bytes;
        batch.evictions.push_back(*key);
        textures.erase(found);
    }
}

void render_source::note_texture(core &gpu, const graphics::tex_stage_t &stage) {
    if (!(stage.control0 & (1u << 30))) return;
    const texture_key key = texture_key_of(stage);
    if (!seen.insert(key).second) return;
    texture_read read;
    if (locate_texture(gpu, stage, read)) reads.push_back(read);
}

// Where memory holds a texture's bytes and its palette's; false for one the renderer does not take from memory.
bool render_source::locate_texture(core &gpu, const graphics::tex_stage_t &stage, texture_read &read) const {
    const texture_layout layout = layout_of(stage);
    if (!layout.width || !layout.height || layout.width > 4096 || layout.height > 4096 || depth_texture_bits(layout.color)) return false;
    const u64 physical = gpu.port.backing_address(gpu.port.context, stage.offset);
    const u64 bytes = layout.face_bytes * layout.faces;
    const bool indexed = layout.color == 0x0b;
    const u32 palette_bytes = indexed ? (256u >> ((stage.palette >> 2) & 3)) * 4 : 0;
    const u64 palette = indexed ? gpu.port.backing_address(gpu.port.context, stage.palette & ~0x3fu) : 0;
    if (physical + bytes > gpu.memory_size || (indexed && palette + palette_bytes > gpu.memory_size)) return false;
    read = {texture_key_of(stage), physical, bytes, palette, palette_bytes};
    return true;
}

// The textures the CPU wrote over while draws that read them were recorded (core::keep_texture_reads): each snapshot
// switches in at the command its draws start from, the first at the batch's start, and memory as it is now switches in
// after the last for the draws after it. The renderer's copy ends as the last bytes
// sent: memory's, or, when no draw read the texture after its last snapshot, that snapshot's, to be sent again.
void render_source::add_snapshots(core &gpu, render_batch &batch) {
    struct kept {
        u32 until{};
        u64 bytes{};
        bool read_after{};
    };
    std::unordered_map<texture_key, kept, texture_key_hash> kept_keys;
    for (auto &snapshot : gpu.host.texture_snapshots) {
        const auto [at, added] = kept_keys.try_emplace(snapshot.key);
        at->second.bytes = snapshot.bytes.size();
        batch.texture_switches.push_back({added ? 0 : at->second.until, {snapshot.key, std::move(snapshot.bytes)}, snapshot.content});
        at->second.until = snapshot.until;
    }
    for (size_t n = 0; n < batch.commands.size(); ++n)
        if (const auto *draw = std::get_if<graphics::draw_capture_t>(&batch.commands[n])) {
            u8 kept_mask = 0;
            for (u32 s = 0; s < 4; ++s) {
                const auto &stage = draw->stages[s];
                if (!(stage.control0 & (1u << 30))) continue;
                if (const auto found = kept_keys.find(texture_key_of(stage)); found != kept_keys.end()) {
                    if (n >= found->second.until) found->second.read_after = true;
                    else kept_mask |= static_cast<u8>(1u << s);
                } else if (!draw->alike_last)
                    note_texture(gpu, stage);
            }
            if (kept_mask) batch.kept_stages.emplace_back(static_cast<u32>(n), kept_mask);
        }
    const u8 *const memory = gpu.port.memory(gpu.port.context);
    for (const auto &[key, state] : kept_keys) {
        auto [record, added] = textures.try_emplace(key);
        record->second.used = generation;
        record->second.stamp = 0;
        if (added) {
            record->second.bytes = state.bytes;
            kept_bytes += state.bytes;
        }
        graphics::tex_stage_t stage{};
        stage.offset = key.offset;
        stage.format = key.format;
        stage.control1 = key.control1;
        stage.image_rect = key.image_rect;
        stage.palette = key.palette;
        texture_read read;
        if (!state.read_after || !locate_texture(gpu, stage, read)) {
            record->second.resend = true;
            continue;
        }
        record->second.content = texture_parts(memory, gpu.memory_size, read);
        record->second.parts = std::move(read.parts);
        record->second.resend = false;
        render_batch::texture_image image{key, {}};
        image.bytes.resize(read.bytes + read.palette_bytes);
        std::memcpy(image.bytes.data(), memory + read.physical, read.bytes);
        if (read.palette_bytes) std::memcpy(image.bytes.data() + read.bytes, memory + read.palette, read.palette_bytes);
        const texture_content bytes_content = texture_content_of(image.bytes);
        batch.texture_switches.push_back({state.until, std::move(image), bytes_content});
    }
    std::stable_sort(batch.texture_switches.begin(), batch.texture_switches.end(),
                     [](const auto &a, const auto &b) { return a.command < b.command; });
}

// A texture's content: the hashes of the 4 KB pages of RAM its bytes lie in and of its palette (read.parts), folded together.
// A part the RAM write log vouches for (read.vouched) keeps the hash it has.
u64 render_source::texture_parts(const u8 *memory, u64 memory_size, texture_read &read) {
    const u64 first = read.physical >> 12, pages = read.bytes ? ((read.physical + read.bytes - 1) >> 12) - first + 1 : 0;
    const size_t count = static_cast<size_t>(pages) + (read.palette_bytes ? 1 : 0);
    if (read.parts.size() != count || read.vouched.size() != count) {
        read.parts.assign(count, 0);
        read.vouched.assign(count, 0);
    }
    const auto part = [&](size_t n, u64 from, u64 bytes) {
        if (read.vouched[n] && !coherence::source_check::verify) return;
        const u64 hash = hash_memory(memory, memory_size, from, bytes, 0);
        if (read.vouched[n] && hash != read.parts[n]) {
            ++coherence::source_check::count.missed;
            std::fprintf(stderr, "[nvxx] write log missed a write: texture %08llx + %llu, part %08llx + %llu\n",
                         static_cast<unsigned long long>(read.physical), static_cast<unsigned long long>(read.bytes),
                         static_cast<unsigned long long>(from), static_cast<unsigned long long>(bytes));
        }
        read.parts[n] = hash;
    };
    for (u64 n = 0; n < pages; ++n) {
        const u64 from = std::max(read.physical, (first + n) << 12);
        part(static_cast<size_t>(n), from, std::min(read.physical + read.bytes, (first + n + 1) << 12) - from);
    }
    if (read.palette_bytes) part(static_cast<size_t>(pages), read.palette, read.palette_bytes);
    u64 content = 0xcbf29ce484222325ull;
    for (const u64 hash : read.parts) {
        content = (content ^ hash) * 0x100000001b3ull;
        content ^= content >> 29;
    }
    return content;
}

void render_source::read_textures(core &gpu, render_batch &batch) {
    const u8 *const memory = gpu.port.memory(gpu.port.context);
    auto &log = jsm::g_ram_write_log;
    u64 stamp = 0;
    if (log.in_session()) {
        std::erase_if(reads, [&](const texture_read &read) {
            const auto found = textures.find(read.key);
            if (found == textures.end() || found->second.resend || !found->second.stamp ||
                !log.unwritten(memory + read.physical, read.bytes, found->second.stamp) ||
                (read.palette_bytes && !log.unwritten(memory + read.palette, read.palette_bytes, found->second.stamp)))
                return false;
            if (coherence::source_check::verify) {
                texture_read whole = read;
                if (texture_parts(memory, gpu.memory_size, whole) != found->second.content) {
                    std::fprintf(stderr, "[nvxx] write log missed a write: texture %08llx + %llu\n",
                                 static_cast<unsigned long long>(read.physical), static_cast<unsigned long long>(read.bytes));
                    return false;
                }
            }
            found->second.used = generation;
            ++log_unhashed;
            texture_bytes_spared += read.bytes + read.palette_bytes;
            return true;
        });
        // The pages of the others that the log does vouch for keep their hashes. (NASCAR Heat 2002 stores a few bytes just
        // before each texture as it binds it: its first page was written, the rest of it was not, and all of it was hashed
        // at every hand-over, 39 MB a frame.)
        for (texture_read &read : reads) {
            const auto found = textures.find(read.key);
            const u64 first = read.physical >> 12, pages = ((read.physical + read.bytes - 1) >> 12) - first + 1;
            if (read.bytes && found != textures.end() && !found->second.resend && found->second.stamp &&
                found->second.parts.size() == pages + (read.palette_bytes ? 1 : 0)) {
                read.parts = found->second.parts;
                read.vouched.assign(read.parts.size(), 0);
                for (u64 n = 0; n < pages; ++n) {
                    const u64 from = std::max(read.physical, (first + n) << 12);
                    read.vouched[n] = log.unwritten(memory + from, std::min(read.physical + read.bytes, (first + n + 1) << 12) - from,
                                                    found->second.stamp);
                }
                if (read.palette_bytes)
                    read.vouched[pages] = log.unwritten(memory + read.palette, read.palette_bytes, found->second.stamp);
            }
            log.watch(memory + read.physical, read.bytes);
            if (read.palette_bytes) log.watch(memory + read.palette, read.palette_bytes);
        }
        if (!reads.empty()) stamp = log.stamp();
    }
    const auto hash = [&](size_t n) { reads[n].content = texture_parts(memory, gpu.memory_size, reads[n]); };
    u64 total = 0;
    for (const texture_read &read : reads) total += read.bytes;
    if (reads.size() > 1 && total >= parallel_read_bytes && g_work_pool.active() && !coherence::source_check::verify)
        g_work_pool.parallel_for(static_cast<i32>(reads.size()), [&](i32 n) { hash(static_cast<size_t>(n)); });
    else for (size_t n = 0; n < reads.size(); ++n) hash(n);
    for (texture_read &read : reads) {
        const u64 first = read.physical >> 12;
        for (size_t n = 0; n < read.vouched.size(); ++n) {
            const u64 from = std::max(read.physical, (first + n) << 12);
            const u64 bytes = read.palette_bytes && n + 1 == read.vouched.size()
                                  ? read.palette_bytes : std::min(read.physical + read.bytes, (first + n + 1) << 12) - from;
            (read.vouched[n] ? texture_bytes_spared : texture_bytes_hashed) += bytes;
        }
        auto [record, added] = textures.try_emplace(read.key);
        record->second.used = generation;
        record->second.stamp = stamp;
        record->second.parts = std::move(read.parts);
        if (added) {
            record->second.bytes = read.bytes + read.palette_bytes;
            kept_bytes += record->second.bytes;
        }
        if (!added && !record->second.resend && record->second.content == read.content) continue;
        record->second.content = read.content;
        record->second.resend = false;
        render_batch::texture_image image{read.key, {}};
        image.bytes.resize(read.bytes + read.palette_bytes);
        std::memcpy(image.bytes.data(), memory + read.physical, read.bytes);
        if (read.palette_bytes) std::memcpy(image.bytes.data() + read.bytes, memory + read.palette, read.palette_bytes);
        batch.textures.push_back(std::move(image));
    }
    reads.clear();
}

void render_source::add_display(core &gpu, render_batch &batch) {
    auto &display = batch.display;
    display.start = gpu.pcrtc.start & 0x07ffffff;
    display.geometry = gpu.scanout();
    display.surface = gpu.pgraph.surface;
    const scanout_geometry &s = display.geometry;
    const u32 bytes = s.bpp / 8;
    if ((s.bpp != 16 && s.bpp != 32) || !s.width || !s.height || s.pitch < s.width * bytes) return;
    const u64 base = gpu.port.backing_address(gpu.port.context, s.start);
    const u64 length = static_cast<u64>(s.pitch) * (s.height - 1) + static_cast<u64>(s.width) * bytes;
    if (base + length > gpu.memory_size) return;
    const u8 *const memory = gpu.port.memory(gpu.port.context);
    const u64 content = hash_memory(memory, gpu.memory_size, base, length, 0);
    const scanout_geometry &was = display_geometry;
    if (display_sent && content == display_content && was.start == s.start && was.pitch == s.pitch &&
        was.width == s.width && was.height == s.height && was.bpp == s.bpp && was.rgb565 == s.rgb565)
        return;
    display_sent = true;
    display_content = content;
    display_geometry = s;
    display.memory_changed = true;
    display.memory.assign(memory + base, memory + base + length);
}
}
