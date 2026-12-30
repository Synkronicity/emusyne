#include "fixed_function.h"

#include <bit>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>

namespace NVxx {
namespace {
using vec3 = std::array<f32, 3>;
using vec4 = std::array<f32, 4>;

f32 as_float(u32 bits) {
    f32 value;
    std::memcpy(&value, &bits, 4);
    return value;
}

vec4 constant_row(const std::array<u32, 192 * 4> &constants, u32 row) {
    return {as_float(constants[row * 4]), as_float(constants[row * 4 + 1]),
            as_float(constants[row * 4 + 2]), as_float(constants[row * 4 + 3])};
}

f32 dot3(const vec3 &a, const vec3 &b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
f32 dot4(const vec4 &a, const vec4 &b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]; }
vec3 xyz(const vec4 &v) { return {v[0], v[1], v[2]}; }

vec3 normalized(const vec3 &v) {
    const f32 length = std::sqrt(dot3(v, v));
    return length > 0.0f ? vec3{v[0] / length, v[1] / length, v[2] / length} : v;
}

vec3 add(const vec3 &a, const vec3 &b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
vec3 scaled(const vec3 &a, f32 s) { return {a[0] * s, a[1] * s, a[2] * s}; }
vec3 modulated(const vec3 &a, const vec3 &b) { return {a[0] * b[0], a[1] * b[1], a[2] * b[2]}; }

vec4 transform(const std::array<vec4, 4> &rows, const vec4 &v) {
    return {dot4(rows[0], v), dot4(rows[1], v), dot4(rows[2], v), dot4(rows[3], v)};
}

// What divides by nothing in the lighting unit stops here instead of at infinity: two such factors still have a product.
constexpr f32 lighting_most = 0x1p62f;

// The shininess and spot falloff reach the hardware as curves of three coefficients: (x + k0) / (k1 x + k2), none below 0,
// measured on a console (18 curves of 129 points each, the ones no driver sends too). Direct3D fits a power with them.
f32 curve(const f32 *k, f32 x) {
    const f32 above = x + k[0], of = above / (k[1] * x + k[2]);
    return above <= 0.0f || of < 0.0f ? 0.0f : std::min(of, lighting_most);
}

enum : u32 { texgen_eye_linear = 0x2400, texgen_object_linear = 0x2401, texgen_sphere_map = 0x2402,
             texgen_normal_map = 0x8511, texgen_reflection_map = 0x8512 };
enum : u32 { fog_exp = 0x800, fog_exp2 = 0x801, fog_exp_abs = 0x802, fog_exp2_abs = 0x803,
             fog_linear_abs = 0x804, fog_linear = 0x2601 };
}

bool apply_fixed_function(fixed_function_state &state, u32 method, u32 parameter) {
    static std::array<u32, 192 * 4> constants;
    bool written = false;
    return apply_fixed_function(state, method, parameter, {constants, written});
}

bool apply_fixed_function(fixed_function_state &state, u32 method, u32 parameter, transform_context context) {
    const f32 value = as_float(parameter);
    const auto in_range = [&](u32 first, u32 count) { return method >= first && method < first + count * 4; };
    const auto slot = [&](u32 first) { return (method - first) / 4; };
    const auto put = [&](u32 row, u32 column) {
        context.constants[row * 4 + column] = parameter;
        context.written = true;
    };
    if (method >= 0x1000 && method < 0x1400) {
        const u32 index = (method - 0x1000) / 0x80;
        auto &light = state.lights[index];
        const u32 at = (method - 0x1000) % 0x80;
        if (at < 0x0c) light.ambient[at / 4] = value;
        else if (at < 0x18) light.diffuse[(at - 0x0c) / 4] = value;
        else if (at < 0x24) light.specular[(at - 0x18) / 4] = value;
        else if (at == 0x24) light.range = value;
        else if (at < 0x34) light.half_vector[(at - 0x28) / 4] = value;
        else if (at < 0x40) light.direction[(at - 0x34) / 4] = value;
        else if (at < 0x4c) light.spot[(at - 0x40) / 4] = value;
        else if (at < 0x5c) {
            light.spot[(at - 0x40) / 4] = value;
            put(48 + index, (at - 0x4c) / 4);
        } else if (at < 0x68) {
            light.position[(at - 0x5c) / 4] = value;
            put(40 + index, (at - 0x5c) / 4);
            if (at == 0x64) put(40 + index, 3);
        }
        else if (at < 0x74) light.attenuation[(at - 0x68) / 4] = value;
        else return false;
        return true;
    }
    if (method >= 0x0c00 && method < 0x0e00) {
        auto &light = state.lights[(method - 0x0c00) / 0x40];
        const u32 at = (method - 0x0c00) % 0x40;
        if (at < 0x0c) light.back_ambient[at / 4] = value;
        else if (at < 0x18) light.back_diffuse[(at - 0x0c) / 4] = value;
        else if (at < 0x24) light.back_specular[(at - 0x18) / 4] = value;
        else return false;
        return true;
    }
    if (in_range(0x03c0, 16)) {
        state.texgen[slot(0x03c0) / 4][slot(0x03c0) % 4] = parameter;
        return true;
    }
    if (in_range(0x0420, 4)) {
        state.texture_matrix_enable[slot(0x0420)] = parameter;
        return true;
    }
    if (in_range(0x06c0, 64)) {
        const u32 at = slot(0x06c0);
        state.texture_matrix[at / 16][at % 16] = value;
        put(68 + 8 * (at / 16) + (at % 16) / 4, at % 4);
        return true;
    }
    if (in_range(0x0840, 64)) {
        const u32 at = slot(0x0840);
        state.texgen_plane[at / 16][(at / 4) % 4][at % 4] = value;
        put(64 + 8 * (at / 16) + (at / 4) % 4, at % 4);
        return true;
    }
    if (in_range(0x03a8, 3)) {
        state.factor[slot(0x03a8)] = value;
        return true;
    }
    if (in_range(0x17b0, 3)) {
        state.back_factor[slot(0x17b0)] = value;
        return true;
    }
    if (in_range(0x0a10, 3)) {
        state.scene[slot(0x0a10)] = value;
        return true;
    }
    if (in_range(0x17a0, 3)) {
        state.back_scene[slot(0x17a0)] = value;
        return true;
    }
    if (in_range(0x09e0, 6)) {
        state.shininess[slot(0x09e0)] = value;
        return true;
    }
    if (in_range(0x1e28, 6)) {
        state.back_shininess[slot(0x1e28)] = value;
        return true;
    }
    if (in_range(0x17e0, 3)) {
        state.eye_direction[slot(0x17e0)] = value;
        return true;
    }
    if (in_range(0x0a50, 4)) {
        state.eye[slot(0x0a50)] = value;
        put(56, slot(0x0a50));
        return true;
    }
    if (in_range(0x09c0, 3)) {
        state.fog_coefficients[slot(0x09c0)] = value;
        return true;
    }
    if (in_range(0x09d0, 4)) {
        state.fog_plane[slot(0x09d0)] = value;
        put(57, slot(0x09d0));
        return true;
    }
    switch (method) {
        case 0x09cc: state.texgen_view = parameter; return true;
        case 0x0294: state.light_model = parameter; return true;
        case 0x0298: state.color_material = parameter; return true;
        case 0x029c: state.fog_mode = parameter; return true;
        case 0x02a0: state.fog_coord = parameter; return true;
        case 0x02a4: state.fog_enable = parameter; return true;
        case 0x02a8: state.fog_color = parameter; return true;
        case 0x0314: state.lighting = parameter != 0; return true;
        case 0x0328:
            if (parameter > 6) return false;
            state.skin_mode = parameter;
            return true;
        case 0x03a4: state.normalize = parameter != 0; return true;
        case 0x03b4: state.alpha = value; return true;
        case 0x03b8: state.specular = parameter != 0; return true;
        case 0x03bc: state.enabled_lights = parameter; return true;
        case 0x17ac: state.back_alpha = value; return true;
        case 0x17c4: state.two_side = parameter != 0; return true;
        default: return false;
    }
}

fog_curve fog_curve_of(u32 fog_mode) {
    switch (fog_mode) {
        case fog_exp: return fog_curve::exp;
        case fog_exp2: case fog_exp2_abs: return fog_curve::exp2;
        case fog_exp_abs: return fog_curve::exp_abs;
        case fog_linear_abs: return fog_curve::linear_abs;
        default: return fog_curve::linear;
    }
}

f32 fog_term(const fixed_function_state &state, f32 distance) {
    const fog_curve curve = fog_curve_of(state.fog_mode);
    const bool linear = curve == fog_curve::linear || curve == fog_curve::linear_abs;
    const f32 k0 = state.fog_coefficients[0], k1 = state.fog_coefficients[1];
    if (!std::isfinite(distance)) {
        // An exponential curve's multiplier of 0 makes 0 of an infinity and of a signaling NaN, not of a quiet one.
        const u32 bits = std::bit_cast<u32>(distance);
        const bool quiet = std::isnan(distance) && (bits & 0x400000);
        if (linear || k1 != 0.0f || quiet) return nonfinite_fog_term(state.fog_mode);
        distance = 0.0f;
    }
    const f32 term = curve == fog_curve::linear_abs ? k1 * distance : k0 + k1 * distance - (linear ? 1.0f : 1.5f);
    return std::fmin(std::fmax(term, -1e20f), 1e20f); // (a NaN coefficient's: all fog)
}

f32 fog_factor(const fixed_function_state &state, f32 term) {
    f32 factor = 0.0f;
    switch (fog_curve_of(state.fog_mode)) {
        case fog_curve::linear: factor = term; break;
        case fog_curve::linear_abs:
            factor = std::fabs(term) > 1e25f ? 1.0f : state.fog_coefficients[0] - 1.0f + std::copysign(std::fabs(term), state.fog_coefficients[1]);
            break;
        case fog_curve::exp: factor = std::exp2(16.0f * term); break;
        case fog_curve::exp2: factor = std::exp2(-32.0f * term * term); break;
        case fog_curve::exp_abs: factor = std::exp2(-16.0f * std::fabs(term)); break;
    }
    return std::fmin(std::fmax(factor, 0.0f), 1.0f);
}

std::array<f32, 4> fog_varying(const fixed_function_state &state, f32 distance) {
    return {static_cast<f32>(state.fog_color & 0xff) / 255.0f, static_cast<f32>((state.fog_color >> 8) & 0xff) / 255.0f,
            static_cast<f32>((state.fog_color >> 16) & 0xff) / 255.0f, state.fog_enable ? fog_term(state, distance) : 1.0f};
}

std::array<f32, 4> fog_register(const fixed_function_state &state, f32 distance) {
    std::array<f32, 4> fog = fog_varying(state, distance);
    if (state.fog_enable) fog[3] = fog_factor(state, fog[3]);
    return fog;
}

f32 nonfinite_fog_term(u32 fog_mode) {
    const fog_curve curve = fog_curve_of(fog_mode);
    return curve == fog_curve::exp2 || curve == fog_curve::exp_abs ? -1e30f : 1e30f;
}

std::array<f32, 4> specular_register(const fixed_function_state &state, const std::array<f32, 4> &specular) {
    if (!state.specular) return {0, 0, 0, 1};
    return {specular[0], specular[1], specular[2], state.light_model & 0x20000 ? specular[3] : 1.0f};
}

fixed_function_state back_side(const fixed_function_state &state) {
    fixed_function_state back = state;
    for (auto &light : back.lights) {
        light.ambient = light.back_ambient;
        light.diffuse = light.back_diffuse;
        light.specular = light.back_specular;
    }
    back.scene = back.back_scene;
    back.factor = back.back_factor;
    back.alpha = back.back_alpha;
    back.shininess = back.back_shininess;
    back.color_material >>= 8;
    return back;
}

fixed_function_vertex run_fixed_function(const fixed_function_state &front,
                                         const std::array<u32, 192 * 4> &constants,
                                         const std::array<std::array<f32, 4>, 16> &attributes, bool back) {
    const std::optional<fixed_function_state> behind = back ? std::optional(back_side(front)) : std::nullopt;
    const fixed_function_state &state = behind ? *behind : front;
    fixed_function_vertex out{};
    const auto rows = [&](u32 first) {
        return std::array<vec4, 4>{constant_row(constants, first), constant_row(constants, first + 1),
                                   constant_row(constants, first + 2), constant_row(constants, first + 3)};
    };
    const vec4 &position = attributes[0];

    // Eye space: a modelview for positions, its inverse's rows for normals. Skinning (SKIN_MODE)
    // blends modelview i (c8 + 8i) and its inverse (c12 + 8i) by the vertex's weights (attribute 1):
    // modes 1-6 blend 2, 2, 3, 3, 4 and 4 matrices, and the odd ones take one weight fewer and make
    // the last up to 1. Without it modelview 0 alone.
    const u32 blended = state.skin_mode ? (state.skin_mode + 3) / 2 : 1;
    const bool sums_to_one = state.skin_mode & 1;
    const vec3 normal_in = xyz(attributes[2]);
    vec4 eye{};
    vec3 normal{};
    f32 remaining = 1.0f;
    for (u32 i = 0; i < blended; ++i) {
        f32 weight = 1.0f;
        if (state.skin_mode) {
            weight = sums_to_one && i == blended - 1 ? remaining : attributes[1][i];
            remaining -= weight;
        }
        const vec4 part = transform(rows(8 + 8 * i), position);
        const std::array<vec4, 4> inverse = rows(12 + 8 * i);
        for (u32 c = 0; c < 4; ++c) eye[c] += part[c] * weight;
        normal = add(normal, scaled(vec3{dot3(xyz(inverse[0]), normal_in), dot3(xyz(inverse[1]), normal_in),
                                         dot3(xyz(inverse[2]), normal_in)}, weight));
    }
    const vec3 eye3 = eye[3] != 0.0f ? scaled(xyz(eye), 1.0f / eye[3]) : xyz(eye);
    if (state.normalize) normal = normalized(normal);

    // The composite matrix carries the viewport scale; the offset follows the perspective divide. A
    // skinned vertex's composite takes the blended eye-space position (the driver leaves the
    // modelview out of it).
    const vec4 clip = transform(rows(0), state.skin_mode ? eye : position);
    const vec4 offset = constant_row(constants, 59);
    const f32 w = std::fabs(clip[3]) > 1e-20f ? clip[3] : std::copysign(1e-20f, clip[3] == 0.0f ? 1.0f : clip[3]);
    out.position = {clip[0] / w + offset[0], clip[1] / w + offset[1], clip[2] / w + offset[2], w};
    const bool local_viewer = state.light_model & 0x10000;
    const vec3 viewer = state.eye[3] != 0.0f ? scaled(xyz(state.eye), 1.0f / state.eye[3]) : vec3{};
    const vec3 to_viewer = local_viewer ? normalized(add(viewer, scaled(eye3, -1.0f))) : state.eye_direction;

    const vec4 &vertex_diffuse = attributes[back ? 7 : 3], &vertex_specular = attributes[back ? 8 : 4];
    const vec3 facing = back ? scaled(normal, -1.0f) : normal;
    if (!state.lighting) {
        // Unlit back faces are black, whatever back colours the vertex has.
        out.diffuse = back ? vec4{0, 0, 0, 1} : vertex_diffuse;
        out.specular = back ? vec4{0, 0, 0, 1} : vertex_specular;
    } else {
        // COLOR_MATERIAL selects a vertex colour in place of each material colour; the driver
        // then leaves that material out of the products it loaded.
        const auto tracked = [&](u32 shift) -> const vec4 * {
            switch ((state.color_material >> shift) & 3) {
                case 1: return &vertex_diffuse;
                case 2: return &vertex_specular;
                default: return nullptr;
            }
        };
        const vec4 *emission = tracked(0), *ambient = tracked(2), *diffuse = tracked(4), *specular = tracked(6);
        const auto times = [](const vec3 &colour, const vec4 *vertex) {
            return vertex ? modulated(colour, xyz(*vertex)) : colour;
        };
        // An emission that tracks a vertex colour while the ambient tracks one too is that colour itself, in place of the
        // scene's (the factor scales the ambient's): the console's pictures of nxdk_pgraph_tests' Material_color_source.
        vec3 primary = ambient && emission ? xyz(*emission) : state.scene, secondary{};
        if (const vec4 *vertex = ambient ? ambient : emission)
            primary = add(primary, modulated(state.factor, xyz(*vertex)));
        for (u32 i = 0; i < 8; ++i) {
            const u32 type = (state.enabled_lights >> (i * 2)) & 3;
            if (!type) continue;
            const auto &light = state.lights[i];
            vec3 to_light, half;
            f32 attenuation = 1.0f;
            if (type == 1) {
                to_light = normalized(light.direction);
                half = local_viewer ? normalized(add(to_light, to_viewer)) : light.half_vector;
            } else {
                const vec3 delta = add(light.position, scaled(eye3, -1.0f));
                const f32 distance = std::sqrt(dot3(delta, delta));
                if (light.range > 0.0f && distance > light.range) continue;
                to_light = distance > 0.0f ? scaled(delta, 1.0f / distance) : delta;
                half = normalized(add(to_light, to_viewer));
                const f32 divisor = light.attenuation[0] + light.attenuation[1] * distance +
                                      light.attenuation[2] * distance * distance;
                attenuation = divisor > 0.0f ? 1.0f / divisor : std::numeric_limits<f32>::max();
                if (type == 3) {
                    // The cone as a ramp: 1 at the inner cone and in it, 0 at the edge, then the falloff curve. A cone
                    // of no width gives no number, which is inside.
                    const f32 ramp = dot3({light.spot[3], light.spot[4], light.spot[5]}, to_light) + light.spot[6];
                    if (ramp <= 0.0f) continue;
                    attenuation *= curve(&light.spot[0], ramp < 1.0f ? ramp : 1.0f);
                }
                attenuation = std::min(attenuation, lighting_most);
            }
            const f32 n_dot_l = std::max(0.0f, dot3(facing, to_light));
            const f32 n_dot_h = std::max(0.0f, dot3(facing, half));
            // An infinite light's half vector comes ready made from the driver for a viewer at infinity: the shininess'
            // first curve over the cosine. One made here takes the second, for half the power, over the cosine's
            // square, which needs no root.
            const f32 power = n_dot_l <= 0.0f            ? 0.0f
                              : local_viewer || type != 1 ? curve(&state.shininess[3], n_dot_h * n_dot_h)
                                                          : curve(&state.shininess[0], n_dot_h);
            primary = add(primary, scaled(add(times(light.ambient, ambient),
                                              scaled(times(light.diffuse, diffuse), n_dot_l)), attenuation));
            secondary = add(secondary, scaled(times(light.specular, specular), power * attenuation));
        }
        // Unless it is both enabled and separate the highlight joins the primary colour, and the specular
        // colour is the vertex's. Its alpha is the vertex's either way, the front one on back faces too.
        const vec4 &passed = attributes[4];
        if (!state.specular || !(state.light_model & 1)) {
            primary = add(primary, secondary);
            secondary = xyz(passed);
        }
        const f32 alpha = diffuse ? (*diffuse)[3] : state.alpha;
        const auto clamp01 = [](f32 v) { return std::clamp(v, 0.0f, 1.0f); };
        out.diffuse = {clamp01(primary[0]), clamp01(primary[1]), clamp01(primary[2]), clamp01(alpha)};
        out.specular = {clamp01(secondary[0]), clamp01(secondary[1]), clamp01(secondary[2]), clamp01(passed[3])};
    }
    if (state.lighting || !back) out.specular = specular_register(state, out.specular);

    const vec3 eye_direction = state.texgen_view ? vec3{0, 0, 1} : normalized(eye3);
    const vec3 reflection = add(eye_direction, scaled(normal, -2.0f * dot3(normal, eye_direction)));
    for (u32 stage = 0; stage < 4; ++stage) {
        vec4 coordinate = attributes[9 + stage];
        for (u32 component = 0; component < 4; ++component) {
            const vec4 &plane = state.texgen_plane[stage][component];
            switch (state.texgen[stage][component]) {
                case texgen_eye_linear: coordinate[component] = dot4(plane, eye); break;
                case texgen_object_linear: coordinate[component] = dot4(plane, position); break;
                case texgen_sphere_map:
                    if (component < 2) {
                        const f32 m = 2.0f * std::sqrt(reflection[0] * reflection[0] + reflection[1] * reflection[1] +
                                                         (reflection[2] + 1.0f) * (reflection[2] + 1.0f));
                        coordinate[component] = m > 0.0f ? reflection[component] / m + 0.5f : 0.5f;
                    }
                    break;
                case texgen_normal_map: if (component < 3) coordinate[component] = normal[component]; break;
                case texgen_reflection_map: if (component < 3) coordinate[component] = reflection[component]; break;
                default: break;
            }
        }
        if (state.texture_matrix_enable[stage]) {
            const auto &matrix = state.texture_matrix[stage];
            coordinate = transform({vec4{matrix[0], matrix[1], matrix[2], matrix[3]}, vec4{matrix[4], matrix[5], matrix[6], matrix[7]},
                                    vec4{matrix[8], matrix[9], matrix[10], matrix[11]}, vec4{matrix[12], matrix[13], matrix[14], matrix[15]}}, coordinate);
        }
        out.tex[stage] = coordinate;
    }

    f32 distance;
    switch (state.fog_coord) {
        case 0: distance = attributes[4][3]; break;
        case 1:
            // (A w of 0 makes the square an infinity, whose reciprocal root, 0, times it is 0.)
            distance = eye[3] != 0.0f ? std::sqrt(dot3(eye3, eye3)) : 0.0f;
            break;
        case 2: case 3:
            // Planar: the distance is the fog plane's value at the eye-space position, 3's too, which is no absolute one.
            distance = dot3({state.fog_plane[0], state.fog_plane[1], state.fog_plane[2]}, eye3) + state.fog_plane[3];
            // (The divide by a w of 0 is an infinity, but for a 0's.)
            if (eye[3] == 0.0f && (state.fog_plane[0] * eye[0] != 0.0f || state.fog_plane[1] * eye[1] != 0.0f || state.fog_plane[2] * eye[2] != 0.0f))
                distance = std::numeric_limits<f32>::infinity();
            break;
        default: distance = attributes[5][0]; break;
    }
    out.fog = fog_varying(state, distance);
    return out;
}
}
