#include "../nvxx.h"
#include "helpers/report_unmodelled.h"
#include <algorithm>
#include <bit>
#include <cstring>

namespace NVxx {
namespace {
// A normalised 16-bit value as the console decodes it, (2n + 1) / 65535: 0 is 1/65535, 7FFFh 1.0, 8000h -1.0. The
// transform shader's fma (nvxx_s16): in doubles the product and the sum are exact, so one rounding, as there.
// A byte as the console decodes it, n / 255 rounded toward zero (probe: 256 of 256): never above n / 255, so a
// program's index from a negative scale (Azurik's bones, -765 x v2, then ARL's floor) lands on its whole number.
// A multiply by 1/255 rounded down gives exactly that for 0-254; 255 is 1.
inline f32 normalized_8(u32 n) { return n == 255 ? 1.0f : static_cast<f32>(n) * std::bit_cast<f32>(0x3b808080u); }

f32 normalized_16(i32 n) {
    return static_cast<f32>(static_cast<f64>(n) * std::bit_cast<f32>(0x38000080u) + std::bit_cast<f32>(0x37800080u));
}

f32 decode_component(const u8 *element, u32 type, u32 component) {
    switch (type) {
        case 2: { f32 f; std::memcpy(&f, element + component * 4, 4); return f; }
        case 0: { static const u32 bgra_order[4] = {2, 1, 0, 3}; return normalized_8(element[bgra_order[component & 3]]); } // UB_D3D (BGRA)
        case 4: return normalized_8(element[component & 3]); // UB_OGL (RGBA)
        case 1: { i16 s; std::memcpy(&s, element + component * 2, 2); return normalized_16(s); } // S1
        case 5: { i16 s; std::memcpy(&s, element + component * 2, 2); return static_cast<f32>(s); } // S32K
        case 6: { // CMP
            // One word of three signed fields from the bottom, 11:11:10 bits (Xbox Direct3D's NORMPACKED3, a
            // packed normal). Each widens to 16 bits, the bits below its sign repeated into the low bits, then
            // decodes as S1.
            u32 w;
            std::memcpy(&w, element, 4);
            if (component == 2) {
                const i32 z = static_cast<i32>(w) >> 22;
                return normalized_16(static_cast<i32>(static_cast<u32>(z) << 6) | ((z & 0x1ff) >> 3));
            }
            const i32 field = component == 0 ? static_cast<i32>(w << 21) >> 21 : static_cast<i32>(w << 10) >> 21;
            return normalized_16(static_cast<i32>(static_cast<u32>(field) << 5) | ((field & 0x3ff) >> 5));
        }
        default: return 0.0f;
    }
}

// CMP's one word carries three.
u32 vertex_components(u32 type, u32 size) {
    return std::min(type == 6 ? 3u : size, 4u);
}

u32 vertex_element_bytes(u32 type, u32 size) {
    return type == 2 ? 4 * size : (type == 1 || type == 5) ? 2 * size : 4;
}

// An immediate vertex takes every attribute's current value as its position completes it.
void imm_finish(graphics &pgraph) {
    std::array<std::array<f32, 4>, 16> v{};
    for (u32 a = 0; a < 16; ++a) v[a] = pgraph.imm_given[a] ? pgraph.imm_value[a] : std::array<f32, 4>{0, 0, 0, 1};
    if (pgraph.imm_vertices.size() < (1u << 16)) pgraph.imm_vertices.push_back(v);
}

void imm_set(graphics &pgraph, u32 attribute) {
    pgraph.imm_given[attribute] = pgraph.imm_populated[attribute] = true;
    pgraph.fetched_mask &= ~(0x10001u << attribute);
}

// The values a draw's last fetched vertex left, for the attributes this draw leaves out.
void take_fetched(core &gpu, graphics &pgraph, const std::array<bool, 16> &supplied) {
    for (u32 a = 0; a < 16; ++a) {
        if (!((pgraph.fetched_mask >> a) & 0x10001u) || supplied[a]) continue;
        if (!((pgraph.fetched_mask >> a) & 1)) gpu.refetch_composed(a);
        const u32 format = pgraph.fetched_format[a], type = format & 0xf;
        std::array<f32, 4> value{0, 0, 0, 1};
        for (u32 c = 0; c < vertex_components(type, (format >> 4) & 0xf); ++c)
            value[c] = decode_component(pgraph.fetched_raw[a].data(), type, c);
        pgraph.imm_value[a] = value;
        pgraph.imm_given[a] = true;
        pgraph.fetched_mask &= ~(0x10001u << a);
    }
}

// A draw that decoded its vertices leaves its last one's values current at once.
void keep_last_decoded(graphics &pgraph, const graphics::draw_capture_t &capture, u32 last_record) {
    for (u32 a = 0; a < 16; ++a) {
        if (capture.slot[a] < 0) continue;
        pgraph.imm_value[a] = capture.vertices[static_cast<size_t>(last_record) * capture.stride + static_cast<u32>(capture.slot[a])];
        pgraph.imm_given[a] = true;
        pgraph.fetched_mask &= ~(0x10001u << a);
    }
}

// The NV10-style immediate attribute methods, nv20_3d VERTEX_POS/NOR/COL/COL2/TX0-3/FOG/WEIGHT: each form
// loads one attribute's current value, as SET_VERTEX_DATA does, the rest of the value at its
// defaults (0, 0, 0, 1). Drivers set the values draws take for what their vertex arrays leave out:
// the Direct3D driver's white diffuse, zero normal and texture coordinates. Words are floats, pairs
// of signed shorts, normals normalised, or four bytes over [0, 1]; a position's last word completes
// an immediate vertex.
enum class legacy_kind : u8 { floats, shorts, bytes };
struct legacy_attribute { u32 first, words, attribute; legacy_kind kind; };
constexpr legacy_attribute legacy_attributes[] = {
    {0x1500, 3, 0, legacy_kind::floats}, {0x1518, 4, 0, legacy_kind::floats}, {0x1528, 2, 0, legacy_kind::shorts},
    {0x1530, 3, 2, legacy_kind::floats}, {0x1540, 2, 2, legacy_kind::shorts},
    {0x1550, 4, 3, legacy_kind::floats}, {0x1560, 3, 3, legacy_kind::floats}, {0x156c, 1, 3, legacy_kind::bytes},
    {0x1570, 4, 4, legacy_kind::floats}, {0x1580, 3, 4, legacy_kind::floats}, {0x158c, 1, 4, legacy_kind::bytes},
    {0x1590, 2, 9, legacy_kind::floats}, {0x1598, 1, 9, legacy_kind::shorts}, {0x15a0, 4, 9, legacy_kind::floats}, {0x15b0, 2, 9, legacy_kind::shorts},
    {0x15b8, 2, 10, legacy_kind::floats}, {0x15c0, 1, 10, legacy_kind::shorts}, {0x15c8, 4, 10, legacy_kind::floats}, {0x15d8, 2, 10, legacy_kind::shorts},
    {0x15e0, 2, 11, legacy_kind::floats}, {0x15e8, 1, 11, legacy_kind::shorts}, {0x15f0, 4, 11, legacy_kind::floats}, {0x1600, 2, 11, legacy_kind::shorts},
    {0x1608, 2, 12, legacy_kind::floats}, {0x1610, 1, 12, legacy_kind::shorts}, {0x1620, 4, 12, legacy_kind::floats}, {0x1630, 2, 12, legacy_kind::shorts},
    {0x1698, 1, 5, legacy_kind::floats},
    // The skinning weights, one to four of them.
    {0x169c, 1, 1, legacy_kind::floats}, {0x16a0, 2, 1, legacy_kind::floats}, {0x16b0, 3, 1, legacy_kind::floats}, {0x16c0, 4, 1, legacy_kind::floats},
};
bool legacy_attribute_method(graphics &pgraph, u32 method, u32 parameter) {
    for (const auto &form : legacy_attributes) {
        if (method < form.first || method >= form.first + form.words * 4) continue;
        const u32 word = (method - form.first) / 4;
        auto &value = pgraph.imm_value[form.attribute];
        if (word == 0) value = {0, 0, 0, 1};
        switch (form.kind) {
            case legacy_kind::floats: std::memcpy(&value[word], &parameter, 4); break;
            case legacy_kind::shorts:
                for (u32 half = 0; half < 2 && word * 2 + half < 4; ++half) {
                    const i16 s = static_cast<i16>(parameter >> (half * 16));
                    value[word * 2 + half] = form.attribute == 2 ? s / 32767.0f : static_cast<f32>(s);
                }
                break;
            case legacy_kind::bytes:
                for (u32 c = 0; c < 4; ++c) value[c] = normalized_8((parameter >> (c * 8)) & 0xff);
                break;
        }
        // The 3I position's second word carries z alone.
        if (form.attribute == 0 && form.kind == legacy_kind::shorts && word == 1) value[3] = 1;
        imm_set(pgraph, form.attribute);
        if (form.attribute == 0 && word + 1 == form.words) imm_finish(pgraph);
        return true;
    }
    return false;
}

// Each attribute its source supplies: each value starting at (0, 0, 0, 1) for the components the
// source leaves out. The rest take one value for every vertex: the attribute's current value, if
// one was ever given, else (0, 0, 0, 1); it outlasts BEGIN: the OpenGL driver sets the current
// colour once for the draws after it.
void lay_out_vertices(core &gpu, graphics::draw_capture_t &capture, u32 records, const std::array<bool, 16> &supplied) {
    graphics &pgraph = gpu.pgraph;
    if (pgraph.fetched_mask) take_fetched(gpu, pgraph, supplied);
    capture.stride = 0;
    for (u32 a = 0; a < 16; ++a) {
        capture.constant[a] = {0, 0, 0, 1};
        if (supplied[a]) {
            capture.slot[a] = static_cast<i32>(capture.stride++);
            continue;
        }
        capture.slot[a] = -1;
        if (!pgraph.imm_given[a]) continue;
        capture.vfmt[a] = (4u << 4) | 2u;
        capture.constant[a] = pgraph.imm_value[a];
    }
    capture.records = records;
    capture.vertices.assign(static_cast<size_t>(records) * capture.stride, {0, 0, 0, 1});
}

// Context DMA indices by (method-180h)/4.
constexpr u32 dma_texture_a = 1, dma_texture_b = 2, dma_color = 5, dma_zeta = 6, dma_vertex_a = 7, dma_vertex_b = 8;
}

core::method_outcome core::draw_method(u32 method, u32 parameter) {
    const auto ranges_to_elements = [&] {
        for (u32 i = 0; i < pgraph.arrays_count && pgraph.inline_elements.size() < (1u << 20); ++i)
            pgraph.inline_elements.push_back(pgraph.arrays_start + i);
        pgraph.arrays_count = 0;
    };
    if (method == 0x1818) {
        // INLINE_ARRAY: vertex data in the pushbuffer, in the arrays' formats.
        if (pgraph.inline_array.size() < (1u << 20)) pgraph.inline_array.push_back(parameter);
        return method_outcome::applied;
    }
    if (method == 0x1800) {
        // ARRAY_ELEMENT16: two 16-bit indices per dword.
        ranges_to_elements();
        if (pgraph.inline_elements.size() < (1u << 20)) {
            pgraph.inline_elements.push_back(parameter & 0xffff);
            pgraph.inline_elements.push_back((parameter >> 16) & 0xffff);
        }
        return method_outcome::applied;
    }
    if (method == 0x1808) {
        // ARRAY_ELEMENT32.
        ranges_to_elements();
        if (pgraph.inline_elements.size() < (1u << 20)) pgraph.inline_elements.push_back(parameter);
        return method_outcome::applied;
    }
    if (method == 0x1810) {
        const u32 start = parameter & 0xffffff, count = (parameter >> 24) + 1;
        if (pgraph.arrays_count && start != pgraph.arrays_start + pgraph.arrays_count) ranges_to_elements();
        if (!pgraph.inline_elements.empty()) {
            // DRAW_ARRAYS inside an element list appends the sequential range.
            for (u32 i = 0; i < count && pgraph.inline_elements.size() < (1u << 20); ++i) pgraph.inline_elements.push_back(start + i);
            return method_outcome::applied;
        }
        if (!pgraph.arrays_count) pgraph.arrays_start = start;
        pgraph.arrays_count += count;
        return method_outcome::applied;
    }
    // Immediate vertex submission. Slot 0 completing a vertex finishes it.
    if (method >= 0x1880 && method < 0x1900) {
        const u32 slot = (method - 0x1880) / 4, part = slot % 2, attr = slot / 2;
        if (attr < 16) {
            std::memcpy(&pgraph.imm_value[attr][part], &parameter, 4);
            pgraph.imm_value[attr][2] = 0.0f;
            pgraph.imm_value[attr][3] = 1.0f;
            imm_set(pgraph, attr);
            if (attr == 0 && part == 1) imm_finish(pgraph);
        }
        return method_outcome::applied;
    }
    if (method >= 0x1900 && method < 0x1940) {
        // SET_VERTEX_DATA2S: two signed shorts, as they are (not normalised), the rest (0, 1).
        const u32 attr = (method - 0x1900) / 4;
        if (attr < 16) {
            pgraph.imm_value[attr] = {static_cast<f32>(static_cast<i16>(parameter & 0xffff)), static_cast<f32>(static_cast<i16>(parameter >> 16)), 0.0f, 1.0f};
            imm_set(pgraph, attr);
            if (attr == 0) imm_finish(pgraph);
        }
        return method_outcome::applied;
    }
    if (method >= 0x1940 && method < 0x1980) {
        const u32 attr = (method - 0x1940) / 4;
        if (attr < 16) {
            for (u32 c = 0; c < 4; ++c) pgraph.imm_value[attr][c] = normalized_8((parameter >> (c * 8)) & 0xff);
            imm_set(pgraph, attr);
            if (attr == 0) imm_finish(pgraph);
        }
        return method_outcome::applied;
    }
    if (method >= 0x1980 && method < 0x1a00) {
        const u32 slot = (method - 0x1980) / 4, part = slot % 2, attr = slot / 2;
        if (attr < 16) {
            pgraph.imm_value[attr][part * 2] = static_cast<f32>(static_cast<i16>(parameter & 0xffff));
            pgraph.imm_value[attr][part * 2 + 1] = static_cast<f32>(static_cast<i16>(parameter >> 16));
            imm_set(pgraph, attr);
            if (attr == 0 && part == 1) imm_finish(pgraph);
        }
        return method_outcome::applied;
    }
    if (method >= 0x1a00 && method < 0x1b00) {
        const u32 slot = (method - 0x1a00) / 4, part = slot % 4, attr = slot / 4;
        if (attr < 16) {
            std::memcpy(&pgraph.imm_value[attr][part], &parameter, 4);
            imm_set(pgraph, attr);
            if (attr == 0 && part == 3) imm_finish(pgraph);
        }
        return method_outcome::applied;
    }
    if (method >= 0x1500 && method < 0x16d0 && legacy_attribute_method(pgraph, method, parameter)) return method_outcome::applied;
    if (method >= 0x1720 && method < 0x1760) {
        u32 &offset = pgraph.vertex_arrays[(method - 0x1720) / 4].offset;
        if (pgraph.primitive_mode && offset != parameter) [[unlikely]] keep_arrays();
        offset = parameter;
        return method_outcome::applied;
    }
    if (method >= 0x1760 && method < 0x17a0) {
        u32 &format = pgraph.vertex_arrays[(method - 0x1760) / 4].format;
        if (pgraph.primitive_mode && format != parameter) [[unlikely]] keep_arrays();
        format = parameter;
        return method_outcome::applied;
    }
    if (method != 0x17fc) return method_outcome::not_mine;
    // SET_BEGIN_END.
    if (parameter != 0) {
        // BEGIN: latch the primitive op. A BEGIN inside a primitive keeps the indices and arrays it has gathered:
        // Direct3D sends Jedi Academy's long index lists 1,022 indices at a time, each after another BEGIN of the
        // same op. It empties the immediate vertices: a position written outside a primitive is no vertex of the
        // next one (The Matrix: Path of Neo writes one before each of its movie quads, sent as inline arrays). Indices,
        // arrays and inline vertices sent while no primitive is open belong to none: Dr. Muto sends the indices 0 to 3
        // before each BEGIN of its lab's strips, and joined to the strip they stretch its first triangles across the
        // room. END empties the primitive.
        if (!pgraph.primitive_mode) {
            pgraph.inline_array.clear();
            pgraph.inline_elements.clear();
            pgraph.moved_arrays.clear();
            pgraph.arrays_count = 0;
        }
        pgraph.primitive_mode = parameter & 0xf;
        pgraph.imm_vertices.clear();
        pgraph.imm_populated.fill(false);
        return method_outcome::applied;
    }
    // END.
    if (!pgraph.moved_arrays.empty()) [[unlikely]] {
        ranges_to_elements();
        draw_moved_arrays();
    }
    if (pgraph.arrays_count) {
        if (host.capture_render_commands) draw_from_arrays(pgraph.arrays_count, pgraph.arrays_start, nullptr);
        pgraph.arrays_count = 0;
    }
    const bool have_elements = !pgraph.inline_elements.empty();
    const bool have_imm = !pgraph.imm_vertices.empty();
    const bool have_inline = !pgraph.inline_array.empty();
    if (host.capture_render_commands && have_elements) {
        draw_from_arrays(static_cast<u32>(pgraph.inline_elements.size()), 0, pgraph.inline_elements.data());
    } else if (host.capture_render_commands && (have_imm || have_inline)) {
        graphics::draw_capture_t capture = begin_draw_capture();
        u32 vertex_count = 0;
        if (have_imm) {
            vertex_count = static_cast<u32>(pgraph.imm_vertices.size());
            lay_out_vertices(*this, capture, vertex_count, pgraph.imm_populated);
            for (u32 a = 0; a < 16; ++a) capture.vfmt[a] = pgraph.imm_given[a] ? ((4u << 4) | 2u) : 0u;
            for (u32 i = 0; i < vertex_count; ++i) for (u32 a = 0; a < 16; ++a)
                if (capture.slot[a] >= 0) capture.vertices[static_cast<size_t>(i) * capture.stride + static_cast<u32>(capture.slot[a])] = pgraph.imm_vertices[i][a];
        } else {
            u32 offset = 0, attribute_offset[16] = {0}, attribute_bytes[16] = {0}, attribute_count[16] = {0};
            for (u32 a = 0; a < 16; ++a) {
                const auto &vertex_array = pgraph.vertex_arrays[a];
                const u32 type = vertex_array.format & 0xf, count = (vertex_array.format >> 4) & 0xf;
                if (!count) continue;
                const u32 size = (type == 0 || type == 4) ? 1 : ((type == 1 || type == 5) ? 2 : 4);
                // Each attribute fills whole dwords, as the pushbuffer is dwords: an S32K x1 takes four bytes
                // (Murakumo's sparks: three floats, three floats and one, 28 bytes a vertex; at 26 every vertex after
                // the first read two bytes late).
                attribute_offset[a] = offset;
                attribute_bytes[a] = size;
                attribute_count[a] = count;
                offset += (size * count + 3) & ~3u;
            }
            const u32 vertex_bytes = offset;
            const u8 *bytes = reinterpret_cast<const u8 *>(pgraph.inline_array.data());
            vertex_count = vertex_bytes ? static_cast<u32>(pgraph.inline_array.size() * 4 / vertex_bytes) : 0;
            std::array<bool, 16> supplied{};
            for (u32 a = 0; a < 16; ++a) supplied[a] = attribute_count[a] != 0;
            lay_out_vertices(*this, capture, vertex_count, supplied);
            for (u32 a = 0; a < 16; ++a) {
                if (!attribute_count[a]) continue;
                const u32 type = pgraph.vertex_arrays[a].format & 0xf, slot = static_cast<u32>(capture.slot[a]);
                for (u32 v = 0; v < vertex_count; ++v) {
                    const u8 *p = bytes + static_cast<size_t>(v) * vertex_bytes + attribute_offset[a];
                    auto &value = capture.vertices[static_cast<size_t>(v) * capture.stride + slot];
                    // Inline data takes the arrays' formats: D3D colours are BGRA bytes.
                    for (u32 c = 0; c < vertex_components(type, attribute_count[a]); ++c) value[c] = decode_component(p, type, c);
                }
            }
            if (vertex_count) keep_last_decoded(pgraph, capture, vertex_count - 1);
        }
        capture.count = vertex_count;
        submit_draw(std::move(capture));
    }
    pgraph.inline_array.clear();
    pgraph.inline_elements.clear();
    pgraph.imm_vertices.clear();
    pgraph.primitive_mode = 0;
    return method_outcome::applied;
}

graphics::draw_capture_t core::begin_draw_capture() {
    graphics::draw_capture_t s;
    s.program = pgraph.program_blocks.share(pgraph.transform_program);
    s.constants = pgraph.constant_blocks.share(pgraph.transform_constants);
    s.prim = pgraph.primitive_mode;
    s.prog_start = pgraph.transform_program_start;
    s.execution_mode = pgraph.transform_execution_mode & 3;
    for (u32 t = 0; t < 4; ++t) s.stages[t] = pgraph.texture_stages[t];
    s.rs = pgraph.render_state;
    for (u32 a = 0; a < 16; ++a) s.vfmt[a] = pgraph.vertex_arrays[a].format;
    s.count_zpass = pgraph.zpass_pixel_count_enable != 0;
    s.blend_color = pgraph.blend_color;
    s.offset_factor = pgraph.polygon_offset_factor;
    s.offset_bias = pgraph.polygon_offset_bias;
    s.clip_min = pgraph.clip_min;
    s.clip_max = pgraph.clip_max;
    s.raster = pgraph.raster;
    return s;
}

namespace {
void distinct_records(const u32 *elements, u32 count, u32 low, u32 high, std::vector<u32> &distinct,
                      std::vector<u32> &table, std::vector<u32> &records_of) {
    distinct.clear();
    records_of.resize(count);
    if (static_cast<u64>(high - low) < std::min<u64>(static_cast<u64>(count) * 4 + 4096, 1u << 22)) {
        if (table.size() <= high - low) table.resize(static_cast<size_t>(high - low) + 1, ~0u);
        for (u32 i = 0; i < count; ++i) {
            u32 &record = table[elements[i] - low];
            if (record == ~0u) {
                record = static_cast<u32>(distinct.size());
                distinct.push_back(elements[i]);
            }
            records_of[i] = record;
        }
        for (const u32 index : distinct) table[index - low] = ~0u;
    } else {
        distinct.assign(elements, elements + count);
        std::sort(distinct.begin(), distinct.end());
        distinct.erase(std::unique(distinct.begin(), distinct.end()), distinct.end());
        for (u32 i = 0; i < count; ++i)
            records_of[i] = static_cast<u32>(std::lower_bound(distinct.begin(), distinct.end(), elements[i]) - distinct.begin());
    }
}
}

namespace {
template<class Where>
inline void decode_attribute(u32 type, u32 size, u32 records, std::array<f32, 4> *out, u32 stride, Where &&where) {
    const u32 components = vertex_components(type, size);
    const auto each = [&](auto decode) {
        for (u32 r = 0; r < records; ++r, out += stride)
            if (const u8 *p = where(r)) decode(p, *out);
    };
    if (type == 2) each([&](const u8 *p, std::array<f32, 4> &value) { std::memcpy(value.data(), p, static_cast<size_t>(components) * 4); });
    else if (type == 0) each([&](const u8 *p, std::array<f32, 4> &value) {
        for (u32 c = 0; c < components; ++c) value[c] = normalized_8(p[(c < 3 ? 2 - c : 3)]);
    });
    else each([&](const u8 *p, std::array<f32, 4> &value) {for (u32 c=0;c<components;++c)value[c]=decode_component(p,type,c); });
}
}

bool core::find_vertex_source(u32 count, u32 first, const u32 *elements, vertex_source &source) {
    u32 low = first, high = first + (count - 1);
    if (elements) {
        low = high = elements[0];
        for (u32 i = 1; i < count; ++i) {
            low = std::min(low, elements[i]);
            high = std::max(high, elements[i]);
        }
        if (static_cast<u64>(high - low) > static_cast<u64>(count) * 2 + 256) return false;
    }
    struct span_t { const u8 *begin; u64 size; u32 attribute; };
    std::array<span_t, 16> spans{};
    draw_objects objects(*this);
    u32 nspans = 0;
    for (u32 a = 0; a < 16; ++a) {
        const auto &vertex_array = pgraph.vertex_arrays[a];
        const u32 type = vertex_array.format & 0xf, size = (vertex_array.format >> 4) & 0xf, stride = (vertex_array.format >> 8) & 0xffffff;
        if (!size) continue;
        const u32 element = vertex_element_bytes(type, size);
        // Offset bit 31 picks the DMA object.
        const u64 start = static_cast<u64>(vertex_array.offset & 0x7fffffffu) + static_cast<u64>(low) * stride, span = static_cast<u64>(high - low) * stride + element;
        // Memory colour targets will cover once their stores land: the draw is composed (gather_composed).
        const u8 *base = start + span <= 0x80000000ull ? vertex_bytes(objects, vertex_array.offset + low * stride, static_cast<u32>(span),
                                                                      pending_vertices::refuse) : nullptr;
        if (!base) return false;
        spans[nspans++] = {base, span, a};
    }
    std::sort(spans.begin(), spans.begin() + nspans, [](const span_t &x, const span_t &y) { return x.begin < y.begin; });
    source.low = low;
    source.high = high;
    source.raw_at = {};
    source.nruns = 0;
    source.bytes = 0;
    for (u32 n = 0; n < nspans;) {
        const u8 *begin = spans[n].begin, *end = begin + spans[n].size;
        u32 last = n + 1;
        while (last < nspans && spans[last].begin <= end) {
            end = std::max(end, spans[last].begin + spans[last].size);
            ++last;
        }
        for (; n < last; ++n) source.raw_at[spans[n].attribute] = static_cast<u32>(source.bytes + static_cast<size_t>(spans[n].begin - begin));
        source.runs[source.nruns++] = {begin, static_cast<size_t>(end - begin)};
        source.bytes += static_cast<size_t>(end - begin);
    }
    return true;
}

// The card fetches each vertex as its index or range comes, from where the arrays are then: a primitive's vertices so
// far keep theirs when a method moves an array before the next (Avatar: The Last Airbender opens one list of quads and
// points the arrays at each of its particles in turn, vertices 0 to 3 of every one). The draws wait for the END.
void core::keep_arrays() {
    for (u32 i = 0; i < pgraph.arrays_count && pgraph.inline_elements.size() < (1u << 20); ++i)
        pgraph.inline_elements.push_back(pgraph.arrays_start + i);
    pgraph.arrays_count = 0;
    const u32 end = static_cast<u32>(pgraph.inline_elements.size());
    if (end > (pgraph.moved_arrays.empty() ? 0 : pgraph.moved_arrays.back().end))
        pgraph.moved_arrays.push_back({end, pgraph.vertex_arrays});
}

void core::draw_moved_arrays() {
    const u32 op = pgraph.primitive_mode, corners = op == 1 ? 1 : op == 2 ? 2 : op == 5 ? 3 : op == 8 ? 4 : 0;
    const bool whole = corners && std::ranges::all_of(pgraph.moved_arrays, [&](const auto &moved) { return moved.end % corners == 0; });
    if (!whole)
        report_unmodelled(model.name, "vertex arrays moved within a strip, a fan or one primitive (its op): all read from where they were last", op);
    else {
        const auto last = pgraph.vertex_arrays;
        const u32 *elements = pgraph.inline_elements.data();
        const u32 count = static_cast<u32>(pgraph.inline_elements.size());
        u32 at = 0;
        const auto draw_to = [&](u32 end) {
            if (host.capture_render_commands && end > at) draw_from_arrays(end - at, 0, elements + at);
            at = end;
        };
        for (const auto &moved : pgraph.moved_arrays) {
            pgraph.vertex_arrays = moved.arrays;
            draw_to(moved.end);
        }
        pgraph.vertex_arrays = last;
        draw_to(count);
        pgraph.inline_elements.clear();
    }
    pgraph.moved_arrays.clear();
}

void core::draw_from_arrays(u32 count, u32 first, const u32 *elements) {
    vertex_source source;
    const bool found = find_vertex_source(count, first, elements, source);
    if (found && count) keep_fetched(source, elements ? elements[count - 1] : first + count - 1);
    if (found && join_same_state(source, count, first, elements)) return;
    graphics::draw_capture_t capture = begin_draw_capture();
    capture.count = count;
    gather_array_attributes(capture, count, first, elements, found ? &source : nullptr);
#if defined(NVXX_KEPT_VERTICES)
    submit_draw(std::move(capture), found ? &source : nullptr);
#else
    submit_draw(std::move(capture));
#endif
}

// The last vertex's bytes, for the attributes a later draw leaves out (pgraph.fetched_raw).
void core::keep_fetched(const vertex_source &source, u32 last) {
    if (last < source.low || last > source.high || !source.nruns) return;
    for (u32 a = 0; a < 16; ++a) {
        const u32 format = pgraph.vertex_arrays[a].format, size = (format >> 4) & 0xf;
        if (!size) continue;
        size_t at = source.raw_at[a] + static_cast<size_t>(last - source.low) * ((format >> 8) & 0xffffff);
        const u32 bytes = std::min(vertex_element_bytes(format & 0xf, size), 16u);
        u8 *to = pgraph.fetched_raw[a].data();
        u32 run = 0;
        while (run + 1 < source.nruns && at >= source.runs[run].second) at -= source.runs[run++].second;
        if (at + bytes <= source.runs[run].second) {
            std::memcpy(to, source.runs[run].first + at, bytes);
        } else { // the element crosses into the next run
            for (u32 b = 0; b < bytes; ++b, ++at) {
                while (run + 1 < source.nruns && at >= source.runs[run].second) at -= source.runs[run++].second;
                to[b] = at < source.runs[run].second ? source.runs[run].first[at] : 0;
            }
        }
        pgraph.fetched_format[a] = format;
        pgraph.fetched_mask |= 1u << a;
    }
}

#if defined(NVXX_KEPT_VERTICES)
u32 core::raw_runs_of(const vertex_source &source, graphics::raw_run *out, u32 &bytes) const {
    const u8 *const memory = port.memory(port.context);
    bytes = 0;
    for (u32 n = 0; n < source.nruns; ++n) {
        const auto &[p, size] = source.runs[n];
        if (p < memory || static_cast<u64>(p - memory) + size > memory_size) return 0;
        out[n] = {static_cast<u32>(p - memory), static_cast<u32>(size), 0};
        bytes += static_cast<u32>(size);
    }
    return source.nruns;
}
#endif

void core::gather_array_attributes(graphics::draw_capture_t &capture, u32 count, u32 first, const u32 *elements,
                                   const vertex_source *source) {
    std::array<bool, 16> supplied{};
    for (u32 a = 0; a < 16; ++a) supplied[a] = ((pgraph.vertex_arrays[a].format >> 4) & 0xf) != 0;
    if (!count || !source) {
        if (count) gather_array_attributes_now(capture, count, first, elements);
        else lay_out_vertices(*this, capture, 0, supplied);
        return;
    }
    const auto reuse = [&](auto &storage, auto &spares) {
        if (!storage.capacity() && host.spares_budget) host.spares_budget->take(spares, storage);
        storage.clear();
    };
    reuse(capture.raw, host.raw_spares);
    source->append(capture.raw);
    capture.raw_at = source->raw_at;
    for (u32 a = 0; a < 16; ++a) capture.raw_format[a] = pgraph.vertex_arrays[a].format;
    capture.raw_low = source->low;
    capture.raw_high = source->high;
    capture.raw_first = first;
    if (elements) {
        reuse(capture.raw_indices, host.raw_index_spares);
        capture.raw_indices.assign(elements, elements + count);
    }
    capture.raw_pending = true;
    lay_out_vertices(*this, capture, 0, supplied);
}

template<class Make> void append_each(std::vector<u32> &to, u32 count, Make &&make) {
    const size_t at = to.size();
    to.resize(at + count);
    u32 *const out = to.data() + at;
    for (u32 i = 0; i < count; ++i) out[i] = make(i);
}

template<class Each> void walk_portions(graphics::draw_capture_t &capture, Each &&each) {
    thread_local std::vector<u32> distinct, table, records_of;
    const bool indexed = !capture.raw_indices.empty();
    capture.records = 0;
    capture.vertices.clear();
    capture.elements.clear();
    if (indexed) capture.elements.reserve(capture.raw_indices.size());
    const auto portion = [&](u32 bytes_at, const std::array<u32, 16> &at, const u32 *elements, u32 low, u32 high, u32 first, u32 count) {
        const u32 base = capture.records;
        // Direct3D's indexed draws name a range of vertices and use nearly all of it.
        const bool span = elements && high - low < count;
        const u32 *named = nullptr;
        u32 records = count, from = first;
        if (span) {
            records = high - low + 1;
            from = low;
            const u32 shift = base - low;
            append_each(capture.elements, count, [&](u32 i) { return elements[i] + shift; });
        } else if (elements) {
            distinct_records(elements, count, low, high, distinct, table, records_of);
            const u32 *const of = records_of.data();
            append_each(capture.elements, count, [&](u32 i) { return base + of[i]; });
            records = static_cast<u32>(distinct.size());
            named = distinct.data();
        }
        capture.records = base + records;
        each(bytes_at, at, low, base, records, from, named);
    };
    if (capture.raw_parts.empty())
        portion(0, capture.raw_at, indexed ? capture.raw_indices.data() : nullptr, capture.raw_low, capture.raw_high, capture.raw_first,
                indexed ? static_cast<u32>(capture.raw_indices.size()) : capture.raw_high - capture.raw_low + 1);
    for (const auto &part : capture.raw_parts)
        portion(part.bytes_at, part.layout ? capture.raw_layouts[part.layout - 1] : capture.raw_at,
                indexed ? capture.raw_indices.data() + part.index_at : nullptr, part.low, part.high, part.first, part.count);
}

void decode_vertices(graphics::draw_capture_t &capture, std::vector<std::array<f32, 4>> *into) {
    if (!capture.raw_pending) return;
    capture.raw_pending = false;
    std::vector<std::array<f32, 4>> &out = into ? *into : capture.vertices;
    const size_t origin = into ? into->size() : 0;
    if (into) capture.input_record = static_cast<u32>(origin);
    walk_portions(capture, [&](u32 bytes_at, const std::array<u32, 16> &at, u32 low, u32 base, u32 records, u32 from, const u32 *named) {
        out.resize(origin + static_cast<size_t>(base + records) * capture.stride, {0, 0, 0, 1});
        const u8 *raw = capture.raw.data() + bytes_at;
        for (u32 a = 0; a < 16; ++a) {
            if (capture.slot[a] < 0) continue;
            const u32 format = capture.raw_format[a], type = format & 0xf, size = (format >> 4) & 0xf, stride = (format >> 8) & 0xffffff;
            const u8 *bytes = raw + at[a];
            const u32 slot = static_cast<u32>(capture.slot[a]);
            decode_attribute(type, size, records, out.data() + origin + static_cast<size_t>(base) * capture.stride + slot, capture.stride,
                             [&](u32 r) { return bytes + static_cast<size_t>((named ? named[r] : from + r) - low) * stride; });
        }
    });
}

void lay_out_records(graphics::draw_capture_t &capture, raw_layout &layout) {
    if (!capture.raw_pending) return;
    capture.raw_portion = static_cast<u32>(layout.portions.size());
    walk_portions(capture, [&](u32 bytes_at, const std::array<u32, 16> &at, u32 low, u32 base, u32 records, u32 from, const u32 *named) {
        raw_portion portion{base, records, bytes_at, from - low, ~0u, &at};
        if (named) {
            portion.map = static_cast<u32>(layout.vertex_of.size());
            append_each(layout.vertex_of, records, [&](u32 r) { return named[r] - low; });
        }
        layout.portions.push_back(portion);
    });
    capture.raw_portions = static_cast<u32>(layout.portions.size()) - capture.raw_portion;
}

void decode_record(const graphics::draw_capture_t &draw, const raw_layout &layout, u32 record,
                   std::array<std::array<f32, 4>, 16> &attributes) {
    for (u32 p = draw.raw_portion; p < draw.raw_portion + draw.raw_portions; ++p) {
        const raw_portion &portion = layout.portions[p];
        if (record < portion.first_record || record - portion.first_record >= portion.records) continue;
        const u32 within = record - portion.first_record;
        const size_t index = portion.map != ~0u ? layout.vertex_of[portion.map + within] : portion.vertex_first + within;
        for (u32 a = 0; a < 16; ++a) {
            if (draw.slot[a] < 0) continue;
            const u32 format = draw.raw_format[a], type = format & 0xf, size = (format >> 4) & 0xf, stride = (format >> 8) & 0xffffff;
            const u8 *const bytes = draw.raw.data() + portion.bytes_at + (*portion.at)[a] + index * stride;
            attributes[a] = {0, 0, 0, 1};
            decode_attribute(type, size, 1, &attributes[a], 1, [&](u32) { return bytes; });
        }
        return;
    }
}

void core::gather_array_attributes_now(graphics::draw_capture_t &capture, u32 count, u32 first, const u32 *elements) {
    std::array<bool, 16> supplied{};
    for (u32 a = 0; a < 16; ++a) supplied[a] = ((pgraph.vertex_arrays[a].format >> 4) & 0xf) != 0;
    if (!count) {
        lay_out_vertices(*this, capture, 0, supplied);
        return;
    }
    u32 low = first, high = first + (count - 1);
    auto &distinct = distinct_elements;
    distinct.clear();
    if (elements) {
        low = high = elements[0];
        for (u32 i = 1; i < count; ++i) {
            low = std::min(low, elements[i]);
            high = std::max(high, elements[i]);
        }
        capture.elements.resize(count);
        if (static_cast<u64>(high - low) < std::min<u64>(static_cast<u64>(count) * 4 + 4096, 1u << 22)) {
            auto &table = element_records;
            if (table.size() <= high - low) table.resize(static_cast<size_t>(high - low) + 1, ~0u);
            for (u32 i = 0; i < count; ++i) {
                u32 &record = table[elements[i] - low];
                if (record == ~0u) {
                    record = static_cast<u32>(distinct.size());
                    distinct.push_back(elements[i]);
                }
                capture.elements[i] = record;
            }
            for (const u32 index : distinct) table[index - low] = ~0u;
        } else {
            distinct.assign(elements, elements + count);
            std::sort(distinct.begin(), distinct.end());
            distinct.erase(std::unique(distinct.begin(), distinct.end()), distinct.end());
            for (u32 i = 0; i < count; ++i)
                capture.elements[i] = static_cast<u32>(std::lower_bound(distinct.begin(), distinct.end(), elements[i]) - distinct.begin());
        }
    }
    const u32 records = elements ? static_cast<u32>(distinct.size()) : count;
    lay_out_vertices(*this, capture, records, supplied);
    draw_objects objects(*this);
    for (u32 a = 0; a < 16; ++a) {
        if (!supplied[a]) continue;
        const auto &vertex_array = pgraph.vertex_arrays[a];
        const u32 type = vertex_array.format & 0xf, size = (vertex_array.format >> 4) & 0xf, stride = (vertex_array.format >> 8) & 0xffffff;
        const u32 element = vertex_element_bytes(type, size), slot = static_cast<u32>(capture.slot[a]);
        // Offset bit 31 picks the DMA object.
        const u64 start = static_cast<u64>(vertex_array.offset & 0x7fffffffu) + static_cast<u64>(low) * stride, span = static_cast<u64>(high - low) * stride + element;
        bool composed = false;
        const u8 *base = start + span <= 0x80000000ull ? vertex_bytes(objects, vertex_array.offset + low * stride, static_cast<u32>(span),
                                                                      pending_vertices::compose, &composed) : nullptr;
        if (composed) {
            if (gather_composed(capture, count, first, elements, supplied)) return;
            base = vertex_bytes(objects, vertex_array.offset + low * stride, static_cast<u32>(span));
        }
        decode_attribute(type, size, records, capture.vertices.data() + slot, capture.stride, [&](u32 r) -> const u8 * {
            const u32 index = elements ? distinct[r] : first + r;
            return base ? base + static_cast<size_t>(index - low) * stride : vertex_bytes(objects, vertex_array.offset + index * stride, element);
        });
    }
    keep_last_decoded(pgraph, capture, elements ? capture.elements[count - 1] : count - 1);
}

#if defined(NVXX_KEPT_VERTICES)
void core::submit_draw(graphics::draw_capture_t &&s, const vertex_source *source) {
#else
void core::submit_draw(graphics::draw_capture_t &&s) {
#endif
    // An empty SURFACE_CLIP lets no pixel through: Doom 3: Resurrection of Evil sends draws clipped to 1 by 0 pixels.
    if (!pgraph.surface.clip_w || !pgraph.surface.clip_h) [[unlikely]] return;
    s.surface_state = pgraph.surface;
    resolve_draw_addresses(s);
    s.fixed_function = pgraph.fixed_blocks.share(pgraph.fixed_function);
    s.color_icw = pgraph.comb_color_icw;
    s.color_ocw = pgraph.comb_color_ocw;
    s.alpha_icw = pgraph.comb_alpha_icw;
    s.alpha_ocw = pgraph.comb_alpha_ocw;
    s.factor0 = pgraph.comb_factor0;
    s.factor1 = pgraph.comb_factor1;
    s.combiner_control = pgraph.comb_control;
    s.final0 = pgraph.comb_spec_fog0;
    s.final1 = pgraph.comb_spec_fog1;
    s.final_factor0 = pgraph.comb_spec_fog_factor0;
    s.final_factor1 = pgraph.comb_spec_fog_factor1;
    s.stage_program = pgraph.shader_stage_program;
    // A stage whose program is NONE fetches no texel, whatever texture it is left with: the draw is recorded with it
    // off, so nothing is read, kept or copied for it. (Stubbs the Zombie draws what casts its shadows with stage 3 left
    // on the shadow's texture, the target of those very draws: a copy of it and a pass ended for each, 17 a frame.)
    for (u32 n = 0; n < 4; ++n)
        if (!((s.stage_program >> (n * 5)) & 31)) s.stages[n].control0 &= ~(1u << 30);
    s.stage_input = pgraph.other_stage_input;
    s.shadow_func = pgraph.shadow_depth_func;
    s.dot_rgbmapping = pgraph.dot_rgbmapping;
    s.clip_plane_mode = pgraph.shader_clip_plane_mode;
    s.eye_vector = pgraph.eye_vector;
    ++host.draws;
    host.same_state_serial = draw_object_words(host.same_state_objects) ? draw_state_serial : 0;
#if defined(NVXX_KEPT_VERTICES)
    graphics::raw_run runs[16];
    u32 run_bytes = 0;
    const u32 nruns = host.record_raw_runs && source && s.raw_pending ? raw_runs_of(*source, runs, run_bytes) : 0;
    if (merge_draw(s, runs, nruns, run_bytes)) {
#else
    if (merge_draw(s)) {
#endif
        ++host.compared_joins;
        host.same_state_samples_own = 1;
        host.same_state_at = host.render_commands.size();
        return;
    }
    note_recorded(s.surface_state, s.rs.color_mask != 0, s.stages, 4, false,
                  (s.rs.depth_test_enable && s.rs.depth_mask) || (s.rs.stencil_test_enable && s.rs.stencil_write_mask));
    if (!host.render_commands.empty())
        if (const auto *last = std::get_if<graphics::draw_capture_t>(&host.render_commands.back()))
            s.alike_last = scan_alike(s, *last);
    if (!s.raw_pending) {
        host.same_state_serial = 0;
        if (host.raw_owed) take_owed_reads(s);
    }
    host.same_state_samples_own = 0;
#if defined(NVXX_KEPT_VERTICES)
    if (nruns) {
        auto &table = host.raw_table;
        s.raw_span = static_cast<u32>(table.spans.size());
        table.spans.push_back({static_cast<u32>(table.runs.size()), nruns, run_bytes});
        table.runs.insert(table.runs.end(), runs, runs + nruns);
    }
#endif
    host.render_commands.emplace_back(std::move(s));
    host.same_state_at = host.render_commands.size();
}

const u8 *core::vertex_bytes(draw_objects &objects, u32 offset, u32 size, pending_vertices pending, bool *composed) {
    // Offset bit 31 selects VERTEX_B.
    const u32 dma = pgraph.context_dma[offset >> 31 ? dma_vertex_b : dma_vertex_a];
    dma_address at;
    if (!dma || !objects.translate(dma, offset & 0x7fffffffu, size, at)) return nullptr;
    if (pending == pending_vertices::settle) return dma_bytes(at, size);
    bool dropped = false;
    return vertex_dma_bytes(at, size, pending, composed ? *composed : dropped);
}

// A draw whose vertices lie in memory pending colour targets cover, a target drawn and then read as vertices
// (The Godfather's): its bytes are kept raw, and the batch's renderer composes the targets' pixels into them before
// it decodes them (host.composed_reads), so the draw waits for no target. Each attribute's bytes are kept apart.
// False, nothing kept, when an attribute's bytes cannot be had or are more than composed_vertex_bytes: the draw then
// reads them as any other.
bool core::gather_composed(graphics::draw_capture_t &capture, u32 count, u32 first, const u32 *elements,
                           const std::array<bool, 16> &supplied) {
    static constexpr u64 composed_vertex_bytes = 1u << 20;
    u32 low = first, high = first + (count - 1);
    if (elements) {
        low = high = elements[0];
        for (u32 i = 1; i < count; ++i) {
            low = std::min(low, elements[i]);
            high = std::max(high, elements[i]);
        }
    }
    vertex_source source;
    source.low = low;
    source.high = high;
    std::array<u32, 16> composed_at{};
    u32 composed_mask = 0;
    const u8 *const memory = port.memory(port.context);
    draw_objects objects(*this);
    host.owed_reads.clear();
    for (u32 a = 0; a < 16; ++a) {
        if (!supplied[a]) continue;
        const auto &vertex_array = pgraph.vertex_arrays[a];
        const u32 type = vertex_array.format & 0xf, size = (vertex_array.format >> 4) & 0xf, stride = (vertex_array.format >> 8) & 0xffffff;
        const u64 start = static_cast<u64>(vertex_array.offset & 0x7fffffffu) + static_cast<u64>(low) * stride,
                  span = static_cast<u64>(high - low) * stride + vertex_element_bytes(type, size);
        bool composed = false;
        const u8 *base = start + span <= 0x80000000ull && span <= composed_vertex_bytes
                             ? vertex_bytes(objects, vertex_array.offset + low * stride, static_cast<u32>(span), pending_vertices::compose, &composed)
                             : nullptr;
        if (!base) {
            host.owed_reads.clear();
            return false;
        }
        source.raw_at[a] = static_cast<u32>(source.bytes);
        source.runs[source.nruns++] = {base, static_cast<size_t>(span)};
        if (composed) {
            composed_mask |= 1u << a;
            composed_at[a] = static_cast<u32>(base - memory);
            host.owed_reads.push_back({0, static_cast<u32>(source.bytes), static_cast<u32>(span), composed_at[a]});
        }
        source.bytes += span;
    }
    if (!capture.raw.capacity() && host.spares_budget) host.spares_budget->take(host.raw_spares, capture.raw);
    capture.raw.clear();
    source.append(capture.raw);
    capture.raw_at = source.raw_at;
    for (u32 a = 0; a < 16; ++a) capture.raw_format[a] = pgraph.vertex_arrays[a].format;
    capture.raw_low = low;
    capture.raw_high = high;
    capture.raw_first = first;
    capture.raw_indices.clear();
    if (elements) capture.raw_indices.assign(elements, elements + count);
    capture.elements.clear();
    lay_out_vertices(*this, capture, 0, supplied);
    const u32 last = elements ? elements[count - 1] : first + count - 1;
    keep_fetched(source, last);
    for (u32 a = 0; a < 16; ++a) {
        if (!((composed_mask >> a) & 1)) continue;
        pgraph.fetched_mask = (pgraph.fetched_mask & ~(1u << a)) | (0x10000u << a);
        pgraph.fetched_at[a] = composed_at[a] + (last - low) * ((pgraph.vertex_arrays[a].format >> 8) & 0xffffff);
    }
    // Its own command: submit_draw merges it with no other, then takes the owed reads (take_owed_reads).
    capture.raw_pending = false;
    host.raw_owed = true;
    return true;
}

void core::take_owed_reads(graphics::draw_capture_t &draw) {
    draw.raw_pending = true;
    host.raw_owed = false;
    const u32 command = static_cast<u32>(host.render_commands.size());
    bool grew = false;
    for (auto read : host.owed_reads) {
        read.command = command;
        host.composed_reads.push_back(read);
        // A write to them before the batch is handed over waits for it: the renderer reads them then.
        grew |= host.recorded_reads.add(read.base, static_cast<u64>(read.base) + read.bytes, memory_size);
        if (keep_texture_versions.load(std::memory_order_relaxed)) host.recorded_other_reads.add(read.base, static_cast<u64>(read.base) + read.bytes, memory_size);
    }
    host.owed_reads.clear();
    if (grew) publish_pending();
}

void core::refetch_composed(u32 attribute) {
    const u32 at = pgraph.fetched_at[attribute], format = pgraph.fetched_format[attribute];
    const u32 bytes = std::min(vertex_element_bytes(format & 0xf, (format >> 4) & 0xf), 16u);
    if (!port.memory || static_cast<u64>(at) + bytes > memory_size) return;
    hand_over_for(at, static_cast<u64>(at) + bytes, false);
    settle_memory(at, at + bytes);
    std::memcpy(pgraph.fetched_raw[attribute].data(), port.memory(port.context) + at, bytes);
}

u32 core::local_address(u32 dma, u32 offset) {
    dma_address at;
    if (!dma || !dma_translate(dma_decode(dma), offset, 1, at)) return offset;
    return at.address;
}

// Surfaces and textures are offsets into their context DMA objects.
void core::resolve_surface_addresses(graphics::surface_t &surface) {
    surface.color_offset = local_address(pgraph.context_dma[dma_color], surface.color_offset);
    surface.zeta_offset = local_address(pgraph.context_dma[dma_zeta], surface.zeta_offset);
}

void core::note_color_surface() {
    const bool front = local_address(pgraph.context_dma[dma_color], pgraph.surface.color_offset) == pcrtc.start;
    if (front && !drawing_front) {
        if (guest_flips == flips_at_front && vblanks != front_present_vblank) {
            ++front_presents;
            front_present_vblank = vblanks;
        }
        flips_at_front = guest_flips;
    }
    drawing_front = front;
}

bool core::draw_object_words(std::array<u32, 12> &words) {
    const u8 *const memory = port.memory(port.context);
    const u32 objects[4] = {pgraph.context_dma[dma_color], pgraph.context_dma[dma_zeta],
                          pgraph.context_dma[dma_texture_a], pgraph.context_dma[dma_texture_b]};
    for (u32 n = 0; n < 4; ++n) {
        const u32 handle = objects[n];
        if (!handle) {
            words[n * 3] = words[n * 3 + 1] = words[n * 3 + 2] = 0;
            continue;
        }
        if (static_cast<u64>(handle) + 12 > regs::instance_bytes) return false;
        const u32 flags = instance_dword(memory, handle);
        if (((flags >> 12) & 1) && !((flags >> 13) & 1)) return false; // a page list, not linear
        words[n * 3] = flags;
        words[n * 3 + 1] = instance_dword(memory, handle + 4);
        words[n * 3 + 2] = instance_dword(memory, handle + 8);
    }
    return true;
}

// A draw's addresses translate through at most four context DMA objects: colour, zeta and the two
// texture objects. A disabled stage reads nothing and a palette serves only an indexed texture,
// format 0Bh.
void core::resolve_draw_addresses(graphics::draw_capture_t &capture) {
    draw_objects objects(*this);
    const auto local = [&](u32 dma, u32 offset) {
        dma_address at;
        return dma && objects.translate(dma, offset, 1, at) ? at.address : offset;
    };
    capture.surface_state.color_offset = local(pgraph.context_dma[dma_color], capture.surface_state.color_offset);
    capture.surface_state.zeta_offset = local(pgraph.context_dma[dma_zeta], capture.surface_state.zeta_offset);
    for (auto &stage : capture.stages) {
        if (!(stage.control0 & (1u << 30))) continue;
        stage.offset = local(pgraph.context_dma[(stage.format & 3) == 2 ? dma_texture_b : dma_texture_a], stage.offset);
        if (((stage.format >> 8) & 0xff) != 0x0b) continue;
        // The palette names its own context DMA in bit 0 (B when set) and keeps its LENGTH bits.
        const u32 palette = local(pgraph.context_dma[stage.palette & 1 ? dma_texture_b : dma_texture_a], stage.palette & ~0x3fu);
        stage.palette = (palette & ~0x3fu) | (stage.palette & 0x3fu);
    }
}
}
