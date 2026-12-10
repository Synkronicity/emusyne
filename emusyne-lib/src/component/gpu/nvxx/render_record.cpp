#include "render_batch.h"
#include "nvxx.h"
#include "texture/format.h"
#include "primitive_faces.h"
#include <algorithm>
#include <cstring>

namespace NVxx {
void core::note_recorded(const graphics::surface_t &surface, bool writes_colour,
                         const graphics::tex_stage_t *stages, u32 stage_count, bool clear, bool writes_zeta) {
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
    // Zeta memory outside compressed tiles holds the depths and stencils as the CPU and the GPU's own reads see
    // them (Splashdown's water reads its distances as vertices): those reads wait for the draws that write it.
    if (writes_zeta && zeta_stores.load(std::memory_order_relaxed) && (surface.format >> 4 & 3) && !pfb.tiles.compressed_zeta(surface.zeta_offset)) {
        const u64 zeta = backing(surface.zeta_offset);
        if (host.recorded_writes.add(zeta, zeta + static_cast<u64>(surface.zeta_pitch) * surface_height(surface), memory_size)) {
            grew = true;
            ++host.pending_generation;
        }
    }
    const bool keep_at_record = keep_texture_versions.load(std::memory_order_relaxed);
    for (bool again = true; again;) {
        again = false;
        host.last_command_kept.clear();
        for (u32 n = 0; n < stage_count && !again; ++n) {
            const auto &stage = stages[n];
            if (!(stage.control0 & (1u << 30))) continue;
            const texture_layout layout = layout_of(stage);
            if (!layout.width || !layout.height) continue;
            const u64 base = backing(stage.offset);
            const bool indexed = layout.color == 0x0b;
            const u64 palette = indexed ? backing(stage.palette & ~0x3fu) : 0;
            const u64 palette_bytes = indexed ? (256u >> ((stage.palette >> 2) & 3)) * 4 : 0;
            if (keep_at_record) {
                const at_record kept = keep_texture_at_record(stage, layout, base, palette, palette_bytes);
                if (kept == at_record_kept) continue;
                if (kept == at_record_hand_over) {
                    // The draw's stages begin again in a recording of their own.
                    flush_render_commands();
                    grew = again = true;
                    continue;
                }
            }
            grew |= host.recorded_reads.add(base, base + static_cast<u64>(layout.face_bytes) * layout.faces, memory_size);
            if (indexed) grew |= host.recorded_reads.add(palette, palette + palette_bytes, memory_size);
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
    return (a.prim == b.prim || (triangle_family(a.prim) && triangle_family(b.prim))) && a.program == b.program &&
           a.constants == b.constants &&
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
static_assert(merged_vertices < (1u << 24), "a part's count fits draw_part::count");
}

namespace {
constexpr size_t joined_bytes = static_cast<size_t>(64) << 10, joined_indices = static_cast<size_t>(16) << 10;
template<class T> void reserve_for(std::vector<T> &v, size_t need, size_t enough) {
    if (v.capacity() < need) v.reserve(std::max(need, std::max(enough, v.capacity() * 2)));
}

template<class Append>
void join_vertices(core::host_interface &host, graphics::draw_capture_t &last, size_t bytes, const Append &append,
                   const std::array<u32, 16> &raw_at, const u32 *elements, u32 low, u32 high, u32 first, u32 count,
                   u32 cull_face, u32 prim) {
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
        last.parts.push_back({last.count, last.prim, last.rs.cull_face});
    }
    last.parts.push_back({count, prim, cull_face});
    ++host.merged_draws;
    last.count += count;
}
}

#if defined(NVXX_KEPT_VERTICES)
void core::extend_raw_span(graphics::draw_capture_t &last, size_t before, size_t bytes, const graphics::raw_run *runs,
                           u32 nruns, u32 run_bytes) {
    if (last.raw_span == ~0u) return;
    auto &table = host.raw_table;
    graphics::raw_span &span = table.spans[last.raw_span];
    if (!nruns || span.first + span.count != table.runs.size() || span.bytes != before || run_bytes != bytes) {
        last.raw_span = ~0u;
        return;
    }
    if (const size_t pad = last.raw.size() - before - bytes) {
        table.runs.push_back({graphics::raw_run::no_guest, static_cast<u32>(pad), 0});
        ++span.count;
    }
    table.runs.insert(table.runs.end(), runs, runs + nruns);
    span.count += nruns;
    span.bytes = static_cast<u32>(last.raw.size());
}

bool core::merge_draw(graphics::draw_capture_t &s, const graphics::raw_run *runs, u32 nruns, u32 run_bytes) {
#else
bool core::merge_draw(graphics::draw_capture_t &s) {
#endif
    if (!s.raw_pending || !s.count || host.render_commands.empty() || host.flipped_at == host.render_commands.size() ||
        host.snapshot_until == host.render_commands.size() || !kept_at_record_unchanged())
        return false;
    auto *last = std::get_if<graphics::draw_capture_t>(&host.render_commands.back());
    const bool indexed = !s.raw_indices.empty();
    if (!last || !last->raw_pending || last->raw_indices.empty() == indexed ||
        static_cast<u64>(last->count) + s.count > merged_vertices || !same_but_vertices(*last, s) || samples_own_target(s))
        return false;
#if defined(NVXX_KEPT_VERTICES)
    const size_t before = last->raw.size();
#endif
    join_vertices(host, *last, s.raw.size(), [&](std::vector<u8> &to) { to.insert(to.end(), s.raw.begin(), s.raw.end()); },
                  s.raw_at, indexed ? s.raw_indices.data() : nullptr, s.raw_low, s.raw_high, s.raw_first, s.count, s.rs.cull_face,
                  s.prim);
#if defined(NVXX_KEPT_VERTICES)
    extend_raw_span(*last, before, s.raw.size(), runs, nruns, run_bytes);
#endif
    if (s.raw.capacity() && host.raw_spares.size() < command_spares::raw_kept) host.raw_spares.push_back(std::move(s.raw));
    if (s.raw_indices.capacity() && host.raw_index_spares.size() < command_spares::raw_kept)
        host.raw_index_spares.push_back(std::move(s.raw_indices));
    return true;
}

bool core::join_same_state(const vertex_source &source, u32 count, u32 first, const u32 *elements) {
    if (!count || host.same_state_serial != draw_state_serial || host.render_commands.size() != host.same_state_at ||
        host.flipped_at == host.render_commands.size() || !kept_at_record_unchanged())
        return false;
    auto *last = std::get_if<graphics::draw_capture_t>(&host.render_commands.back());
    if (!last || !last->raw_pending ||
        (last->prim != pgraph.primitive_mode && !(triangle_family(last->prim) && triangle_family(pgraph.primitive_mode))) ||
        last->raw_indices.empty() != !elements ||
        static_cast<u64>(last->count) + count > merged_vertices)
        return false;
    if (!host.same_state_samples_own) host.same_state_samples_own = samples_own_target(*last) ? 2 : 1;
    if (host.same_state_samples_own == 2) return false;
    // Instance memory is RAM, which the CPU may write other than through the PRAMIN window.
    std::array<u32, 12> objects;
    if (!draw_object_words(objects) || objects != host.same_state_objects) return false;
#if defined(NVXX_KEPT_VERTICES)
    graphics::raw_run runs[16];
    u32 run_bytes = 0;
    const u32 nruns = host.record_raw_runs && last->raw_span != ~0u ? raw_runs_of(source, runs, run_bytes) : 0;
    const size_t before = last->raw.size();
#endif
    join_vertices(host, *last, source.bytes, [&](std::vector<u8> &to) { source.append(to); }, source.raw_at, elements,
                  source.low, source.high, first, count, pgraph.render_state.cull_face, pgraph.primitive_mode);
#if defined(NVXX_KEPT_VERTICES)
    extend_raw_span(*last, before, source.bytes, runs, nruns, run_bytes);
#endif
    ++host.draws;
    ++host.same_state_joins;
    return true;
}

// The CPU's write fault on pages recorded draws read as textures or palettes and nothing recorded reads otherwise or
// writes (hand_over_for): each texture read there is kept as its bytes are now for the draws recorded since its last
// snapshot, and the pages leave recorded_reads, so the CPU writes them with the batch still recorded. The GPU reads a
// draw's texture as it draws, after the writes before the draw and before the ones after it. False: nothing kept, the
// batch goes to the renderer first.
bool core::keep_texture_reads(u64 begin, u64 end) {
    const u64 from = begin & ~static_cast<u64>(0xfff), to = (end + 0xfff) & ~static_cast<u64>(0xfff);
    // The Render Inspector keeps each batch's textures as the batch takes them.
    if (host.flushes_at_flip() || !port.memory || host.recorded_other_reads.overlaps(from, to)) return false;
    const auto backing = [&](u32 local) -> u64 {
        return port.backing_address ? port.backing_address(port.context, local) : local;
    };
    const auto &commands = host.render_commands;
    for (; host.texture_reads_scanned < commands.size(); ++host.texture_reads_scanned) {
        const auto *draw = std::get_if<graphics::draw_capture_t>(&commands[host.texture_reads_scanned]);
        if (!draw) continue;
        for (const auto &stage : draw->stages) {
            if (!(stage.control0 & (1u << 30))) continue;
            const texture_key key = texture_key_of(stage);
            if (host.recorded_snapshots.count(key)) continue; // kept at each draw (keep_texture_at_record)
            const auto [read, added] = host.texture_reads.try_emplace(key);
            if (!added) continue;
            // The ranges note_recorded adds to recorded_reads.
            const texture_layout layout = layout_of(stage);
            if (!layout.width || !layout.height) {
                host.texture_reads.erase(read);
                continue;
            }
            auto &range = read->second;
            range.base = backing(stage.offset);
            range.end = range.base + static_cast<u64>(layout.face_bytes) * layout.faces;
            if (layout.color == 0x0b) {
                range.palette = backing(stage.palette & ~0x3fu);
                range.palette_end = range.palette + (256u >> ((stage.palette >> 2) & 3)) * 4;
            }
        }
    }
    const auto within = [&](u64 a, u64 b) { return a < b && a < to && from < b; };
    // A texture the renderer takes from memory as note_texture does, and memory that holds its bytes now: no
    // recorded draw writes it, no batch handed over stores to it.
    const auto keepable = [&](const texture_key &key, const host_interface::texture_read &range) {
        graphics::tex_stage_t stage{};
        stage.format = key.format;
        stage.control1 = key.control1;
        stage.image_rect = key.image_rect;
        stage.palette = key.palette;
        const texture_layout layout = layout_of(stage);
        const auto settled = [&](u64 a, u64 b) {
            return a >= b || (b <= memory_size && !host.recorded_writes.overlaps(a, b) &&
                              !stores_waiting(static_cast<u32>(a), static_cast<u32>(b)));
        };
        return layout.width <= 4096 && layout.height <= 4096 && !depth_texture_bits(layout.color) &&
               range.end <= memory_size && settled(range.base, range.end) && settled(range.palette, range.palette_end);
    };
    std::vector<texture_key> &kept = kept_scratch;
    kept.clear();
    u64 bytes = host.snapshot_bytes;
    for (const auto &[key, range] : host.texture_reads) {
        if (!within(range.base, range.end) && !within(range.palette, range.palette_end)) continue;
        bytes += (range.end - range.base) + (range.palette_end - range.palette);
        if (bytes > snapshot_budget || !keepable(key, range)) return false;
        kept.push_back(key);
    }
    const u8 *const memory = port.memory(port.context);
    const u32 until = static_cast<u32>(commands.size());
    for (const texture_key &key : kept) {
        const auto read = host.texture_reads.find(key);
        const auto &range = read->second;
        auto &snapshot = host.texture_snapshots.emplace_back();
        snapshot.key = key;
        snapshot.until = until;
        const size_t texels = static_cast<size_t>(range.end - range.base);
        snapshot.bytes.resize(texels + static_cast<size_t>(range.palette_end - range.palette));
        std::memcpy(snapshot.bytes.data(), memory + range.base, texels);
        if (range.palette < range.palette_end)
            std::memcpy(snapshot.bytes.data() + texels, memory + range.palette, static_cast<size_t>(range.palette_end - range.palette));
        snapshot.content = texture_content_of(snapshot.bytes);
        host.texture_reads.erase(read);
    }
    host.kept_textures += kept.size();
    host.snapshot_bytes = bytes;
    if (!kept.empty()) {
        host.snapshot_until = until;
        host.same_state_serial = 0;
    }
    // Every recorded read on these pages was a texture's, now kept.
    host.recorded_reads.remove(from, to);
    publish_pending();
    return true;
}

// A small texture the recorded draw reads, kept now as its bytes are: the CPU's writes before the draw are in them, its
// writes after it come after the GPU read it. A key is kept this way for the whole recording, from its first draw on:
// its pages never enter recorded_reads, so the CPU writes the next sprite there without a fault, and the next draw that
// reads the same bytes extends its snapshot. A key the recording read from memory first goes on so.
// at_record_kept: kept; at_record_memory: the draw reads memory, as recorded_reads hands it over; at_record_hand_over:
// a kept key that cannot be kept for this draw, so the recording goes to the renderer first.
core::at_record core::keep_texture_at_record(const graphics::tex_stage_t &stage, const texture_layout &layout, u64 base,
                                             u64 palette, u64 palette_bytes) {
    const texture_key key = texture_key_of(stage);
    const auto kept = host.recorded_snapshots.find(key);
    const bool known = kept != host.recorded_snapshots.end();
    if (!known && host.recorded_from_memory.count(key)) return at_record_memory;
    const auto refuse = [&] {
        if (known) return at_record_hand_over;
        host.recorded_from_memory.insert(key);
        return at_record_memory;
    };
    const u64 texels = static_cast<u64>(layout.face_bytes) * layout.faces;
    const auto settled = [&](u64 a, u64 b) {
        return a >= b || (b <= memory_size && !host.recorded_writes.overlaps(a, b) &&
                          !stores_waiting(static_cast<u32>(a), static_cast<u32>(b)));
    };
    if (texels + palette_bytes > record_snapshot_most || host.flushes_at_flip() || !port.memory ||
        layout.width > 4096 || layout.height > 4096 || depth_texture_bits(layout.color) || !settled(base, base + texels) ||
        !settled(palette, palette + palette_bytes))
        return refuse();
    if (!known)
        for (const auto &command : host.render_commands)
            if (const auto *draw = std::get_if<graphics::draw_capture_t>(&command))
                for (const auto &other : draw->stages)
                    if ((other.control0 & (1u << 30)) && texture_key_of(other) == key) return refuse();
    const u8 *const memory = port.memory(port.context);
    auto &bytes = host.record_scratch;
    bytes.resize(static_cast<size_t>(texels + palette_bytes));
    std::memcpy(bytes.data(), memory + base, static_cast<size_t>(texels));
    if (palette_bytes) std::memcpy(bytes.data() + texels, memory + palette, static_cast<size_t>(palette_bytes));
    const texture_content content = texture_content_of(bytes);
    const u32 until = static_cast<u32>(host.render_commands.size()) + 1;
    if (known && host.texture_snapshots[kept->second].content == content) {
        host.texture_snapshots[kept->second].until = until;
        host.last_command_kept.push_back(key);
        return at_record_kept;
    }
    if (host.snapshot_bytes + bytes.size() > snapshot_budget) return refuse();
    auto &snapshot = host.texture_snapshots.emplace_back();
    snapshot.key = key;
    snapshot.until = until;
    snapshot.bytes = bytes;
    snapshot.content = content;
    host.recorded_snapshots[key] = host.texture_snapshots.size() - 1;
    host.snapshot_bytes += bytes.size();
    ++host.kept_textures;
    host.last_command_kept.push_back(key);
    return at_record_kept;
}

// A draw that joins the last recorded command reads its textures as they were kept for it.
bool core::kept_at_record_unchanged() {
    if (host.last_command_kept.empty() || !port.memory) return true;
    const u8 *const memory = port.memory(port.context);
    for (const texture_key &key : host.last_command_kept) {
        const auto kept = host.recorded_snapshots.find(key);
        if (kept == host.recorded_snapshots.end()) return false;
        const auto &snapshot = host.texture_snapshots[kept->second];
        graphics::tex_stage_t stage{};
        stage.offset = key.offset;
        stage.format = key.format;
        stage.control1 = key.control1;
        stage.image_rect = key.image_rect;
        stage.palette = key.palette;
        const texture_layout layout = layout_of(stage);
        const auto backing = [&](u32 local) -> u64 {
            return port.backing_address ? port.backing_address(port.context, local) : local;
        };
        const u64 base = backing(stage.offset), texels = static_cast<u64>(layout.face_bytes) * layout.faces;
        if (texels > snapshot.bytes.size() || std::memcmp(memory + base, snapshot.bytes.data(), static_cast<size_t>(texels)) != 0)
            return false;
        if (snapshot.bytes.size() > texels &&
            std::memcmp(memory + backing(stage.palette & ~0x3fu), snapshot.bytes.data() + texels, snapshot.bytes.size() - texels) != 0)
            return false;
    }
    return true;
}
}
