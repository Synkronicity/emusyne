#version 450

layout(location = 0) noperspective in vec4 color;
layout(location = 1) noperspective in vec3 stq;
layout(location = 2) noperspective in float fog;
layout(location = 3) noperspective in float depth_oow;
layout(location = 0) out vec4 out_color;
layout(set = 0, binding = 0) uniform sampler2D source_texture;
layout(push_constant) uniform State {
    int textured;
    float inverse_width;
    float inverse_height;
    uint texture_rgb_combine;
    uint texture_alpha_combine;
    uint color_function;
    uint color_factor;
    uint color_local;
    uint color_other;
    uint color_invert;
    uint alpha_function;
    uint alpha_factor;
    uint alpha_local;
    uint alpha_other;
    uint alpha_invert;
    uint alpha_test_function;
    float alpha_reference;
    float constant_r;
    float constant_g;
    float constant_b;
    float constant_a;
    uint fog_mode;
    float fog_r;
    float fog_g;
    float fog_b;
    uint chromakey_mode;
    uint chromakey_value;
    uint depth_mode;
    float depth_bias;
} state;

vec4 constant_color() {
    return vec4(state.constant_r, state.constant_g,
                state.constant_b, state.constant_a);
}

vec4 select_local(uint source) {
    if (source == 0u)
        return color;
    if (source == 1u)
        return constant_color();
    return vec4(gl_FragCoord.z);
}

vec4 select_other(uint source, vec4 texel) {
    if (source == 0u)
        return color;
    if (source == 1u)
        return texel;
    return constant_color();
}

vec3 color_factor(uint factor, vec4 local, vec4 other, vec4 texture) {
    bool invert = factor >= 9u && factor <= 13u;
    uint selector = invert ? factor - 8u : factor;
    vec3 value;
    if (selector == 1u)
        value = local.rgb;
    else if (selector == 2u)
        value = vec3(other.a);
    else if (selector == 3u)
        value = vec3(local.a);
    else if (selector == 4u)
        value = vec3(texture.a);
    else if (selector == 5u)
        value = texture.rgb;
    else if (selector == 8u)
        value = vec3(1.0);
    else
        value = vec3(0.0);
    return invert ? vec3(1.0) - value : value;
}

float alpha_factor(uint factor, float local, float other, vec4 texture) {
    bool invert = factor >= 9u && factor <= 13u;
    uint selector = invert ? factor - 8u : factor;
    float value;
    if (selector == 1u || selector == 3u)
        value = local;
    else if (selector == 2u)
        value = other;
    else if (selector == 4u)
        value = texture.a;
    else if (selector == 5u)
        value = dot(texture.rgb, vec3(0.3333333));
    else if (selector == 8u)
        value = 1.0;
    else
        value = 0.0;
    return invert ? 1.0 - value : value;
}

vec3 combine_color_values(uint function, uint factor_selector, bool invert,
                          vec4 local, vec4 other, vec4 texture) {
    vec3 factor = color_factor(factor_selector, local, other, texture);
    vec3 result;
    if (function == 0u)
        result = vec3(0.0);
    else if (function == 1u)
        result = local.rgb;
    else if (function == 2u)
        result = vec3(local.a);
    else if (function == 3u)
        result = factor * other.rgb;
    else if (function == 4u)
        result = factor * other.rgb + local.rgb;
    else if (function == 5u)
        result = factor * other.rgb + vec3(local.a);
    else if (function == 6u)
        result = factor * (other.rgb - local.rgb);
    else if (function == 7u)
        result = factor * (other.rgb - local.rgb) + local.rgb;
    else if (function == 8u)
        result = factor * (other.rgb - local.rgb) + vec3(local.a);
    else if (function == 9u)
        result = (vec3(1.0) - factor) * local.rgb;
    else
        result = factor * -local.rgb + vec3(local.a);
    return invert ? vec3(1.0) - result : result;
}

float combine_alpha_values(uint function, uint factor_selector, bool invert,
                           float local, float other, vec4 texture) {
    float factor = alpha_factor(factor_selector, local, other, texture);
    float result;
    if (function == 0u)
        result = 0.0;
    else if (function == 1u || function == 2u)
        result = local;
    else if (function == 3u)
        result = factor * other;
    else if (function == 4u || function == 5u)
        result = factor * other + local;
    else if (function == 6u)
        result = factor * (other - local);
    else if (function == 7u || function == 8u)
        result = factor * (other - local) + local;
    else if (function == 9u)
        result = (1.0 - factor) * local;
    else
        result = factor * -local + local;
    return invert ? 1.0 - result : result;
}

vec4 quantize_color(vec4 value) {
    return floor(clamp(value, 0.0, 1.0) * 255.0 + 0.5) / 255.0;
}

vec4 combine_texture(vec4 local) {
    vec4 other = vec4(0.0);
    uint rgb_function = state.texture_rgb_combine & 31u;
    uint rgb_factor = (state.texture_rgb_combine >> 5u) & 15u;
    bool rgb_invert = ((state.texture_rgb_combine >> 9u) & 1u) != 0u;
    uint alpha_function = state.texture_alpha_combine & 31u;
    uint alpha_factor = (state.texture_alpha_combine >> 5u) & 15u;
    bool alpha_invert = ((state.texture_alpha_combine >> 9u) & 1u) != 0u;
    return quantize_color(vec4(
        combine_color_values(rgb_function, rgb_factor, rgb_invert,
                             local, other, local),
        combine_alpha_values(alpha_function, alpha_factor, alpha_invert,
                             local.a, other.a, local)));
}

bool alpha_passes(float alpha) {
    float reference = state.alpha_reference;
    if (state.alpha_test_function == 0u) return false;
    if (state.alpha_test_function == 1u) return alpha < reference;
    if (state.alpha_test_function == 2u) return alpha == reference;
    if (state.alpha_test_function == 3u) return alpha <= reference;
    if (state.alpha_test_function == 4u) return alpha > reference;
    if (state.alpha_test_function == 5u) return alpha != reference;
    if (state.alpha_test_function == 6u) return alpha >= reference;
    return true;
}

void main() {
    // Voodoo's W buffer interpolates the submitted reciprocal-W.
    if (state.depth_mode == 2u || state.depth_mode == 4u) {
        gl_FragDepth = clamp(depth_oow - state.depth_bias, 0.0, 1.0);
    } else
        gl_FragDepth = gl_FragCoord.z;
    vec4 raw_texel = vec4(1.0);
    if (state.textured != 0 && stq.z != 0.0)
        raw_texel = texture(source_texture, stq.xy / stq.z *
                            vec2(state.inverse_width, state.inverse_height));
    if (state.chromakey_mode != 0u) {
        uvec3 texel_rgb = uvec3(round(clamp(raw_texel.rgb, 0.0, 1.0) * 255.0));
        uvec3 key_rgb = uvec3((state.chromakey_value >> 16u) & 255u,
                              (state.chromakey_value >> 8u) & 255u,
                              state.chromakey_value & 255u);
        if (all(equal(texel_rgb, key_rgb)))
            discard;
    }
    vec4 texel = state.textured != 0 ? combine_texture(raw_texel) : raw_texel;
    vec4 color_local = select_local(state.color_local);
    vec4 color_other = select_other(state.color_other, texel);
    vec4 alpha_local = select_local(state.alpha_local);
    vec4 alpha_other = select_other(state.alpha_other, texel);
    out_color = quantize_color(vec4(
        combine_color_values(state.color_function, state.color_factor,
                             state.color_invert != 0u,
                             vec4(color_local.rgb, alpha_local.a),
                             vec4(color_other.rgb, alpha_other.a), texel),
        combine_alpha_values(state.alpha_function, state.alpha_factor,
                             state.alpha_invert != 0u,
                             alpha_local.a, alpha_other.a, texel)));
    if ((state.fog_mode & 3u) != 0u)
        out_color.rgb = mix(out_color.rgb,
                            vec3(state.fog_r, state.fog_g, state.fog_b),
                            clamp(fog, 0.0, 1.0));
    out_color = quantize_color(out_color);
    if (!alpha_passes(out_color.a))
        discard;
}
