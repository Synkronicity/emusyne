#ifdef NVXX_RAW_DECODE
layout(set=1,binding=0) writeonly buffer VertexInputs { vec4 vertex_inputs[]; };
#else
layout(set=1,binding=0) readonly buffer VertexInputs { vec4 vertex_inputs[]; };
#endif

struct VertexState {
    uvec4 control;
    uvec4 record;
    ivec4 slot[4];
    vec4 constant_attribute[16];
    vec4 point_params[2];
    uvec4 point;
    // SET_VERTEX_DATA_ARRAY_FORMAT: type 3:0, size 7:4, stride 31:8.
    uvec4 raw;
    uvec4 raw_at[4];
    uvec4 raw_format[4];
};
layout(set=1,binding=1) readonly buffer VertexStates { VertexState vertex_states[]; };
layout(set=1,binding=8) readonly buffer VertexRaw { uint vertex_raw[]; };
layout(set=1,binding=9) readonly buffer VertexOf { uint vertex_of[]; };
layout(set=1,binding=2) readonly buffer Programs { uvec4 program_ops[]; };
// Constant blocks of 192 rows (c0-c191).
layout(set=1,binding=3) readonly buffer Constants { vec4 constant_rows[]; };

struct FixedLight {
    vec4 ambient, diffuse, specular;
    vec4 half_vector;
    vec4 direction;
    vec4 spot;
    vec4 position;
    vec4 attenuation;
};
struct FixedState {
    FixedLight lights[8];
    uvec4 control;
    vec4 scene;
    vec4 factor;
    vec4 eye;
    uvec4 texgen[4];
    vec4 texgen_plane[16];
    uvec4 texture_matrix_enable;
    vec4 texture_matrix[16];
    uvec4 fog;
    vec4 fog_coefficients;
    vec4 fog_plane;    // SET_FOG_PLANE: the planar fog's distance is its value at the eye-space position
    // The curves over the cosine and over its square (nvxx_curve); w of the first: sphere and reflection maps seen from
    // infinity.
    vec4 shininess, local_shininess;
};
layout(set=1,binding=4) readonly buffer FixedStates { FixedState fixed_states[]; };

struct VertexOut {
    vec4 position;
    vec4 diffuse, specular, fog;
    vec4 tex[4];
    float point_size;
};

// The NV2A does not let multiplication of finite numbers produce infinity, and normalizes
// infinities to the largest representable magnitude.
bool nvxx_is_inf(const float x) { return (floatBitsToUint(x) & 0x7fffffffu) == 0x7f800000u; }
uvec4 nvxx_infinite(const vec4 x) { return uvec4(equal(floatBitsToUint(x) & 0x7fffffffu, uvec4(0x7f800000u))); }
float nvxx_fix_inf(const float x) {
    return mix(x, uintBitsToFloat((floatBitsToUint(x) & 0xff000000u) + 0x7fffffu), nvxx_is_inf(x));
}
// The Kelvin's multiplier: 0.0 times anything, infinities and NaNs included, is +0.0, and a
// product of finite numbers stops at the largest magnitude instead of reaching infinity.
// NV_vertex_program 2.14.1.11: programs select by multiplying by 1.0 or 0.0, and a skinning
// program's unweighted bone may hold garbage.
vec4 nvxx_mul(const vec4 a, const vec4 b) {
    const vec4 o = a * b;
    const uvec4 past = nvxx_infinite(o) & ~nvxx_infinite(a) & ~nvxx_infinite(b);
    const uvec4 zero = uvec4(equal(a, vec4(0.0))) | uvec4(equal(b, vec4(0.0)));
    const vec4 largest = uintBitsToFloat((floatBitsToUint(o) & 0xff000000u) + 0x7fffffu);
    return mix(mix(o, largest, notEqual(past, uvec4(0u))), vec4(0.0), notEqual(zero, uvec4(0u)));
}
float nvxx_dot3(const vec4 a, const vec4 b) {
    const vec4 m = nvxx_mul(a, b);
    return m.x + m.y + m.z;
}
float nvxx_dot4(const vec4 a, const vec4 b) {
    const vec4 m = nvxx_mul(a, b);
    return m.x + m.y + m.z + m.w;
}
// RCC: the reciprocal of |x| held to 2^-64..2^64, with x's sign; 1.0 gives exactly 1.0.
float nvxx_rcc(const float x) {
    const float low = uintBitsToFloat(0x1f800000u), high = uintBitsToFloat(0x5f800000u);
    const float m = 1.0 / abs(x);
    const float held = mix(mix(m, high, m > high), low, m < low);
    const float rcc = uintBitsToFloat(floatBitsToUint(held) | (floatBitsToUint(x) & 0x80000000u));
    return mix(rcc, 1.0, x == 1.0);
}

// The shininess' and spot falloff's curve of three coefficients, and what a division by nothing stops at
// (fixed_function.cpp curve).
const float nvxx_lighting_most = 4611686018427387904.0; // 2^62 (5e800000h; a literal: GLSL ES, nvxx_raw.comp, takes no uintBitsToFloat in a global constant)
float nvxx_curve(const vec3 k, const float x) {
    const float above = x + k.x, of = above / (k.y * x + k.z);
    return above <= 0.0 || of < 0.0 ? 0.0 : min(of, nvxx_lighting_most);
}

vec3 nvxx_normalized(vec3 v) {
    const float length = sqrt(dot(v, v));
    return length > 0.0 ? v / length : v;
}
vec4 nvxx_rows(uint constants, uint first, vec4 v) {
    return vec4(dot(constant_rows[constants + first], v), dot(constant_rows[constants + first + 1u], v),
                dot(constant_rows[constants + first + 2u], v), dot(constant_rows[constants + first + 3u], v));
}

// The fog register the combiners read: FOG_COLOR (red in the low byte) and the term of the fog unit's factor for distance
// (fixed_function.h fog_term), 1 while fog is off. The fixed-function stage measures the distance as FOG_GEN_MODE says; a
// program gives it in oFog.x. The card takes the factor per pixel from the perspective-correct distance (tx_fog): the term
// goes on unclamped and the pixel takes the curve and clamps it (nvxx.frag). A triangle reaching behind the eye, whose
// vertex there clamped to 1, fogged the whole of Combat: Task Force 121's sea.
vec4 nvxx_fog_register(uint f, float distance) {
    const uvec4 fog = fixed_states[f].fog;
    float factor = 1.0;
    if (fog.z != 0u) {
        const float k0 = fixed_states[f].fog_coefficients.x, k1 = fixed_states[f].fog_coefficients.y;
        const bool linear = fog.x != 0x800u && fog.x != 0x801u && fog.x != 0x802u && fog.x != 0x803u;
        // A distance that is no finite number gives its mode's term (w, from the CPU), unless an exponential curve's
        // multiplier of 0 makes 0 of it, which a quiet NaN stays through.
        const uint bits = floatBitsToUint(distance) & 0x7fffffffu;
        if (bits >= 0x7f800000u && (linear || k1 != 0.0 || bits >= 0x7fc00000u)) factor = fixed_states[f].fog_coefficients.w;
        else {
            if (bits >= 0x7f800000u) distance = 0.0;
            factor = clamp(fog.x == 0x804u ? k1 * distance : k0 + k1 * distance - (linear ? 1.0 : 1.5), -1e20, 1e20);
        }
    }
    return vec4(float(fog.w & 0xffu) / 255.0, float((fog.w >> 8) & 0xffu) / 255.0,
                float((fog.w >> 16) & 0xffu) / 255.0, factor);
}

VertexOut nvxx_fixed(uint state, vec4 v[16]) {
    const uint constants = vertex_states[state].control.z, f = vertex_states[state].control.w;
    VertexOut outs;
    const vec4 position = v[0];
    const uvec4 control = fixed_states[f].control;

    // Eye space: a modelview for positions, its inverse's rows for normals. Skinning, SKIN_MODE,
    // blends modelview i, c8 + 8i, and its inverse, c12 + 8i, by the weights, attribute 1:
    // modes 1-6 blend 2, 2, 3, 3, 4 and 4 matrices, the odd ones making the last weight up to 1.
    // Without it modelview 0 alone.
    const uint skin = (control.w >> 8) & 15u;
    const uint blended = skin != 0u ? (skin + 3u) / 2u : 1u;
    const vec3 normal_in = v[2].xyz;
    vec4 eye = vec4(0.0);
    vec3 normal = vec3(0.0);
    float remaining = 1.0;
    for (uint i = 0u; i < blended; ++i) {
        float weight = 1.0;
        if (skin != 0u) {
            weight = (skin & 1u) != 0u && i == blended - 1u ? remaining : v[1][i];
            remaining -= weight;
        }
        const uint inverse = constants + 12u + 8u * i;
        eye += nvxx_rows(constants, 8u + 8u * i, position) * weight;
        normal += vec3(dot(constant_rows[inverse].xyz, normal_in), dot(constant_rows[inverse + 1u].xyz, normal_in),
                       dot(constant_rows[inverse + 2u].xyz, normal_in)) * weight;
    }
    const vec3 eye3 = eye.w != 0.0 ? eye.xyz * (1.0 / eye.w) : eye.xyz;
    if ((control.w & 2u) != 0u) normal = nvxx_normalized(normal);

    // The composite matrix (c0) carries the viewport scale; the offset (c59) follows the divide. A
    // skinned vertex's composite takes the blended eye-space position. The steps are a program's own
    // (Direct3D's position epilogue): DP4 by each row, RCC of w, and a MAD of the offset, so a program
    // pass over a fixed-function pass meets its positions exactly, as on the console: Jedi Academy
    // draws its temple so, the program pass testing LEQUAL against the first pass's depth.
    const vec4 source = skin != 0u ? eye : position;
    const vec4 clip = vec4(nvxx_dot4(constant_rows[constants], source), nvxx_dot4(constant_rows[constants + 1u], source),
                           nvxx_dot4(constant_rows[constants + 2u], source), nvxx_dot4(constant_rows[constants + 3u], source));
    const vec4 offset = constant_rows[constants + 59u];
    const float w = abs(clip.w) > 1e-20 ? clip.w : (clip.w < 0.0 ? -1e-20 : 1e-20);
    outs.position = vec4((nvxx_mul(clip, vec4(nvxx_rcc(clip.w))) + offset).xyz, w);
    const bool local_viewer = fixed_states[f].eye.w != 0.0;
    const vec3 to_viewer = local_viewer ? nvxx_normalized(fixed_states[f].eye.xyz - eye3) : fixed_states[f].eye.xyz;

    // SPECULAR_ENABLE off, the specular colour is black with alpha 1: the CPU gives the common draws such a
    // v[4]. The rest, with back faces and the states that tell the two apart, are NVXX_FIXED_GENERAL's.
    const vec4 front_specular = v[4];
#ifdef NVXX_FIXED_GENERAL
    const bool back = (control.w & 8u) != 0u;
    const vec4 vertex_diffuse = back ? v[7] : v[3], vertex_specular = back ? v[8] : front_specular;
    const vec3 facing = back ? -normal : normal;
#else
    const vec4 vertex_diffuse = v[3], vertex_specular = front_specular;
    const vec3 facing = normal;
#endif
    if ((control.w & 1u) == 0u) {
        outs.diffuse = vertex_diffuse;
        outs.specular = vertex_specular;
    } else {
        // COLOR_MATERIAL: 1 tracks the vertex diffuse colour, 2 its specular, in place of the
        // material colour the driver then left out of the products it loaded.
        const uint cm = control.z;
        const uint emission = cm & 3u, ambient = (cm >> 2) & 3u, diffuse = (cm >> 4) & 3u, specular = (cm >> 6) & 3u;
        #define NVXX_TRACKED(mode) ((mode) == 1u ? vertex_diffuse : vertex_specular)
        const bool ambient_tracks = ambient == 1u || ambient == 2u, emission_tracks = emission == 1u || emission == 2u;
        // An emission that tracks a vertex colour while the ambient tracks one too is that colour itself, in place of the
        // scene's (the factor scales the ambient's): ExaSkeleton's room is lit by its vertex colours so, with no light and
        // both registers 0.
        vec3 primary = ambient_tracks && emission_tracks ? NVXX_TRACKED(emission).xyz : fixed_states[f].scene.xyz, secondary = vec3(0.0);
        if (ambient_tracks || emission_tracks) primary += fixed_states[f].factor.xyz * (ambient_tracks ? NVXX_TRACKED(ambient) : NVXX_TRACKED(emission)).xyz;
        for (uint i = 0u; i < 8u; ++i) {
            const uint type = (control.x >> (i * 2u)) & 3u;
            if (type == 0u) continue;
            const FixedLight light = fixed_states[f].lights[i];
            vec3 to_light, half_;
            float attenuation = 1.0;
            if (type == 1u) {
                to_light = nvxx_normalized(light.direction.xyz);
                half_ = local_viewer ? nvxx_normalized(to_light + to_viewer) : light.half_vector.xyz;
            } else {
                const vec3 delta = light.position.xyz - eye3;
                const float distance = sqrt(dot(delta, delta));
                if (light.half_vector.w > 0.0 && distance > light.half_vector.w) continue;
                to_light = distance > 0.0 ? delta * (1.0 / distance) : delta;
                half_ = nvxx_normalized(to_light + to_viewer);
                const float divisor = light.attenuation.x + light.attenuation.y * distance + light.attenuation.z * distance * distance;
                attenuation = divisor > 0.0 ? 1.0 / divisor : 3.40282347e38;
                if (type == 3u) {
                    const float ramp = dot(light.spot.xyz, to_light) + light.spot.w;
                    if (ramp <= 0.0) continue;
                    attenuation *= nvxx_curve(vec3(light.ambient.w, light.diffuse.w, light.specular.w), ramp < 1.0 ? ramp : 1.0);
                }
                attenuation = min(attenuation, nvxx_lighting_most);
            }
            const float n_dot_l = max(0.0, dot(facing, to_light));
            const float n_dot_h = max(0.0, dot(facing, half_));
            // A half vector the driver made takes the first curve, one made here the second (fixed_function.cpp).
            const float power = n_dot_l <= 0.0 ? 0.0
                              : local_viewer || type != 1u ? nvxx_curve(fixed_states[f].local_shininess.xyz, n_dot_h * n_dot_h)
                                                           : nvxx_curve(fixed_states[f].shininess.xyz, n_dot_h);
            const vec3 light_ambient = (ambient == 1u || ambient == 2u) ? light.ambient.xyz * NVXX_TRACKED(ambient).xyz : light.ambient.xyz;
            const vec3 light_diffuse = (diffuse == 1u || diffuse == 2u) ? light.diffuse.xyz * NVXX_TRACKED(diffuse).xyz : light.diffuse.xyz;
            const vec3 light_specular = (specular == 1u || specular == 2u) ? light.specular.xyz * NVXX_TRACKED(specular).xyz : light.specular.xyz;
            primary += (light_ambient + light_diffuse * n_dot_l) * attenuation;
            secondary += light_specular * (power * attenuation);
        }
        // Unless it is both enabled and separate the highlight joins the primary colour, and the specular
        // colour is the vertex's.
        if ((control.w & 4u) == 0u) {
            primary += secondary;
            secondary = front_specular.rgb;
        }
        const float alpha = (diffuse == 1u || diffuse == 2u) ? NVXX_TRACKED(diffuse).w : fixed_states[f].scene.w;
        #undef NVXX_TRACKED
        outs.diffuse = clamp(vec4(primary, alpha), 0.0, 1.0);
#ifdef NVXX_FIXED_GENERAL
        outs.specular = clamp(vec4(secondary, front_specular.a), 0.0, 1.0);
#else
        outs.specular = vec4(clamp(secondary, 0.0, 1.0), 1.0);
#endif
    }
#ifdef NVXX_FIXED_GENERAL
    // Unlit back faces are black. specular_register() for the rest.
    if ((control.w & 9u) == 8u) outs.diffuse = outs.specular = vec4(0.0, 0.0, 0.0, 1.0);
    else if ((control.w & 16u) == 0u) outs.specular = vec4(0.0, 0.0, 0.0, 1.0);
    else if ((control.y & 0x20000u) == 0u) outs.specular.a = 1.0;
#endif

    // Texture coordinates: generated per component, then the texture matrix.
    const vec3 eye_direction = fixed_states[f].shininess.w != 0.0 ? vec3(0.0, 0.0, 1.0) : nvxx_normalized(eye3);
    const vec3 reflection = eye_direction - normal * (2.0 * dot(normal, eye_direction));
    for (uint s = 0u; s < 4u; ++s) {
        vec4 coordinate = v[9u + s];
        const uvec4 modes = fixed_states[f].texgen[s];
        for (uint k = 0u; k < 4u; ++k) {
            const vec4 plane = fixed_states[f].texgen_plane[s * 4u + k];
            switch (modes[k]) {
                case 0x2400u: coordinate[k] = dot(plane, eye); break;         // EYE_LINEAR
                case 0x2401u: coordinate[k] = dot(plane, position); break;    // OBJECT_LINEAR
                case 0x2402u:                                                 // SPHERE_MAP
                    if (k < 2u) {
                        const float m = 2.0 * sqrt(reflection.x * reflection.x + reflection.y * reflection.y +
                                                   (reflection.z + 1.0) * (reflection.z + 1.0));
                        coordinate[k] = m > 0.0 ? reflection[k] / m + 0.5 : 0.5;
                    }
                    break;
                case 0x8511u: if (k < 3u) coordinate[k] = normal[k]; break;    // NORMAL_MAP
                case 0x8512u: if (k < 3u) coordinate[k] = reflection[k]; break; // REFLECTION_MAP
                default: break;
            }
        }
        if (fixed_states[f].texture_matrix_enable[s] != 0u)
            coordinate = vec4(dot(fixed_states[f].texture_matrix[s * 4u], coordinate),
                              dot(fixed_states[f].texture_matrix[s * 4u + 1u], coordinate),
                              dot(fixed_states[f].texture_matrix[s * 4u + 2u], coordinate),
                              dot(fixed_states[f].texture_matrix[s * 4u + 3u], coordinate));
        outs.tex[s] = coordinate;
    }

    float distance;
    switch (fixed_states[f].fog.y) {
        case 0u: distance = front_specular.w; break;
        // A w of 0 makes the square an infinity, whose reciprocal root, 0, times it is 0.
        case 1u: distance = eye.w != 0.0 ? sqrt(dot(eye3, eye3)) : 0.0; break;
        case 2u: case 3u:
            distance = dot(fixed_states[f].fog_plane.xyz, eye3) + fixed_states[f].fog_plane.w;
            // (The divide by a w of 0 is an infinity, but for a 0's.)
            if (eye.w == 0.0 && any(notEqual(fixed_states[f].fog_plane.xyz * eye.xyz, vec3(0.0)))) distance = uintBitsToFloat(0x7f800000u);
            break;
        default: distance = v[5].x; break;
    }
    outs.fog = nvxx_fog_register(f, distance);
    // The point size from the eye distance d, SET_POINT_PARAMS_ENABLE:
    // 1 / sqrt(p0 + p1 d + p2 d^2), plus p6, scaled by p3 and offset by p7, between p7 and p7 + p3,
    // at most 63.875 pixels.
    outs.point_size = 0.0;
    if (vertex_states[state].point.x != 0u) {
        const vec4 a = vertex_states[state].point_params[0], b = vertex_states[state].point_params[1];
        const float d = sqrt(dot(eye3, eye3));
        const float smallest = min(b.w, 63.875), largest = min(a.w + smallest, 63.875);
        const float size = inversesqrt(max(a.x + a.y * d + a.z * d * d, 1e-30)) + b.z;
        outs.point_size = clamp(size * a.w + b.w, smallest, largest);
    }
    return outs;
}
