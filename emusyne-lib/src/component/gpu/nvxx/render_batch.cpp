#include "render_batch.h"
#include "nvxx.h"
#include "texture/texture_format.h"
#include "helpers/work_pool.h"
#include "helpers/ram_write_log.h"
#include <algorithm>
#include <cstring>
#include <cstdio>

namespace NVxx {
void core::note_recorded(const graphics::surface_t &surface, bool writes_colour,
                         const graphics::tex_stage_t *stages, u32 stage_count, bool clear) {
    const auto backing = [&](u32 local) -> u64 {
        return port.backing_address ? port.backing_address(port.context, local) : local;
    };
    const u64 span = writes_colour ? surface_span(surface, surface_width(surface), surface_height(surface)) : 0;
    const u64 base = span ? backing(surface.color_offset) : 0;
    const u32 format = target_format(surface.format);
    const auto mine = [&] {
        return std::find_if(host.recorded_targets.begin(), host.recorded_targets.end(), [&](const auto &target) {
            return target.color == surface.color_offset && target.pitch == surface.pitch && target.format == format;
        });
    };
    if (span && !host.render_commands.empty()) {
        const auto own = mine();
        const bool drawn = own != host.recorded_targets.end();
        const bool whole = clear && (surface.clear_flags & 0xf0) == 0xf0 && !surface.clear_rect_x &&
                           !surface.clear_rect_y && surface.clear_rect_w >= surface_width(surface) &&
                           surface.clear_rect_h >= surface_height(surface);
        if (drawn || !whole)
            for (auto other = host.recorded_targets.begin(); other != host.recorded_targets.end(); ++other)
                if (other != own && (!drawn || other->last > own->last) && other->begin < base + span &&
                    base < other->end) {
                    flush_render_commands();
                    break;
                }
    }
    bool grew = false;
    if (host.render_commands.empty()) {
        grew = host.recorded_writes.begin < host.recorded_writes.end || host.recorded_reads.begin < host.recorded_reads.end;
        host.recorded_writes.clear();
        host.recorded_reads.clear();
        host.recorded_targets.clear();
    }
    if (span) {
        if (auto own = mine(); own != host.recorded_targets.end()) {
            own->end = std::max(own->end, base + span);
            own->last = host.render_commands.size();
        } else
            host.recorded_targets.push_back({surface.color_offset, surface.pitch, format, base, base + span,
                                             host.render_commands.size()});
        if (host.recorded_writes.add(base, base + span, memory_size)) {
            grew = true;
            ++host.pending_generation;
        }
    }
    for (u32 n = 0; n < stage_count; ++n) {
        const auto &stage = stages[n];
        if (!(stage.control0 & (1u << 30))) continue;
        const texture_layout layout = layout_of(stage);
        if (!layout.width || !layout.height) continue;
        const u64 base = backing(stage.offset);
        grew |= host.recorded_reads.add(base, base + static_cast<u64>(layout.face_bytes) * layout.faces, memory_size);
        if (layout.color == 0x0b) {
            const u64 palette = backing(stage.palette & ~0x3fu);
            grew |= host.recorded_reads.add(palette, palette + (256u >> ((stage.palette >> 2) & 3)) * 4, memory_size);
        }
    }
    if (grew) publish_pending();
}

namespace {
bool same_but_vertices(const graphics::draw_capture_t &a, const graphics::draw_capture_t &b) {
    const auto same = [&](const auto &first, const auto &last) {
        const u8 *from = reinterpret_cast<const u8 *>(&first), *to = reinterpret_cast<const u8 *>(&last + 1);
        return std::memcmp(from, reinterpret_cast<const u8 *>(&b) + (from - reinterpret_cast<const u8 *>(&a)),
                           static_cast<size_t>(to - from)) == 0;
    };
    const auto one_face = [](u32 face) { return face == 0x0404 || face == 0x0405; };
    return a.prim == b.prim && a.program == b.program && a.constants == b.constants &&
           a.fixed_function == b.fixed_function && a.prog_start == b.prog_start &&
           a.execution_mode == b.execution_mode && a.count_zpass == b.count_zpass && a.vfmt == b.vfmt &&
           same(a.stages, a.rs.cull_enable) && same(a.rs.front_face, a.eye_vector) &&
           (a.rs.cull_face == b.rs.cull_face || (a.rs.cull_enable && one_face(a.rs.cull_face) && one_face(b.rs.cull_face))) &&
           same(a.blend_color, a.raster) && a.stride == b.stride &&
           a.slot == b.slot && same(a.constant, a.constant) && a.raw_format == b.raw_format;
}

bool samples_own_target(const graphics::draw_capture_t &draw) {
    const auto &surface = draw.surface_state;
    const u32 height = surface_height(surface);
    const u64 colour = surface_span(surface, surface_width(surface), height);
    const u32 log = ((surface.format >> 16) & 0xff) + (surface.format >> 24);
    const u64 zeta = surface.type == 2 ? (log <= 24 ? static_cast<u64>(4) << log : ~0ull >> 8) : static_cast<u64>(surface.zeta_pitch) * height;
    for (const auto &stage : draw.stages) {
        if (!(stage.control0 & (1u << 30))) continue;
        const texture_layout layout = layout_of(stage);
        const u64 begin = stage.offset, end = begin + static_cast<u64>(layout.face_bytes) * layout.faces;
        if (!layout.width || (begin < static_cast<u64>(surface.color_offset) + colour && surface.color_offset < end) ||
            (begin < static_cast<u64>(surface.zeta_offset) + zeta && surface.zeta_offset < end))
            return true;
    }
    return false;
}

constexpr u32 merged_vertices = 1u << 16;
}

namespace {
constexpr size_t joined_bytes = static_cast<size_t>(64) << 10, joined_indices = static_cast<size_t>(16) << 10;
template<class T> void reserve_for(std::vector<T> &v, size_t need, size_t enough) {
    if (v.capacity() < need) v.reserve(std::max(need, std::max(enough, v.capacity() * 2)));
}

template<class Append>
void join_vertices(core::host_interface &host, graphics::draw_capture_t &last, size_t bytes, const Append &append,
                   const std::array<u32, 16> &raw_at, const u32 *elements, u32 low, u32 high, u32 first, u32 count,
                   u32 cull_face) {
    const bool indexed = elements != nullptr;
    const bool same_layout = raw_at == last.raw_at;
    u32 stride = 0;
    bool one_run = last.raw_parts.empty() && same_layout;
    for (u32 a = 0; a < 16 && one_run; ++a) {
        const u32 format = last.raw_format[a];
        if (!((format >> 4) & 0xf)) continue;
        const u32 step = (format >> 8) & 0xffffff;
        if (!step || (stride && step != stride) || last.raw_at[a] >= step) one_run = false;
        stride = step;
    }
    const u64 last_records = indexed ? static_cast<u64>(last.raw_high) - last.raw_low + 1 : last.count;
    const u64 records = indexed ? static_cast<u64>(high) - low + 1 : count;
    if (one_run && stride && last.raw.size() <= last_records * stride && bytes <= records * stride &&
        last_records + records <= merged_vertices) {
        reserve_for(last.raw, static_cast<size_t>(last_records) * stride + bytes, joined_bytes);
        last.raw.resize(static_cast<size_t>(last_records) * stride);
        append(last.raw);
        if (indexed) {
            const u32 moved = last.raw_low + static_cast<u32>(last_records) - low;
            reserve_for(last.raw_indices, last.raw_indices.size() + count, joined_indices);
            for (u32 i = 0; i < count; ++i) last.raw_indices.push_back(elements[i] + moved);
            last.raw_high = last.raw_low + static_cast<u32>(last_records + records) - 1;
        } else {
            last.raw_high = last.raw_low + last.count + count - 1;
        }
    } else {
        if (last.raw_parts.empty())
            last.raw_parts.push_back({0, 0, last.raw_low, last.raw_high, last.raw_first,
                                      indexed ? static_cast<u32>(last.raw_indices.size()) : last.raw_high - last.raw_low + 1, 0});
        const u32 at = static_cast<u32>(last.raw.size()), index_at = static_cast<u32>(last.raw_indices.size());
        reserve_for(last.raw, last.raw.size() + bytes, joined_bytes);
        append(last.raw);
        if (indexed) {
            reserve_for(last.raw_indices, last.raw_indices.size() + count, joined_indices);
            last.raw_indices.insert(last.raw_indices.end(), elements, elements + count);
        }
        if (!same_layout && (last.raw_layouts.empty() || last.raw_layouts.back() != raw_at)) last.raw_layouts.push_back(raw_at);
        last.raw_parts.push_back({at, index_at, low, high, first, count, same_layout ? 0u : static_cast<u32>(last.raw_layouts.size())});
    }
    if (last.parts.empty()) {
        if (!host.part_spares.empty()) {
            last.parts.swap(host.part_spares.back());
            host.part_spares.pop_back();
            last.parts.clear();
        }
        last.parts.push_back({last.count, last.rs.cull_face});
    }
    last.parts.push_back({count, cull_face});
    ++host.merged_draws;
    last.count += count;
}
}

bool core::merge_draw(graphics::draw_capture_t &s) {
    if (!s.raw_pending || !s.count || host.render_commands.empty() || host.flipped_at == host.render_commands.size())
        return false;
    auto *last = std::get_if<graphics::draw_capture_t>(&host.render_commands.back());
    const bool indexed = !s.raw_indices.empty();
    if (!last || !last->raw_pending || last->raw_indices.empty() == indexed ||
        static_cast<u64>(last->count) + s.count > merged_vertices || !same_but_vertices(*last, s) || samples_own_target(s))
        return false;
    join_vertices(host, *last, s.raw.size(), [&](std::vector<u8> &to) { to.insert(to.end(), s.raw.begin(), s.raw.end()); },
                  s.raw_at, indexed ? s.raw_indices.data() : nullptr, s.raw_low, s.raw_high, s.raw_first, s.count, s.rs.cull_face);
    if (s.raw.capacity() && host.raw_spares.size() < command_spares::raw_kept) host.raw_spares.push_back(std::move(s.raw));
    if (s.raw_indices.capacity() && host.raw_index_spares.size() < command_spares::raw_kept)
        host.raw_index_spares.push_back(std::move(s.raw_indices));
    return true;
}

bool core::join_same_state(const vertex_source &source, u32 count, u32 first, const u32 *elements) {
    if (!count || host.same_state_serial != draw_state_serial || host.render_commands.size() != host.same_state_at ||
        host.flipped_at == host.render_commands.size())
        return false;
    auto *last = std::get_if<graphics::draw_capture_t>(&host.render_commands.back());
    if (!last || !last->raw_pending || last->prim != pgraph.primitive_mode || last->raw_indices.empty() != !elements ||
        static_cast<u64>(last->count) + count > merged_vertices)
        return false;
    if (!host.same_state_samples_own) host.same_state_samples_own = samples_own_target(*last) ? 2 : 1;
    if (host.same_state_samples_own == 2) return false;
    // Instance memory is RAM, which the CPU may write other than through the PRAMIN window.
    std::array<u32, 12> objects;
    if (!draw_object_words(objects) || objects != host.same_state_objects) return false;
    join_vertices(host, *last, source.bytes, [&](std::vector<u8> &to) { source.append(to); }, source.raw_at, elements,
                  source.low, source.high, first, count, pgraph.render_state.cull_face);
    ++host.draws;
    ++host.same_state_joins;
    return true;
}

texture_key texture_key_of(const graphics::tex_stage_t &stage) {
    const u32 color = (stage.format >> 8) & 0xff;
    return {stage.offset, stage.format, stage.control1, stage.image_rect, color == 0x0b ? stage.palette : 0};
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
}

static bool same_inputs(const graphics::draw_capture_t &a, const graphics::draw_capture_t &b) {
    return a.raw_format == b.raw_format && a.raw_at == b.raw_at && a.raw_low == b.raw_low && a.raw_high == b.raw_high &&
           a.raw_first == b.raw_first && a.count == b.count && a.stride == b.stride && a.slot == b.slot &&
           a.raw.size() == b.raw.size() && a.raw_indices.size() == b.raw_indices.size() &&
           a.raw_parts.size() == b.raw_parts.size() && a.raw_layouts == b.raw_layouts &&
           !std::memcmp(a.raw_parts.data(), b.raw_parts.data(), a.raw_parts.size() * sizeof(a.raw_parts[0])) &&
           !std::memcmp(a.raw.data(), b.raw.data(), a.raw.size()) &&
           !std::memcmp(a.raw_indices.data(), b.raw_indices.data(), a.raw_indices.size() * sizeof(u32));
}

void render_batch::decode_draws(std::vector<std::array<f32, 4>> *into, raw_layout *raw_out, bool cpu_too) {
    std::vector<std::vector<u8>> raw;
    std::vector<std::vector<u32>> raw_indices;
    static thread_local std::unordered_map<u64, graphics::draw_capture_t *> decoded;
    decoded.clear();
    for (auto &command : commands) {
        auto *draw = std::get_if<graphics::draw_capture_t>(&command);
        if (!draw || !draw->raw_pending) continue;
        u64 key = hash_memory(draw->raw.data(), draw->raw.size(), 0, draw->raw.size(), 0x9E3779B97F4A7C15ull);
        if (!draw->raw_indices.empty())
            key ^= hash_memory(reinterpret_cast<const u8 *>(draw->raw_indices.data()), draw->raw_indices.size() * 4, 0,
                               draw->raw_indices.size() * 4, 0x51ED270B27ull) * 31;
        key ^= static_cast<u64>(draw->count) << 32 ^ draw->raw_low ^ static_cast<u64>(draw->raw.size()) << 48;
        if (auto [it, fresh] = decoded.try_emplace(key, draw); !fresh && same_inputs(*it->second, *draw)) {
            draw->input_provider = it->second;
            draw->records = it->second->records;
            draw->elements = it->second->elements;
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
    give_back_raw(raw, raw_indices, !raw_out);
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
    keep_storage(spares->raw, raw);
    keep_storage(spares->raw_indices, raw_indices);
}

render_batch render_source::take(core &gpu, bool display) {
    render_batch batch;
    batch.spares = spares;
    batch.commands = std::move(gpu.host.render_commands);
    gpu.host.render_commands.clear();
    {
        std::lock_guard hold(spares->lock);
        auto &lists = spares->lists;
        if (!lists.empty()) {
            auto largest = std::max_element(lists.begin(), lists.end(),
                                            [](const auto &a, const auto &b) { return a.capacity() < b.capacity(); });
            gpu.host.render_commands.swap(*largest);
            lists.erase(largest);
        }
        keep_storage(gpu.host.raw_spares, spares->raw);
        keep_storage(gpu.host.raw_index_spares, spares->raw_indices);
        keep_storage(gpu.host.part_spares, spares->parts);
    }
    gpu.host.flipped_at = ~0u;
    gpu.host.merged_draws = 0;
    gpu.host.same_state_serial = 0;
    draws = gpu.host.draws, same_state_joins = gpu.host.same_state_joins, compared_joins = gpu.host.compared_joins;
    gpu.host.recorded_writes.clear();
    gpu.host.recorded_reads.clear();
    ++generation;
    seen.clear();
    for (const auto &command : batch.commands)
        if (const auto *draw = std::get_if<graphics::draw_capture_t>(&command); draw && !draw->alike_last)
            for (const auto &stage : draw->stages) note_texture(gpu, stage);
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
    const texture_layout layout = layout_of(stage);
    if (!layout.width || !layout.height || layout.width > 4096 || layout.height > 4096 || depth_texture_bits(layout.color)) return;
    const u64 physical = gpu.port.backing_address(gpu.port.context, stage.offset);
    const u64 bytes = layout.face_bytes * layout.faces;
    const bool indexed = layout.color == 0x0b;
    const u32 palette_bytes = indexed ? (256u >> ((stage.palette >> 2) & 3)) * 4 : 0;
    const u64 palette = indexed ? gpu.port.backing_address(gpu.port.context, stage.palette & ~0x3fu) : 0;
    if (physical + bytes > gpu.memory_size || (indexed && palette + palette_bytes > gpu.memory_size)) return;
    reads.push_back({key, physical, bytes, palette, palette_bytes});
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
                u64 content = hash_memory(memory, gpu.memory_size, read.physical, read.bytes, 0);
                if (read.palette_bytes) content = hash_memory(memory, gpu.memory_size, read.palette, read.palette_bytes, content);
                if (content != found->second.content) {
                    std::fprintf(stderr, "[nvxx] write log missed a write: texture %08llx + %llu\n",
                                 static_cast<unsigned long long>(read.physical), static_cast<unsigned long long>(read.bytes));
                    return false;
                }
            }
            found->second.used = generation;
            ++log_unhashed;
            return true;
        });
        for (const texture_read &read : reads) {
            log.watch(memory + read.physical, read.bytes);
            if (read.palette_bytes) log.watch(memory + read.palette, read.palette_bytes);
        }
        if (!reads.empty()) stamp = log.stamp();
    }
    const auto hash = [&](size_t n) {
        texture_read &read = reads[n];
        read.content = hash_memory(memory, gpu.memory_size, read.physical, read.bytes, 0);
        if (read.palette_bytes)
            read.content = hash_memory(memory, gpu.memory_size, read.palette, read.palette_bytes, read.content);
    };
    u64 total = 0;
    for (const texture_read &read : reads) total += read.bytes;
    if (reads.size() > 1 && total >= parallel_read_bytes && g_work_pool.active())
        g_work_pool.parallel_for(static_cast<i32>(reads.size()), [&](i32 n) { hash(static_cast<size_t>(n)); });
    else
        for (size_t n = 0; n < reads.size(); ++n) hash(n);
    for (const texture_read &read : reads) {
        auto [record, added] = textures.try_emplace(read.key);
        record->second.used = generation;
        record->second.stamp = stamp;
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
    auto &d = batch.display;
    d.start = gpu.pcrtc.start & 0x07ffffff;
    d.geometry = gpu.scanout();
    d.surface = gpu.pgraph.surface;
    const scanout_geometry &s = d.geometry;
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
    d.memory_changed = true;
    d.memory.assign(memory + base, memory + base + length);
}
}
