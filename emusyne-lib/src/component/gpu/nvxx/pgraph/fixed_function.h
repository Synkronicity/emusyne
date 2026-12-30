#pragma once
#include "helpers/int.h"

#include <array>

namespace NVxx {
// Kelvin's fixed-function transform and lighting: the XF in FIXED mode, ENGINE 1E94h = 4.
// The matrices go into the transform constants like the vertex programs': composite rows at c0,
// modelview 0 at c8, its inverse at c12, viewport scale and offset at c58 and c59. Drivers load
// it pre-digested: light colours are already multiplied by the material, directions and
// positions are in eye space, and the shininess, spot falloff and fog curves come as coefficients.
struct fixed_function_state {
    struct light {
        std::array<f32, 3> ambient{}, diffuse{}, specular{}; // 1000h + 80h·i
        std::array<f32, 3> back_ambient{}, back_diffuse{}, back_specular{}; // C00h + 40h·i
        f32 range{}; // +24h: local lights reach no further
        std::array<f32, 3> half_vector{}, direction{}; // +28h, +34h: infinite lights
        std::array<f32, 7> spot{}; // +40h: falloff curve, cone direction
        std::array<f32, 3> position{}, attenuation{}; // +5Ch, +68h: local lights
    };
    std::array<light, 8> lights{};
    u32 enabled_lights{}; // 3BCh: two bits per light; 1 infinite, 2 local, 3 spot
    u32 light_model{}; // 294h: bit 0 separate specular, 16 local viewer, 17 the specular colour's own alpha
    u32 color_material{}; // 298h: emission, ambient, diffuse, specular front then back, two
                           // bits each; 1 tracks the vertex diffuse colour, 2 its specular
    bool lighting{}, normalize{}, specular{}, two_side{}; // 314h, 3A4h, 3B8h, 17C4h
    // Emission plus scene ambient times material ambient; what scales a tracked vertex colour
    // into it; and the lit alpha (the material's diffuse alpha).
    std::array<f32, 3> scene{}, back_scene{}; // A10h, 17A0h
    std::array<f32, 3> factor{}, back_factor{}; // 3A8h, 17B0h
    f32 alpha{}, back_alpha{}; // 3B4h, 17ACh
    std::array<f32, 6> shininess{}, back_shininess{}; // 9E0h, 1E28h
    std::array<f32, 4> eye{}; // A50h: the viewer position for a local viewer
    std::array<std::array<u32, 4>, 4> texgen{}; // 3C0h: S, T, R, Q modes per stage
    std::array<std::array<std::array<f32, 4>, 4>, 4> texgen_plane{}; // 840h
    std::array<u32, 4> texture_matrix_enable{}; // 420h
    std::array<std::array<f32, 16>, 4> texture_matrix{}; // 6C0h, rows
    u32 fog_mode{}, fog_coord{}, fog_enable{}, fog_color{}; // 29Ch-2A8h
    std::array<f32, 3> fog_coefficients{}; // 9C0h
    std::array<f32, 4> fog_plane{}; // 9D0h: planar fog's distance, its value at the eye position
    u32 skin_mode{}; // 328h: 0 off; 1-6 blend two to four modelview matrices
    // 17E0h: what a viewer at infinity adds to a local light's direction for its half vector. 0 at power on, and no
    // Direct3D game seen writes it: such a highlight lies around the light's own direction.
    std::array<f32, 3> eye_direction{};
    u32 texgen_view{}; // 9CCh: 1 has sphere and reflection maps seen from infinity, along z, 0 from the eye
};


// The fog register the combiners read for a fog distance: FOG_COLOR (red first) and the fog unit's
// factor, 1 while fog is off. The fixed-function stage measures the distance as its fog source says;
// a vertex program gives it in oFog.x.
std::array<f32, 4> fog_register(const fixed_function_state &state, f32 distance);

// The card takes the factor of each pixel from its perspective-correct distance d: a vertex carries the curve's term t,
// linear in d, and the pixel the curve. Measured on a console, with x = k0 + k1 d:
//   linear x - 1 (t itself); linear_abs k0 - 1 + k1 |d| (t is k1 d);
//   and with t = x - 1.5: exp 2^(16 t), exp_abs 2^(-16 |t|), exp2 and exp2_abs 2^(-32 t^2).
// (The drivers' k0 is 2 + start/(end - start) or 1.5.)
enum class fog_curve : u8 { linear, exp, exp2, exp_abs, linear_abs };
fog_curve fog_curve_of(u32 fog_mode);
f32 fog_term(const fixed_function_state &state, f32 distance);
f32 fog_factor(const fixed_function_state &state, f32 term);

// The fog register with the term in the factor's place, as a vertex carries it.
std::array<f32, 4> fog_varying(const fixed_function_state &state, f32 distance);

// The term of a distance that is no finite number (an infinity or a NaN, either sign), whatever the bias: no fog in linear,
// linear_abs and exp; all fog in exp2, exp_abs and exp2_abs. Far past any finite one's, so that one such vertex decides its
// whole triangle, as on the card.
f32 nonfinite_fog_term(u32 fog_mode);

// The specular colour, v1, as it leaves either vertex pipeline: SPECULAR_ENABLE off makes it black with alpha 1,
// whatever a program wrote to oD1, and on, its alpha is 1 too unless LIGHT_CONTROL keeps it.
std::array<f32, 4> specular_register(const fixed_function_state &state, const std::array<f32, 4> &specular);

// The XF context: the transform constant rows some fixed-function methods also write, in either transform mode,
// where vertex programs read them. Lights' local positions c40-c47 (w takes z), spot directions c48-c55, the eye
// position c56, the fog plane c57, and per texture stage n texgen planes c(64+8n)-c(67+8n) and texture matrix
// c(68+8n)-c(71+8n). The matrices and viewport are written by transform_method.
struct transform_context {
    std::array<u32, 192 * 4> &constants;
    bool &written;
};
bool apply_fixed_function(fixed_function_state &state, u32 method, u32 parameter, transform_context context);
// Without constants to write (tests of the fixed-function state alone).
bool apply_fixed_function(fixed_function_state &state, u32 method, u32 parameter);

struct fixed_function_vertex {
    std::array<f32, 4> position{}, diffuse{}, specular{}, fog{};
    std::array<std::array<f32, 4>, 4> tex{};
};
// With two_side, back faces take back colours: lit along the turned normal with the back materials,
// scene and shininess, and the vertex's back diffuse and specular (attributes 7 and 8) for its colours;
// unlit, black.
fixed_function_state back_side(const fixed_function_state &state);
fixed_function_vertex run_fixed_function(const fixed_function_state &front,
                                         const std::array<u32, 192 * 4> &constants,
                                         const std::array<std::array<f32, 4>, 16> &attributes, bool back = false);
}
