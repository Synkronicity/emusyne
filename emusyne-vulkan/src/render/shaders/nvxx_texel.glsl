// Kelvin's texels as NVxx::decode_texels decodes them, R8G8B8A8 with red in the low byte, for a shader that
// defines texel_word(index): the little-endian words of the memory the texels lie in.

// A swizzled image interleaves its coordinates' bits: a bit of value to each set bit of mask, from the lowest up.
uint deposit(uint value, uint mask) {
    uint result = 0u;
    for (uint bit = 1u; mask != 0u; bit <<= 1u, mask &= mask - 1u)
        if ((value & bit) != 0u) result |= mask & (0u - mask);
    return result;
}

uint texel_byte(uint at) { return (texel_word(at >> 2) >> ((at & 3u) * 8u)) & 255u; }
uint texel_value(uint at, uint bytes) {
    if (bytes == 4u && (at & 3u) == 0u) return texel_word(at >> 2);
    uint value = 0u;
    for (uint i = 0u; i < bytes; ++i) value |= texel_byte(at + i) << (i * 8u);
    return value;
}

// NVxx::texel_bytes: a texel's bytes by its color format (TEX_FORMAT bits 15:8), a 4:2:2 pair's half.
uint texel_bytes(uint color) {
    switch (color) {
        case 0x06u: case 0x07u: case 0x12u: case 0x1eu: case 0x3au: case 0x3bu: case 0x3cu: case 0x3fu: case 0x40u:
        case 0x41u: case 0x2au: case 0x2bu: case 0x2eu: case 0x2fu:
            return 4u;
        case 0x02u: case 0x03u: case 0x04u: case 0x05u: case 0x10u: case 0x11u: case 0x1cu: case 0x1du: case 0x2cu:
        case 0x2du: case 0x30u: case 0x31u: case 0x32u: case 0x35u: case 0x1au: case 0x20u: case 0x24u: case 0x25u:
        case 0x17u: case 0x28u: case 0x29u: case 0x27u:
            return 2u;
        default:
            return 1u;
    }
}

uint rgba(uint r, uint g, uint b, uint a) { return r | g << 8 | b << 16 | a << 24; }
uint five(uint v) { return (v << 3) | (v >> 2); }
// R6G5B5's signed channels
uint widen_signed(uint v) {
    const int value = int(v & 15u) - int(v & 16u);
    return uint(value < 0 ? value * 8 : value * 127 / 15) & 255u;
}
uint clamp_byte(int x) { return uint(clamp((x + 128) >> 8, 0, 255)); }
uint yuv(int y, int u, int v) {
    const int c = 298 * (y - 16), d = u - 128, e = v - 128;
    return rgba(clamp_byte(c + 409 * e), clamp_byte(c - 100 * d - 208 * e), clamp_byte(c + 516 * d), 255u);
}

// The texel of an uncompressed format whose bytes start at at: for 4:2:2 (24h, 25h) the pair's, odd for its second
// texel. order gives the 32-bit formats' byte of red, green, blue and alpha (NVxx::texel_byte_order), and an I8
// texture (0Bh) looks its index up in palette_entries A8R8G8B8 words at palette.
uint texel_rgba(uint color, uint at, uint odd, uint order, uint palette, uint palette_entries) {
    switch (color) {
        case 0x06u: case 0x07u: case 0x3au: case 0x3bu: case 0x3cu:
        case 0x12u: case 0x1eu: case 0x3fu: case 0x40u: case 0x41u: {
            const uint texel = texel_value(at, 4u);
            uint out_rgba = 0u;
            for (uint channel = 0u; channel < 4u; ++channel) {
                const uint from = (order >> (channel * 8u)) & 255u;
                out_rgba |= (from < 4u ? (texel >> (from * 8u)) & 255u : 255u) << (channel * 8u);
            }
            return out_rgba;
        }
        case 0x0bu: {
            const uint index = texel_byte(at);
            const uint entry = texel_value(palette + (index < palette_entries ? index : 0u) * 4u, 4u);
            return rgba(entry >> 16 & 255u, entry >> 8 & 255u, entry & 255u, entry >> 24);
        }
        case 0x00u: case 0x01u: case 0x13u: case 0x19u: case 0x1au: case 0x1bu: case 0x1fu: case 0x20u: {
            const bool pair = color == 0x1au || color == 0x20u;
            const uint low = texel_byte(at);
            const bool alpha_only = color == 0x19u || color == 0x1fu, both = color == 0x01u || color == 0x1bu;
            const uint grey = alpha_only ? 255u : low;
            return rgba(grey, grey, grey, pair ? texel_byte(at + 1u) : alpha_only || both ? low : 255u);
        }
        case 0x32u: case 0x35u: {
            const uint luminance = (texel_value(at, 2u) * 255u + 32767u) / 65535u;
            return rgba(luminance, luminance, luminance, 255u);
        }
        case 0x17u: case 0x28u: case 0x29u: {
            const uint v = texel_value(at, 2u), low = v & 255u, high = v >> 8;
            return color == 0x29u ? rgba(high, low, low, high) : rgba(low, high, low, high);
        }
        case 0x27u: {
            const uint v = texel_value(at, 2u);
            return rgba((v >> 10) * 255u / 63u, widen_signed(v >> 5 & 31u), widen_signed(v & 31u), 255u);
        }
        case 0x30u: {
            const uint depth = texel_value(at, 2u) >> 8;
            return rgba(depth, depth, depth, 255u);
        }
        case 0x24u: case 0x25u: {
            const bool yuy2 = color == 0x24u;
            const int luma = int(texel_byte(at + odd * 2u + (yuy2 ? 0u : 1u)));
            const int u = int(texel_byte(at + (yuy2 ? 1u : 0u))), v = int(texel_byte(at + (yuy2 ? 3u : 2u)));
            return yuv(luma, u, v);
        }
        default: {
            // The 16-bit A1R5G5B5, X1R5G5B5, A4R4G4B4 and R5G6B5.
            const uint v = texel_value(at, 2u);
            if (color == 0x02u || color == 0x10u || color == 0x03u || color == 0x1cu) {
                const bool opaque = color == 0x03u || color == 0x1cu || (v & 0x8000u) != 0u;
                return rgba(five(v >> 10 & 31u), five(v >> 5 & 31u), five(v & 31u), opaque ? 255u : 0u);
            }
            if (color == 0x04u || color == 0x1du)
                return rgba((v >> 8 & 15u) * 17u, (v >> 4 & 15u) * 17u, (v & 15u) * 17u, (v >> 12) * 17u);
            return rgba(five(v >> 11 & 31u), (v >> 5 & 63u) << 2 | (v >> 5 & 63u) >> 4, five(v & 31u), 255u);
        }
    }
}

// A texel of the compressed formats, DXT1 (0Ch), DXT2/3 (0Eh) and DXT4/5 (0Fh), as S3TC defines them: texel (0-15) of
// the 4x4 block at block_at, an 8-byte colour block after DXT2-5's 8-byte alpha block.
uint s3tc_rgba(uint color, uint block_at, uint texel) {
    const uint colour_at = color == 0x0cu ? block_at : block_at + 8u;
    const uint c0 = texel_value(colour_at, 2u), c1 = texel_value(colour_at + 2u, 2u);
    const uint index = (texel_value(colour_at + 4u, 4u) >> (2u * texel)) & 3u;
    const bool four_colour = color != 0x0cu || c0 > c1;
    uint channels[3];
    for (uint i = 0u; i < 3u; ++i) {
        const uint a = i == 0u ? five(c0 >> 11 & 31u) : i == 1u ? (c0 >> 5 & 63u) << 2 | (c0 >> 5 & 63u) >> 4 : five(c0 & 31u);
        const uint b = i == 0u ? five(c1 >> 11 & 31u) : i == 1u ? (c1 >> 5 & 63u) << 2 | (c1 >> 5 & 63u) >> 4 : five(c1 & 31u);
        channels[i] = index == 0u ? a
                    : index == 1u ? b
                    : index == 2u ? (four_colour ? (2u * a + b + 1u) / 3u : (a + b + 1u) / 2u)
                                  : (four_colour ? (a + 2u * b + 1u) / 3u : 0u);
    }
    uint alpha = index == 3u && !four_colour ? 0u : 255u;
    if (color == 0x0eu) {
        alpha = ((texel_byte(block_at + texel / 2u) >> (4u * (texel & 1u))) & 15u) * 17u;
    } else if (color == 0x0fu) {
        const uint a0 = texel_byte(block_at), a1 = texel_byte(block_at + 1u);
        const uint bit = 3u * texel;
        const uint pick = (texel_value(block_at + 2u + bit / 8u, 2u) >> (bit % 8u)) & 7u;
        if (pick == 0u) alpha = a0;
        else if (pick == 1u) alpha = a1;
        else if (a0 > a1) alpha = ((8u - pick) * a0 + (pick - 1u) * a1 + 3u) / 7u;
        else if (pick < 6u) alpha = ((6u - pick) * a0 + (pick - 1u) * a1 + 2u) / 5u;
        else alpha = pick == 6u ? 0u : 255u;
    }
    return rgba(channels[0], channels[1], channels[2], alpha);
}
