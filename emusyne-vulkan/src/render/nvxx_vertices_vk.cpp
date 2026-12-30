#include "render/nvxx_renderer_vk.h"
#include "component/gpu/nvxx/primitive_faces.h"
#if defined(NVXX_KEPT_VERTICES)
#include "component/gpu/coherence/source_check.h"
#endif

#ifdef JSM_VULKAN
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>

#include "component/gpu/nvxx/pgraph/fixed_function.h"
#include "component/gpu/nvxx/pgraph/vsh.h"
#include "helpers/report_unmodelled.h"
#include "render/vk_context.h"
#include "vma/vk_mem_alloc.h"

NVxx_renderer::vertex NVxx_renderer::transform_vertex(
    const NVxx::graphics::draw_capture_t &draw, u32 record, f32 fog, bool back) {
    vertex_attributes attributes;
    for (u32 attribute = 0; attribute < 16; ++attribute) attributes[attribute] = draw.attribute(attribute, record);
    return transform_vertex(draw, attributes, fog, back);
}

void NVxx_renderer::load_constants(const NVxx::graphics::draw_capture_t &draw, NVxx::VSH::core &vsh) {
    static_assert(sizeof(vsh.c) == 192 * 4 * sizeof(u32));
    std::memcpy(vsh.c.data(), draw.constants->data(), sizeof(vsh.c));
    vsh.wrote_constants = false;
}

NVxx_renderer::vertex NVxx_renderer::transform_vertex(
    const NVxx::graphics::draw_capture_t &draw, const vertex_attributes &attributes, f32 fog, bool back, NVxx::VSH::core *loaded) {
    vertex output{};
    if (draw.execution_mode == 0) {
        const NVxx::fixed_function_vertex fixed =
            NVxx::run_fixed_function(*draw.fixed_function, *draw.constants, attributes, back);
        output.position = fixed.position;
        output.diffuse = fixed.diffuse;
        output.specular = fixed.specular;
        output.fog = fixed.fog;
        output.tex = fixed.tex;
        return output;
    }
    std::optional<NVxx::VSH::core> own;
    NVxx::VSH::core &vsh = loaded ? *loaded : own.emplace();
    if (!loaded || vsh.wrote_constants) load_constants(draw, vsh);
    vsh.v = attributes;
    vsh.r = {};
    vsh.a0 = {};
    for (auto &value : vsh.o) value = {0, 0, 0, 1};
    vsh.o[5][0] = fog;
    vsh.run(*draw.program, draw.prog_start);
    output.position = vsh.o[0]; output.diffuse = vsh.o[back ? 7 : 3];
    output.specular = vsh.o[back ? 8 : 4]; output.fog = NVxx::fog_varying(*draw.fixed_function, vsh.o[5][0]);
    for (auto *colour : {&output.diffuse, &output.specular})
        for (f32 &c : *colour) c = std::isnan(c) ? 1.f : std::clamp(c, 0.f, 1.f);
    output.specular = NVxx::specular_register(*draw.fixed_function, output.specular);
    for (u32 stage = 0; stage < 4; ++stage) output.tex[stage] = vsh.o[9 + stage];
    return output;
}

// A record's attributes in the batch being drawn, once its vertices are prepared. Only a captured frame's draw holds its
// vertices itself: a live one's are in the batch's inputs, or still its arrays' bytes, for the GPU to decode.
bool NVxx_renderer::batch_attributes(const NVxx::graphics::draw_capture_t &draw, u32 record, vertex_attributes &attributes) const {
    const auto &inputs = draw.input_provider ? *draw.input_provider : draw;
    attributes = draw.constant;
    if (record >= draw.records) return false;
    if (inputs.raw_portion != ~0u) {
        if (inputs.raw.empty()) return false;
        NVxx::decode_record(inputs, batch.raw, record, attributes);
        return true;
    }
    if (inputs.input_record == ~0u) return false;
    const size_t first = inputs.input_record + static_cast<size_t>(record) * draw.stride;
    for (u32 a = 0; a < 16; ++a) {
        if (draw.slot[a] < 0) continue;
        const size_t at = first + static_cast<u32>(draw.slot[a]);
        if (at >= batch.inputs.size()) return false;
        attributes[a] = batch.inputs[at];
    }
    return true;
}

// Above 1x, a draw in the screen's own pixels: its first, middle and last vertices at a w of 1, or of infinity (an RHW of
// 0). Games draw their pictures and text so; 3D draws fail at the first vertex.
// Pictures and text come in small draws, and one program with one set of constants draws alike: a draw of more than 512
// vertices is not looked at, and each program and constants pair is looked at once a batch (screen_shapes).
bool NVxx_renderer::screen_shape_draw(const NVxx::graphics::draw_capture_t &draw) {
    if (!draw.records || draw.records > 512 || !draw.constants || !draw.fixed_function ||
        (draw.execution_mode != 0 && !draw.program))
        return false;
    const screen_shape_key key{draw.execution_mode != 0 ? draw.program.get() : nullptr, draw.fixed_function.get(),
                               draw.constants.get(), draw.execution_mode != 0 ? draw.prog_start : 0u};
    if (const auto known = screen_shapes.find(key); known != screen_shapes.end()) return known->second;
    const auto screen = [&](u32 record) {
        vertex_attributes attributes;
        if (!batch_attributes(draw, record, attributes)) return false;
        const f32 w = transform_vertex(draw, attributes).position[3];
        return w == 1.f || std::isinf(w);
    };
    const bool found = screen(0) && screen(draw.records - 1) && screen((draw.records - 1) / 2);
    screen_shapes.emplace(key, found);
    return found;
}

// Quads of one color (no lighting, the colors no arrays) are cut as the card cuts them: indexed ones cut the other way move
// their texture a little (Group S Challenge's trees). Of a joined draw in order, each part starts at an even vertex.
NVxx::flat_quads NVxx_renderer::flat_quads_of(const NVxx::graphics::draw_capture_t &draw) {
    if (draw.raster.shade_mode != 0x1d00 || (draw.prim != 8 && draw.prim != 9)) return NVxx::flat_quads::none;
    if (draw.execution_mode == 0 && draw.fixed_function && !draw.fixed_function->lighting && draw.slot[3] < 0 && draw.slot[4] < 0)
        return NVxx::flat_quads::none;
    if (!draw.elements.empty()) return NVxx::flat_quads::cut;
    for (const auto &part : draw.parts)
        if (part.count & 1) return NVxx::flat_quads::cut;
    return NVxx::flat_quads::in_order;
}

bool NVxx_renderer::flat_pass(const NVxx::graphics::draw_capture_t &draw, std::array<f32, 4> &box) {
    if (draw.records < 3 || draw.records > 6 || !draw.parts.empty() || !draw.constants || !draw.fixed_function ||
        (draw.execution_mode != 0 && !draw.program))
        return false;
    f32 w = 0.f;
    for (u32 record = 0; record < draw.records; ++record) {
        vertex_attributes attributes;
        if (!batch_attributes(draw, record, attributes)) return false;
        const auto at = transform_vertex(draw, attributes).position;
        const f32 x = std::floor(at[0] * 16.f) / 16.f, y = std::floor(at[1] * 16.f) / 16.f; // the card's steps
        if (!record) {
            w = at[3];
            box = {x, y, x, y};
        } else if (at[3] != w) {
            return false;
        }
        box = {std::min(box[0], x), std::min(box[1], y), std::max(box[2], x), std::max(box[3], y)};
    }
    return w > 0.f;
}

void NVxx_renderer::vertex_batch::clear() {
    inputs.clear(); states.clear(); programs.clear(); constants.clear(); fixed.clear(); chunks.clear();
    raw.portions.clear(); raw.vertex_of.clear(); raw_copies.clear(); raw_bytes = 0;
#if defined(NVXX_KEPT_VERTICES)
    raw_regions.clear();
#endif
    decode_chunks.clear(); decode_count = 0; raw_states.clear(); raw_inputs = 0;
    index_end = gpu_triangles = 0; wraps = false; index_runs.clear(); index_records.clear(); index_elements.clear(); expected.clear();
    grouping.clear();
    indices.clear(); segments.clear(); parts.clear();
    vertices = 0;
    setups.clear(); odd_setups.clear(); program_at.clear(); constants_at.clear(); fixed_at.clear();
    fog_groups.clear(); back_programs.clear(); fixed_back_at.clear(); fixed_carrying.clear(); carried.clear();
    fog_seen = 0;
    general_chunks.clear();
}

// The fields the XF encoding spreads over an instruction's dwords 1-3. The components of oD1 (output 4, alpha in bit
// 0) that the specular state leaves out of v1 are not written.
NVxx_renderer::vertex_program NVxx_renderer::decode_program(const NVxx::VSH::program_words &words, u32 start, specular_kind specular) {
    static constexpr auto kept = [] {
        std::array<std::array<u8, 16>, 3> masks{};
        for (auto &outputs : masks) outputs.fill(0xf);
        masks[static_cast<u32>(specular_kind::opaque)][4] = 0xe;
        masks[static_cast<u32>(specular_kind::black)][4] = 0;
        return masks;
    }();
    const auto &components = kept[static_cast<u32>(specular)];
    std::array<std::array<u32, 4>, static_cast<size_t>(NVxx::VSH::program_slots) * 2> decoded;
    auto *op = decoded.data();
    u32 x_written = 0; // the output registers whose x it writes
    for (u32 at = start; at < NVxx::VSH::program_slots; ++at) {
        const u32 d1 = words[at * 4 + 1], d2 = words[at * 4 + 2], d3 = words[at * 4 + 3];
        const u32 ilu = (d1 >> 25) & 7, mac = (d1 >> 21) & 0xf, constant = (d1 >> 13) & 0xff, input = (d1 >> 9) & 0xf;
        const bool final = d3 & 1;
        if (mac == 0 && ilu == 0) {
            if (final) break;
            continue;
        }
        const auto operand = [](u32 mux, u32 reg, u32 swizzle, u32 negate) {
            return mux | reg << 2 | swizzle << 6 | negate << 14;
        };
        const u32 out_mac = (d3 >> 24) & 0xf, out_r = (d3 >> 20) & 0xf, out_ilu = (d3 >> 16) & 0xf;
        const u32 out_address = (d3 >> 3) & 0xff;
        // Any write to oFog sets the fog distance, its x, from the result's x, whatever components the mask names
        // (published hardware results, nxdk_pgraph_tests Fog_coord_vec4): Lego Star Wars writes oFog.w.
        const bool fog = ((d3 >> 11) & 1) && (out_address & 0xf) == 5 && ((d3 >> 12) & 0xf);
        const u32 out_o = (fog ? 8u : (d3 >> 12) & 0xf) & components[out_address & 0xf];
        // With both units at work the ILU writes r1.
        const u32 ilu_r = mac != 0 ? 1 : out_r;
        op[0] = {mac | ilu << 4 | ((d3 >> 1) & 1) << 7 | ((d3 >> 2) & 1) << 8 | ((d3 >> 11) & 1) << 9,
                 operand((d2 >> 26) & 3, (d2 >> 28) & 0xf, d1 & 0xff, (d1 >> 8) & 1),
                 operand((d2 >> 11) & 3, (d2 >> 13) & 0xf, (d2 >> 17) & 0xff, (d2 >> 25) & 1),
                 operand((d3 >> 28) & 3, ((d2 & 3) << 2) | ((d3 >> 30) & 3), (d2 >> 2) & 0xff, (d2 >> 10) & 1)};
        op[1] = {constant | input << 8,
                 out_mac | out_r << 4 | out_ilu << 8 | ilu_r << 12 | out_o << 16 | (out_address & 0xf) << 20, 0, 0};
        op += 2;
        x_written |= (d3 >> 11 & out_o >> 3 & 1) << (out_address & 0xf);
        if (final) break;
    }
    const vertex_program program{static_cast<u32>(batch.programs.size()), static_cast<u32>(op - decoded.data()) / 2, (x_written & 1u << 5) != 0};
    batch.programs.insert(batch.programs.end(), decoded.data(), op);
    return program;
}

// The program as the back faces' vertices run it, its back colours, oB0 and oB1, for oD0 and oD1.
std::pair<u32, u32> NVxx_renderer::back_program(std::pair<u32, u32> front, specular_kind specular) {
    const auto [found, added] = batch.back_programs.try_emplace(front.first, static_cast<u32>(batch.programs.size()));
    if (!added) return {found->second, front.second};
    for (u32 i = 0; i < front.second * 2; ++i) batch.programs.push_back(std::array(batch.programs[front.first + i]));
    for (u32 i = 0; i < front.second; ++i) {
        if (!(batch.programs[found->second + i * 2][0] & 0x200)) continue;
        u32 &target = batch.programs[found->second + i * 2 + 1][1];
        u32 output = target >> 20, components = target >> 16 & 0xf;
        if (output == 3 || output == 4) components = 0;
        else if (output == 7 || output == 8) output -= 4;
        if (output == 4 && specular != specular_kind::kept) components &= specular == specular_kind::black ? 0u : 0xeu;
        target = (target & 0xffff) | components << 16 | output << 20;
    }
    return {found->second, front.second};
}

std::vector<u32> NVxx_renderer::transform_words(std::pair<u32, u32> program) const {
    std::vector<u32> words{program.second};
    words.reserve(1 + static_cast<size_t>(program.second) * 6);
    for (u32 i = 0; i < program.second; ++i) {
        const auto &op = batch.programs[program.first + i * 2], &target = batch.programs[program.first + i * 2 + 1];
        words.insert(words.end(), {op[0], op[1], op[2], op[3], target[0], target[1]});
    }
    return words;
}

template<typename T>
u32 NVxx_renderer::share(std::vector<T> &pool, std::unordered_map<const void *, u32> &at, const void *block, size_t count) {
    if (const auto found = at.find(block); found != at.end()) return found->second;
    const u32 first = u32(pool.size());
    pool.resize(pool.size() + count);
    std::memcpy(pool.data() + first, block, count * sizeof(T));
    at.emplace(block, first);
    return first;
}

namespace {
std::array<f32, 4> row4(const std::array<f32, 3> &xyz, f32 w) { return {xyz[0], xyz[1], xyz[2], w}; }
}

NVxx_renderer::fixed_state_gpu NVxx_renderer::fixed_to_gpu(const NVxx::fixed_function_state &front, bool back) {
    const std::optional<NVxx::fixed_function_state> behind = back ? std::optional(NVxx::back_side(front)) : std::nullopt;
    const NVxx::fixed_function_state &state = behind ? *behind : front;
    fixed_state_gpu out{};
    for (u32 i = 0; i < 8; ++i) {
        const auto &light = state.lights[i];
        auto &rows = out.lights[i];
        // The falloff's curve goes in the colours' fourth places.
        rows[0] = row4(light.ambient, light.spot[0]);
        rows[1] = row4(light.diffuse, light.spot[1]);
        rows[2] = row4(light.specular, light.spot[2]);
        rows[3] = row4(light.half_vector, light.range);
        rows[4] = row4(light.direction, 0);
        rows[5] = {light.spot[3], light.spot[4], light.spot[5], light.spot[6]};
        rows[6] = row4(light.position, 0);
        rows[7] = row4(light.attenuation, 0);
    }
    out.control = {state.enabled_lights, state.light_model, state.color_material,
                   (state.lighting ? 1u : 0u) | (state.normalize ? 2u : 0u) |
                       (state.specular && (state.light_model & 1) ? 4u : 0u) | (back ? 8u : 0u) |
                       (state.specular ? 16u : 0u) | (state.skin_mode << 8)};
    out.scene = row4(state.scene, state.alpha);
    out.factor = row4(state.factor, 0);
    const bool local_viewer = state.light_model & 0x10000;
    // The shininess' two curves (nvxx_curve).
    out.shininess = {state.shininess[0], state.shininess[1], state.shininess[2], state.texgen_view ? 1.0f : 0.0f};
    out.local_shininess = {state.shininess[3], state.shininess[4], state.shininess[5], 0};
    // The viewer's position, or its direction at infinity.
    const f32 eye_w = state.eye[3];
    if (!local_viewer) out.eye = row4(state.eye_direction, 0);
    else if (eye_w != 0.0f) out.eye = {state.eye[0] / eye_w, state.eye[1] / eye_w, state.eye[2] / eye_w, 1};
    else out.eye = {0, 0, 0, 1};
    for (u32 stage = 0; stage < 4; ++stage) {
        out.texgen[stage] = state.texgen[stage];
        for (u32 k = 0; k < 4; ++k) {
            out.texgen_plane[stage * 4 + k] = state.texgen_plane[stage][k];
            const auto &m = state.texture_matrix[stage];
            out.texture_matrix[stage * 4 + k] = {m[k * 4], m[k * 4 + 1], m[k * 4 + 2], m[k * 4 + 3]};
        }
    }
    out.texture_matrix_enable = state.texture_matrix_enable;
    out.fog = {state.fog_mode, state.fog_coord, state.fog_enable, state.fog_color};
    out.fog_coefficients = row4(state.fog_coefficients, NVxx::nonfinite_fog_term(state.fog_mode));
    out.fog_plane = state.fog_plane;
    return out;
}

namespace {
bool shows_back(const NVxx::graphics::draw_capture_t &draw) {
    if (!draw.rs.cull_enable) return true;
    const auto shows = [](u32 cull_face) { return cull_face != 0x0405 && cull_face != 0x0408; };
    for (const auto &part : draw.parts)
        if (shows(part.cull_face)) return true;
    return shows(draw.rs.cull_face);
}
}

template<bool debug, bool check>
bool NVxx_renderer::prepare_vertices(const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared) {
    const u32 count = draw.count, records = draw.records;
    const auto &inputs = draw.input_provider ? *draw.input_provider : draw;
    if (!count || !draw.program || !draw.constants || !draw.fixed_function ||
        (inputs.raw_portion == ~0u && inputs.input_record == ~0u && inputs.vertices.size() < static_cast<size_t>(records) * draw.stride) ||
        (!draw.elements.empty() && draw.elements.size() < count))
        return false;
    // The vertex a flat face takes its colours from, SET_PROVOKING_VERTEX: 1 the first of the
    // primitive, 0 the last, in GL's order. A quad's is its last one either way.
    const bool first = draw.raster.provoking_vertex != 0;
    const NVxx::flat_quads flat = flat_quads_of(draw);
    const bool lines = draw.prim >= 2 && draw.prim <= 4;
    const bool quads = lines && (render_sixths != scale_one || draw.raster.line_width != 8 || draw.raster.line_smooth);
    const size_t first_segment = batch.segments.size();
    const size_t first_index = batch.index_end;
    const u32 base = batch.vertices;
    if (const size_t most = first_index + static_cast<size_t>(count) * 3; batch.indices.capacity() < most)
        batch.indices.reserve(std::max(most, batch.indices.capacity() * 2));
    const auto vertex = [&](u32 a) { batch.indices.push_back(base + draw.record(a)); };
    const auto triangle = [&](u32 a, u32 b, u32 c) {
        vertex(a);
        vertex(b);
        vertex(c);
    };
    const auto line = [&](u32 a, u32 b) {
        if (!quads) {
            vertex(a);
            vertex(b);
        } else if (first) {
            batch.segments.push_back({draw.record(a), draw.record(b)});
        } else {
            batch.segments.push_back({draw.record(b), draw.record(a)});
        }
    };
    prepared.assembly = draw.prim == 1 ? topology::points : quads ? topology::line_quads : lines                                                   ? topology::lines
                                                                                                : topology::triangles;
    const auto assemble = [&](u32 at, u32 count, u32 prim) {
        const auto point = [&](u32 a) { vertex(at + a); };
        const auto segment = [&](u32 a, u32 b) { line(at + a, at + b); };
        const auto face = [&](u32 a, u32 b, u32 c, u32 provoking) {
            a += at, b += at, c += at, provoking += at;
            if (provoking == b) triangle(b, c, a);
            else if (provoking == c) triangle(c, a, b);
            else triangle(a, b, c);
        };
        switch (prim) {
            case 1: for (u32 i = 0; i < count; ++i) point(i); break;
            case 2: for (u32 i = 0; i + 1 < count; i += 2) segment(i, i + 1); break;
            case 3: case 4:
                // LINE_LOOP closes the strip.
                for (u32 i = 0; i + 1 < count; ++i) segment(i, i + 1);
                if (prim == 3 && count > 2) segment(count - 1, 0);
                break;
            default: NVxx::primitive_faces(prim, count, first, flat, face); break;
        }
    };
    const u32 *const elements = draw.elements.empty() ? nullptr : draw.elements.data();
    const auto faces = [&](u32 at, u32 count, u32 prim) {
        const size_t start = batch.indices.size();
        batch.indices.resize(start + static_cast<size_t>(count) * 3 + 6);
        u32 *out = batch.indices.data() + start;
        u32 *const begin = out;
        const auto id = [&](u32 v) __attribute__((always_inline)) { return base + (elements ? elements[at + v] : at + v); };
        const auto tri = [&](u32 a, u32 b, u32 c) __attribute__((always_inline)) {
            out[0] = id(a);
            out[1] = id(b);
            out[2] = id(c);
            out += 3;
        };
        const auto face = [&](u32 a, u32 b, u32 c, u32 provoking) __attribute__((always_inline)) {
            if (provoking == b) tri(b, c, a);
            else if (provoking == c) tri(c, a, b);
            else tri(a, b, c);
        };
        NVxx::primitive_faces(prim, count, first, flat, face);
        batch.indices.resize(start + static_cast<size_t>(out - begin));
    };
    const bool triangles = draw.prim >= 5 && draw.prim <= 10;
    const auto emit = [&](u32 at, u32 n, u32 prim) {
        if (triangles && gpu_indices && !debug) {
            const u32 made = NVxx::primitive_triangles(prim, n);
            if (!made) return;
            u32 from = ~0u;
            if (elements) {
                if (inputs.elements_at == ~0u) {
                    inputs.elements_at = static_cast<u32>(batch.index_elements.size());
                    batch.index_elements.insert(batch.index_elements.end(), draw.elements.begin(), draw.elements.end());
                }
                from = inputs.elements_at;
            }
            batch.index_records.push_back({batch.index_end, batch.gpu_triangles, prim | (first ? 256u : 0u) | (flat == NVxx::flat_quads::cut ? 512u : flat == NVxx::flat_quads::in_order ? 1024u : 0u), n, at,
                                           base, from, 0});
            if constexpr (check) {
                const size_t src = batch.indices.size();
                faces(at, n, prim);
                batch.expected.resize(batch.index_end + static_cast<size_t>(made) * 3);
                std::copy(batch.indices.begin() + src, batch.indices.end(), batch.expected.begin() + batch.index_end);
                batch.indices.resize(src);
            }
            batch.index_end += made * 3;
            batch.gpu_triangles += made;
            return;
        }
        const size_t src = batch.indices.size();
        if (triangles) faces(at, n, prim);
        else assemble(at, n, prim);
        if (const u32 written = static_cast<u32>(batch.indices.size() - src)) {
            batch.index_runs.push_back({batch.index_end, static_cast<u32>(src), written});
            if constexpr (check) {
                batch.expected.resize(batch.index_end + written);
                std::copy(batch.indices.begin() + src, batch.indices.end(), batch.expected.begin() + batch.index_end);
            }
            batch.index_end += written;
        }
    };
    prepared.first_part = static_cast<u32>(batch.parts.size());
    if (draw.parts.empty()) {
        emit(0, count, draw.prim);
    } else for (u32 at = 0; const auto &part : draw.parts) {
        const size_t indices = batch.index_end, segments = batch.segments.size();
        emit(at, part.count, part.prim);
        at += part.count;
        batch.parts.push_back(quads ? static_cast<u32>((batch.segments.size() - segments) * 6) : static_cast<u32>(batch.index_end - indices));
    }
    prepared.part_count = static_cast<u32>(batch.parts.size()) - prepared.first_part;
    if (batch.index_end == first_index && batch.segments.size() == first_segment) return false;

    vertex_state_gpu state{};
    state.slot = draw.slot;
    state.constant_attribute = draw.constant;
    const bool raw = inputs.raw_portion != ~0u;
    if (raw && inputs.input_record == ~0u) {
        inputs.input_record = batch.raw_bytes;
#if defined(NVXX_KEPT_VERTICES)
        if (inputs.raw_span == ~0u) batch.raw_copies.emplace_back(inputs.raw.data(), static_cast<u32>(inputs.raw.size()), batch.raw_bytes);
        else place_raw(inputs, batch.raw_bytes);
#else
        batch.raw_copies.emplace_back(&inputs.raw, batch.raw_bytes);
#endif
        batch.raw_bytes += static_cast<u32>((inputs.raw.size() + 3) & ~static_cast<size_t>(3));
    } else if (inputs.input_record == ~0u) {
        inputs.input_record = static_cast<u32>(batch.inputs.size());
        batch.inputs.insert(batch.inputs.end(), inputs.vertices.begin(), inputs.vertices.begin() + static_cast<size_t>(records) * draw.stride);
    }
    const u32 first_record = inputs.input_record;

    static_assert(sizeof(NVxx::graphics::constant_block) == 192 * sizeof(batch.constants[0]));
    const u32 constants = share(batch.constants, batch.constants_at, draw.constants.get(), 192);
    const bool runs_program = draw.execution_mode != 0;
    state.control = {runs_program ? 1u : 0u, 0, constants, 0};
    state.record = {first_record, draw.stride, 0, 0};
    for (u32 i = 0; i < 8; ++i) state.point_params[i] = std::bit_cast<f32>(draw.raster.point_params[i]);
    state.point = {draw.raster.point_params_enable ? 1u : 0u, 0, 0, 0};
    prepared.first_index = quads ? static_cast<u32>(first_segment * 6) : static_cast<u32>(first_index);
    prepared.index_count = quads ? static_cast<u32>((batch.segments.size() - first_segment) * 6) : static_cast<u32>(batch.index_end - first_index);
    prepared.vertex_state = static_cast<u32>(batch.states.size());
    prepared.vertex_base = batch.vertices;
    const setup_key key{runs_program ? draw.program.get() : nullptr, draw.fixed_function.get(), runs_program ? draw.prog_start : 0};
    if (const auto found = batch.setups.find(key); found != batch.setups.end()) add_vertices(draw, prepared, state, found->second);
    else add_odd_vertices(draw, prepared, state, key);
    return true;
}

inline void NVxx_renderer::add_vertices(const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared, vertex_state_gpu &state,
                                        const vertex_setup &setup) {
    const auto &inputs = draw.input_provider ? *draw.input_provider : draw;
    state.control[1] = setup.program;
    state.control[3] = setup.fixed;
    state.record[3] = setup.instructions;
    auto &group = *setup.group;
    if (inputs.raw_portion == ~0u) {
        batch.states.push_back(state);
        for (u32 first = 0; first < draw.records; first += 64)
            group.push_back({prepared.vertex_state, first, std::min(draw.records - first, 64u), batch.vertices + first});
    } else {
        for (u32 p = inputs.raw_portion; p < inputs.raw_portion + inputs.raw_portions; ++p) {
            const NVxx::raw_portion &portion = batch.raw.portions[p];
            vertex_state_gpu &part = batch.states.emplace_back(state);
            part.record[0] = batch.raw_inputs;
            part.raw = {inputs.input_record + portion.bytes_at, portion.map, portion.vertex_first, 0};
            for (u32 a = 0; a < 16; ++a) {
                part.raw_at[a] = (*portion.at)[a];
                part.raw_format[a] = inputs.raw_format[a];
            }
            const u32 part_state = static_cast<u32>(batch.states.size() - 1);
            batch.raw_states.push_back(part_state);
            for (u32 first = 0; first < portion.records; first += 64) {
                const u32 n = std::min(portion.records - first, 64u);
                group.push_back({part_state, first, n, batch.vertices + portion.first_record + first});
                batch.decode_chunks.push_back({part_state, first, n, batch.raw_inputs + first * draw.stride});
            }
            batch.raw_inputs += portion.records * draw.stride;
        }
    }
    batch.vertices += draw.records;
}

// A draw with a setup new to the batch, or that wants more of it than its vertices.
void NVxx_renderer::add_odd_vertices(const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared, vertex_state_gpu &state,
                                     const setup_key &key) {
    auto found = batch.odd_setups.find(key);
    if (found == batch.odd_setups.end()) {
        const odd_setup made = make_setup(draw, key);
        if (!made.odd()) return add_vertices(draw, prepared, state, batch.setups.emplace(key, made).first->second);
        found = batch.odd_setups.emplace(key, made).first;
    }
    const odd_setup &odd = found->second;
    vertex_setup setup = odd;
    if (odd.carries_fog) setup.fixed = fixed_with_fog(*draw.fixed_function, odd.fixed);
    if (odd.hides_specular) {
        state.slot[4] = -1;
        state.constant_attribute[4] = {0, 0, 0, 1};
    }
    add_vertices(draw, prepared, state, setup);
    if (odd.two_side && prepared.assembly == topology::triangles && shows_back(draw)) add_back_faces(draw, prepared, odd.specular);
}

NVxx_renderer::odd_setup NVxx_renderer::make_setup(const NVxx::graphics::draw_capture_t &draw, const setup_key &key) {
    const NVxx::fixed_function_state &fixed = *draw.fixed_function;
    odd_setup setup;
    // The fixed-function state: the whole stage without a program, and the fog unit with one.
    const auto [found, added] = batch.fixed_at.try_emplace(key.fixed, static_cast<u32>(batch.fixed.size()));
    if (added) batch.fixed.push_back(fixed_to_gpu(fixed));
    setup.fixed = found->second;
    setup.two_side = fixed.two_side;
    setup.specular = !fixed.specular ? specular_kind::black : fixed.light_model & 0x20000 ? specular_kind::kept : specular_kind::opaque;
    if (!key.program) {
        // Black: the fog or a tracked material may take the vertex's color still. Else it is all the specular color
        // there is unlit, and lit gives it its alpha.
        const bool reads = (fixed.fog_enable && fixed.fog_coord == 0) || (fixed.lighting && (fixed.color_material >> 1 & ~fixed.color_material & 0x55));
        const bool general = setup.specular == specular_kind::black ? reads : (setup.specular == specular_kind::opaque) != fixed.lighting;
        setup.hides_specular = setup.specular == specular_kind::black && !general;
        setup.group = general ? &batch.general_chunks : &batch.grouping[{~0u, 0}];
        return setup;
    }
    // On a console the colors that leave a program are then the lighting's, not oD0 and oD1.
    if (fixed.lighting) report_unmodelled("NVxx renderer", "lighting of a vertex program's vertices (LIGHTING_ENABLE)");
    auto [known, fresh] = batch.program_at.try_emplace({key.program, key.start | static_cast<u32>(setup.specular) << 8});
    if (fresh) known->second = decode_program(*draw.program, key.start, setup.specular);
    const vertex_program &program = known->second;
    setup.program = program.first;
    setup.instructions = program.count;
    setup.group = &batch.grouping[{program.first, program.count}];
    if (fresh && program.writes_fog) batch.fog_groups.push_back(setup.group);
    setup.carries_fog = fixed.fog_enable && !program.writes_fog;
    return setup;
}

// The draw's vertices again with back colours, after its own.
void NVxx_renderer::add_back_faces(const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared, specular_kind specular) {
    const auto &inputs = draw.input_provider ? *draw.input_provider : draw;
    const vertex_state_gpu front = batch.states[prepared.vertex_state];
    const bool raw = inputs.raw_portion != ~0u, runs_program = draw.execution_mode != 0;
    std::pair<u32, u32> program{};
    u32 fixed = front.control[3];
    if (runs_program) {
        program = back_program({front.control[1], front.record[3]}, specular);
    } else {
        const auto [found, added] = batch.fixed_back_at.try_emplace(draw.fixed_function.get(), static_cast<u32>(batch.fixed.size()));
        if (added) batch.fixed.push_back(fixed_to_gpu(*draw.fixed_function, true));
        fixed = found->second;
    }
    auto &group = runs_program ? batch.grouping[program] : batch.general_chunks;
    const auto add = [&](u32 of, u32 records, u32 to) {
        vertex_state_gpu state = batch.states[of];
        state.control[1] = program.first;
        state.control[3] = fixed;
        const u32 at = static_cast<u32>(batch.states.size());
        batch.states.push_back(state);
        if (raw) batch.raw_states.push_back(at);
        for (u32 first = 0; first < records; first += 64) group.push_back({at, first, std::min(records - first, 64u), to + first});
    };
    if (!raw) add(prepared.vertex_state, draw.records, batch.vertices);
    else
        for (u32 p = 0; p < inputs.raw_portions; ++p) {
            const NVxx::raw_portion &portion = batch.raw.portions[inputs.raw_portion + p];
            add(prepared.vertex_state + p, portion.records, batch.vertices + portion.first_record);
        }
    prepared.alone = true;
    prepared.back_records = draw.records;
    batch.vertices += draw.records;
}

// The state with the fog factor that oFog, as the programs before left it, gives every vertex.
u32 NVxx_renderer::fixed_with_fog(const NVxx::fixed_function_state &state, u32 fixed) {
    const f32 fog = carried_fog();
    if (fog == 0.f) return fixed;
    const auto [found, added] = batch.fixed_carrying.try_emplace({&state, std::bit_cast<u32>(fog)}, static_cast<u32>(batch.fixed.size()));
    if (added) {
        batch.carried[found->second] = fog;
        fixed_state_gpu &out = batch.fixed.emplace_back(fixed_to_gpu(state));
        out.fog[0] = 0x2601; // linear: the term is the first coefficient less 1
        out.fog_coefficients = {NVxx::fog_term(state, fog) + 1.f, 0, 0, 1};
    }
    return found->second;
}

// The last draw so far whose program writes oFog, the last its groups' chunks are of.
void NVxx_renderer::find_fog_writer() {
    u32 state = 0;
    for (const auto *group : batch.fog_groups)
        if (!group->empty()) state = std::max(state, group->back()[0] + 1);
    if (state <= batch.fog_seen) return;
    batch.fog_seen = state;
    const auto after = std::ranges::upper_bound(prepared_draws, state - 1, {}, &prepared_draw::vertex_state);
    const NVxx::graphics::draw_capture_t &draw = *std::prev(after)->command;
    const u32 record = draw.record(draw.count - 1);
    pending_fog.program = draw.program;
    pending_fog.start = draw.prog_start;
    pending_fog.constants = draw.constants;
    batch_attributes(draw, record, pending_fog.attributes);
}

f32 NVxx_renderer::carried_fog() {
    find_fog_writer();
    if (!pending_fog.program) return fog_carry;
    NVxx::VSH::core vsh{};
    for (u32 i = 0; i < 192; ++i)
        for (u32 component = 0; component < 4; ++component)
            std::memcpy(&vsh.c[i][component], &(*pending_fog.constants)[i * 4 + component], 4);
    vsh.v = pending_fog.attributes;
    for (auto &value : vsh.o) value = {0, 0, 0, 1};
    vsh.run(*pending_fog.program, pending_fog.start);
    set_fog_carry(std::isfinite(vsh.o[5][0]) ? vsh.o[5][0] : 0.f);
    return fog_carry;
}

void NVxx_renderer::set_fog_carry(f32 fog) {
    fog_carry = fog;
    pending_fog.program.reset();
    pending_fog.constants.reset();
}

template bool NVxx_renderer::prepare_vertices<false, false>(const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared);
template bool NVxx_renderer::prepare_vertices<false, true>(const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared);
template bool NVxx_renderer::prepare_vertices<true, false>(const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared);
template bool NVxx_renderer::prepare_vertices<true, true>(const NVxx::graphics::draw_capture_t &draw, prepared_draw &prepared);

#if defined(NVXX_KEPT_VERTICES)
void NVxx_renderer::place_raw(const NVxx::graphics::draw_capture_t &inputs, u32 at) {
    const NVxx::graphics::raw_span span = raw_table->spans[inputs.raw_span];
    const NVxx::graphics::raw_run *const runs = raw_table->runs.data() + span.first;
    u32 covered = 0;
    for (u32 r = 0; r < span.count; ++r) {
        const auto &run = runs[r];
        if (static_cast<size_t>(covered) + run.bytes > inputs.raw.size()) break;
        const u8 *const bytes = inputs.raw.data() + covered;
        u32 kept = 0;
        if (run.block && keep_raw(run.block, bytes, run.bytes, kept)) batch.raw_regions.push_back({kept, at + covered, run.bytes});
        else batch.raw_copies.emplace_back(bytes, run.bytes, at + covered);
        covered += run.bytes;
    }
    if (covered < inputs.raw.size())
        batch.raw_copies.emplace_back(inputs.raw.data() + covered, static_cast<u32>(inputs.raw.size() - covered), at + covered);
}

bool NVxx_renderer::keep_raw(u64 id, const u8 *bytes, u32 size, u32 &offset) {
    const u64 behind = renders_in_flight <= 1 || timing_pool || vertex_check || index_check ? 1 : renders_in_flight;
    const auto place = [&] {
        const u32 placed = raw_ring.place(id, size, raw_serial, behind);
        if (placed == NVxx::kept_ring::none) return false;
        std::memcpy(static_cast<u8 *>(raw_arena.map) + placed, bytes, size);
        vmaFlushAllocation(allocator, static_cast<VmaAllocation>(raw_arena.allocation), placed, size);
        offset = placed;
        return true;
    };
    if (const u32 kept = raw_ring.hit(id, raw_serial); kept != NVxx::kept_ring::none) {
        if (!coherence::source_check::verify || !std::memcmp(static_cast<const u8 *>(raw_arena.map) + kept, bytes, size)) {
            offset = kept;
            if (raw_ring.overrun_soon(kept)) place();
            return true;
        }
        ++coherence::source_check::count.missed;
        std::fprintf(stderr, "[nvxx] write log missed a write: kept vertices, %u bytes\n", size);
        raw_ring.forget(id);
    }
    if (!gather_pipeline ||
        (!raw_arena.buffer && !ensure_buffer(raw_arena, raw_ring.capacity() + sizeof(u32), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) ||
        !raw_arena.map)
        return false;
    return place();
}

void NVxx_renderer::gather_kept_raw(VkCommandBuffer command, VkDescriptorSet vertex_set) {
    if (batch.raw_regions.empty()) return;
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, gather_pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, transform_layout, 1, 1, &vertex_set, 0, nullptr);
    constexpr u32 most = 65535; // a dispatch's workgroups
    const u32 regions = static_cast<u32>(batch.raw_regions.size());
    for (u32 done = 0; done < regions; done += most) {
        const u32 first = batch.first_region + done;
        vkCmdPushConstants(command, transform_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof first, &first);
        vkCmdDispatch(command, std::min(regions - done, most), 1, 1);
    }
    VkBufferMemoryBarrier gathered{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    gathered.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    gathered.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    gathered.srcQueueFamilyIndex = gathered.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    gathered.buffer = vertex_raw.buffer;
    gathered.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 0, nullptr, 1,
                         &gathered, 0, nullptr);
}
#endif

VkDescriptorSet NVxx_renderer::upload_vertices() {
    const auto upload = [&](host_buffer &buffer, const void *data, size_t bytes, VkBufferUsageFlags usage) {
        if (!ensure_buffer(buffer, std::max<size_t>(bytes, 16), usage)) return false;
        if (bytes) {
            std::memcpy(buffer.map, data, bytes);
            vmaFlushAllocation(allocator, static_cast<VmaAllocation>(buffer.allocation), 0, bytes);
        }
        return true;
    };
    constexpr VkBufferUsageFlags storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    const auto upload_indices = [&] {
        if (index_check) {
            compare_indices();
            index_expected = std::move(batch.expected);
            batch.expected.clear();
        }
        if (!ensure_buffer(index_buffer, std::max<size_t>(static_cast<size_t>(batch.index_end) * sizeof(u32), 16),
                           VK_BUFFER_USAGE_INDEX_BUFFER_BIT | storage))
            return false;
        for (const auto &run : batch.index_runs)
            std::memcpy(static_cast<u32 *>(index_buffer.map) + run.at, batch.indices.data() + run.from, static_cast<size_t>(run.count) * 4);
        if (batch.index_end)
            vmaFlushAllocation(allocator, static_cast<VmaAllocation>(index_buffer.allocation), 0,
                               static_cast<size_t>(batch.index_end) * sizeof(u32));
        return true;
    };
    const auto upload_raw = [&] {
        if (!ensure_buffer(vertex_raw, std::max<size_t>(batch.raw_bytes, 16), raw_usage))
            return false;
#if defined(NVXX_KEPT_VERTICES)
        for (const auto &[bytes, size, at] : batch.raw_copies) std::memcpy(static_cast<u8 *>(vertex_raw.map) + at, bytes, size);
#else
        for (const auto &[bytes, at] : batch.raw_copies)
            std::memcpy(static_cast<u8 *>(vertex_raw.map) + at, bytes->data(), bytes->size());
#endif
        if (batch.raw_bytes)
            vmaFlushAllocation(allocator, static_cast<VmaAllocation>(vertex_raw.allocation), 0, batch.raw_bytes);
        return true;
    };
    // Dispatches on one encoder run in turn.
    constexpr u32 specialized_workgroups = 16;
    batch.chunks.clear();
    batch.dispatches.clear();
    std::vector<std::pair<VkPipeline, const std::vector<std::array<u32, 4>> *>> specialized_groups;
    std::vector<std::array<u32, 4>> &workgroups = batch.workgroups;
    workgroups.clear();
    const auto pack = [&](u32 first, u32 count) {
        for (u32 chunk = first, end = first + count; chunk < end;) {
            u32 lanes = 0, taken = 0;
            while (chunk + taken < end && lanes + batch.chunks[chunk + taken][2] <= 64)
                lanes += batch.chunks[chunk + taken++][2];
            workgroups.push_back({chunk, taken, 0, 0});
            chunk += taken;
        }
    };
    for (const auto &[program, chunks] : batch.grouping) {
        if (program.first != ~0u && chunks.size() >= specialized_workgroups)
            if (const VkPipeline pipeline = specialized_transform(transform_words(program))) {
                specialized_groups.emplace_back(pipeline, &chunks);
                continue;
            }
        const u32 first = static_cast<u32>(batch.chunks.size());
        batch.chunks.insert(batch.chunks.end(), chunks.begin(), chunks.end());
        pack(first, static_cast<u32>(chunks.size()));
    }
    if (!workgroups.empty()) batch.dispatches.push_back({transform_pipeline, 0, static_cast<u32>(workgroups.size())});
    if (!batch.general_chunks.empty()) specialized_groups.emplace_back(general_transform(), &batch.general_chunks);
    for (const auto &[pipeline, chunks] : specialized_groups) {
        const u32 first = static_cast<u32>(batch.chunks.size()), before = static_cast<u32>(workgroups.size());
        batch.chunks.insert(batch.chunks.end(), chunks->begin(), chunks->end());
        pack(first, static_cast<u32>(chunks->size()));
        batch.dispatches.push_back({pipeline, before, static_cast<u32>(workgroups.size()) - before});
    }
    for (auto &dispatch : batch.dispatches) dispatch.first += static_cast<u32>(batch.chunks.size());
    batch.chunks.insert(batch.chunks.end(), workgroups.begin(), workgroups.end());
    const u32 cpu_records = static_cast<u32>(batch.inputs.size());
    for (const u32 index : batch.raw_states) batch.states[index].record[0] += cpu_records;
    for (auto &chunk : batch.decode_chunks) chunk[3] += cpu_records;
    batch.decode_count = static_cast<u32>(batch.decode_chunks.size());
#if defined(NVXX_KEPT_VERTICES)
    batch.first_region = batch.decode_count;
    for (const VkBufferCopy &region : batch.raw_regions)
        batch.decode_chunks.push_back({static_cast<u32>(region.srcOffset), static_cast<u32>(region.dstOffset),
                                       static_cast<u32>(region.size), 0u});
#endif
    if (!ensure_buffer(vertex_inputs, std::max<size_t>((static_cast<size_t>(cpu_records) + batch.raw_inputs) * 16, 16), storage) ||
        !upload(vertex_inputs, batch.inputs.data(), batch.inputs.size() * sizeof(batch.inputs[0]), storage) ||
        !upload(decode_chunk_buffer, batch.decode_chunks.data(), batch.decode_chunks.size() * sizeof(batch.decode_chunks[0]),
                storage) ||
        !upload(vertex_states, batch.states.data(), batch.states.size() * sizeof(vertex_state_gpu), storage) ||
        !upload(vertex_programs, batch.programs.data(), batch.programs.size() * sizeof(batch.programs[0]), storage) ||
        !upload(vertex_constants, batch.constants.data(), batch.constants.size() * sizeof(batch.constants[0]), storage) ||
        !upload(fixed_states, batch.fixed.data(), batch.fixed.size() * sizeof(fixed_state_gpu), storage) ||
        !upload(vertex_chunks, batch.chunks.data(), batch.chunks.size() * sizeof(batch.chunks[0]), storage) ||
        !upload(segment_buffer, batch.segments.data(), batch.segments.size() * sizeof(batch.segments[0]), storage) ||
        !upload_indices() ||
        !upload(index_record_buffer, batch.index_records.data(), batch.index_records.size() * sizeof(batch.index_records[0]),
                storage) ||
        !upload(index_element_buffer, batch.index_elements.data(), batch.index_elements.size() * sizeof(u32), storage) ||
        !upload(vertex_of, batch.raw.vertex_of.data(), batch.raw.vertex_of.size() * sizeof(u32), storage) ||
        !upload_raw() ||
        !ensure_buffer(transformed, std::max<size_t>(static_cast<size_t>(batch.vertices) * vertex_outputs * 16, 16), storage, vertex_check,
                       !vertex_check))
        return VK_NULL_HANDLE;
    vkResetDescriptorPool(ctx->device, vertex_pool, 0);
    VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocation.descriptorPool = vertex_pool;
    allocation.descriptorSetCount = 1;
    allocation.pSetLayouts = &vertex_layout;
    VkDescriptorSet set{};
    if (vkAllocateDescriptorSets(ctx->device, &allocation, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    const std::array<VkBuffer, vertex_set_buffers> buffers{vertex_inputs.buffer, vertex_states.buffer, vertex_programs.buffer,
                                           vertex_constants.buffer, fixed_states.buffer, vertex_chunks.buffer,
                                           transformed.buffer, segment_buffer.buffer,
                                           vertex_raw.buffer, vertex_of.buffer, index_record_buffer.buffer,
                                           index_element_buffer.buffer, index_buffer.buffer, decode_chunk_buffer.buffer
#if defined(NVXX_KEPT_VERTICES)
                                           , raw_arena.buffer ? raw_arena.buffer : vertex_raw.buffer
#endif
                                           };
    std::array<VkDescriptorBufferInfo, vertex_set_buffers> infos{};
    std::array<VkWriteDescriptorSet, vertex_set_buffers> writes{};
    for (u32 i = 0; i < buffers.size(); ++i) {
        infos[i] = {buffers[i], 0, VK_WHOLE_SIZE};
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(ctx->device, static_cast<u32>(writes.size()), writes.data(), 0, nullptr);
    return set;
}

void NVxx_renderer::transform_vertices(VkCommandBuffer command, VkDescriptorSet vertex_set) {
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, transform_layout, 1, 1, &vertex_set, 0, nullptr);
    for (const auto &dispatch : batch.dispatches) {
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, dispatch.pipeline);
        vkCmdPushConstants(command, transform_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof dispatch.first, &dispatch.first);
        vkCmdDispatch(command, dispatch.count, 1, 1);
    }
    VkBufferMemoryBarrier written{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    written.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    written.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | (vertex_check ? VK_ACCESS_HOST_READ_BIT : 0);
    written.srcQueueFamilyIndex = written.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    written.buffer = transformed.buffer;
    written.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | (vertex_check ? VK_PIPELINE_STAGE_HOST_BIT : 0), 0, 0,
                         nullptr, 1, &written, 0, nullptr);
}

void NVxx_renderer::decode_raw(VkCommandBuffer command, VkDescriptorSet vertex_set) {
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, raw_pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, transform_layout, 1, 1, &vertex_set, 0, nullptr);
    constexpr u32 most = 65535; // a dispatch's workgroups
    const u32 chunks = batch.decode_count;
    for (u32 first = 0; first < chunks; first += most) {
        vkCmdPushConstants(command, transform_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof first, &first);
        vkCmdDispatch(command, std::min(chunks - first, most), 1, 1);
    }
    VkMemoryBarrier written{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    written.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    written.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &written,
                         0, nullptr, 0, nullptr);
}

void NVxx_renderer::assemble_indices(VkCommandBuffer command, VkDescriptorSet vertex_set) {
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, index_pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, index_layout, 1, 1, &vertex_set, 0, nullptr);
    constexpr u32 most = 65535u * 64u; // a dispatch's workgroups
    for (u32 first = 0; first < batch.gpu_triangles; first += most) {
        const u32 push[3] = {first, batch.gpu_triangles, static_cast<u32>(batch.index_records.size())};
        vkCmdPushConstants(command, index_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, push);
        vkCmdDispatch(command, (std::min(batch.gpu_triangles - first, most) + 63) / 64, 1, 1);
    }
    VkBufferMemoryBarrier written{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    written.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    // A cylinder-wrapped draw's vertex stage reads them too (nvxx.vert NVXX_CYLINDER_WRAP).
    written.dstAccessMask = VK_ACCESS_INDEX_READ_BIT | (batch.wraps ? VK_ACCESS_SHADER_READ_BIT : 0) |
                            (index_check ? VK_ACCESS_HOST_READ_BIT : 0);
    written.srcQueueFamilyIndex = written.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    written.buffer = index_buffer.buffer;
    written.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | (batch.wraps ? VK_PIPELINE_STAGE_VERTEX_SHADER_BIT : 0) |
                             (index_check ? VK_PIPELINE_STAGE_HOST_BIT : 0), 0, 0, nullptr, 1,
                         &written, 0, nullptr);
}

void NVxx_renderer::compare_indices() {
    if (index_expected.empty() || !index_buffer.map) return;
    vmaInvalidateAllocation(allocator, static_cast<VmaAllocation>(index_buffer.allocation), 0, VK_WHOLE_SIZE);
    const u32 *gpu = static_cast<const u32 *>(index_buffer.map);
    const size_t n = std::min(index_expected.size(), index_buffer.capacity / sizeof(u32));
    u64 differ = 0;
    for (size_t i = 0; i < n; ++i)
        if (gpu[i] != index_expected[i]) {
            if (index_mismatches + differ < 8)
                std::fprintf(stderr, "\n[index-check] render %llu index %zu: cpu %u gpu %u", static_cast<unsigned long long>(render_generation),
                             i, index_expected[i], gpu[i]);
            ++differ;
        }
    index_checked += n;
    index_mismatches += differ;
    index_expected.clear();
}

void NVxx_renderer::compare_vertices(const std::vector<prepared_draw> &draws) {
    vmaInvalidateAllocation(allocator, static_cast<VmaAllocation>(transformed.allocation), 0, VK_WHOLE_SIZE);
    const auto *gpu = static_cast<const std::array<f32, 4> *>(transformed.map);
    static const char *const names[8] = {"position", "diffuse", "specular", "fog", "tex0", "tex1", "tex2", "tex3"};
    u64 mismatches = 0, vertices = 0, programs = 0;
    u32 reported = 0;
    std::array<f32, 8> largest{};
    f32 worst_relative = 0;
    u32 worst_draw = 0, worst_vertex = 0, worst_component = 0;
    f32 worst_cpu = 0, worst_gpu = 0;
    for (u32 d = 0; d < draws.size(); ++d) {
        const NVxx::graphics::draw_capture_t &command = *draws[d].command;
        programs += command.execution_mode != 0;
        const auto carried = batch.carried.find(batch.states[draws[d].vertex_state].control[3]);
        const f32 fog = carried != batch.carried.end() ? carried->second : 0.f;
        for (u32 i = 0, out = draws[d].vertex_base * vertex_outputs; i < command.records + draws[d].back_records;
             ++i, out += vertex_outputs) {
            const bool back = i >= command.records;
            const vertex cpu = transform_vertex(command, back ? i - command.records : i, fog, back);
            const std::array<f32, 4> *expected[8] = {&cpu.position, &cpu.diffuse, &cpu.specular, &cpu.fog,
                                                       &cpu.tex[0], &cpu.tex[1], &cpu.tex[2], &cpu.tex[3]};
            ++vertices;
            bool differs = false;
            for (u32 o = 0; o < 8 && !differs; ++o)
                for (u32 c = 0; c < 4; ++c) {
                    const f32 a = (*expected[o])[c], b = gpu[out + o][c];
                    if (std::isfinite(a) && std::isfinite(b)) {
                        largest[o] = std::max(largest[o], std::fabs(a - b));
                        const f32 relative = std::fabs(a - b) / std::max(std::fabs(a), 1.0f);
                        if (o == 0 && relative > worst_relative) {
                            worst_relative = relative;
                            worst_draw = d, worst_vertex = i, worst_component = c, worst_cpu = a, worst_gpu = b;
                        }
                    }
                    const bool same = (std::isnan(a) && std::isnan(b)) || a == b ||
                                      std::fabs(a - b) <= 1e-4f + 1e-5f * std::max(std::fabs(a), std::fabs(b));
                    if (same) continue;
                    differs = true;
                    if (reported++ < 4)
                        std::fprintf(stderr, "\nvertex check: render %llu draw %u (%s) vertex %u %s.%c cpu %.9g gpu %.9g",
                                     static_cast<unsigned long long>(render_generation), d,
                                     command.execution_mode ? "program" : "fixed function", i, names[o],
                                     "xyzw"[c], a, b);
                    break;
                }
            mismatches += differs;
        }
    }
    ++checked_renders;
    checked_vertices += vertices;
    check_mismatches += mismatches;
    if (mismatches || checked_renders == 1 || (checked_renders & 63) == 0)
        std::fprintf(stderr, "\nvertex check: %llu renders, %llu vertices, %llu differ (this render: %zu draws, %llu "
                     "with programs, %llu of %llu vertices differ; largest |cpu-gpu| position %g diffuse %g specular %g "
                     "fog %g tex %g %g %g %g)",
                     static_cast<unsigned long long>(checked_renders), static_cast<unsigned long long>(checked_vertices),
                     static_cast<unsigned long long>(check_mismatches), draws.size(), static_cast<unsigned long long>(programs),
                     static_cast<unsigned long long>(mismatches), static_cast<unsigned long long>(vertices), largest[0], largest[1],
                     largest[2], largest[3], largest[4], largest[5], largest[6], largest[7]);
    if (worst_relative > 0 && (mismatches || checked_renders == 1 || (checked_renders & 63) == 0))
        std::fprintf(stderr, "\nvertex check: largest relative position difference %g: draw %u (%s) vertex %u "
                     "position.%c cpu %.9g gpu %.9g", worst_relative, worst_draw,
                     draws[worst_draw].command->execution_mode ? "program" : "fixed function", worst_vertex,
                     "xyzw"[worst_component], worst_cpu, worst_gpu);
}
#endif
