static inline f32 MIN3(f32 a, f32 b, f32 c)
{
    const i32 min_ab = MIN(a, b);
    return MIN(min_ab, c);
}

static inline f32 MAX3(f32 a, f32 b, f32 c)
{
    const i32 max_ab = MAX(a, b);
    return MAX(max_ab, c);
}

static inline f32 cpz(VERTEX *v0, VERTEX *v1, VERTEX *v2) {
    return (v1->x - v0->x) * (v2->y - v0->y) - (v1->y - v0->y) * (v2->x - v0->x);
}

static inline void compute_barycentric(f32 cross_z, VERTEX *point, VERTEX *v0, VERTEX *v1, VERTEX *v2, f32 *lambdas) {
    if (cross_z == 0) {
        lambdas[0] = lambdas[1] = lambdas[2] = 1.0f / 3.0f;
        return;
    }
    f32 inv_cross = 1.0f / cross_z;
    lambdas[0] = cpz(v1, v2, point) * inv_cross;
    lambdas[1] = cpz(v2, v0, point) * inv_cross;
    lambdas[2] = (1.0f - lambdas[0]) - lambdas[1];
}

static inline bool check3(VERTEX *a, VERTEX *b, VERTEX *c) {
    f32 cross_z = cpz(a, b, c);
    if (cross_z < 0) return false;
    if (cross_z == 0) {
        if (b->y > a->y) return false;
        if (b->y == a->y && b->x < a->x) return false;
    }
    return true;
}    
    
static inline bool is_inside_triangle(VERTEX *p, VERTEX *v0, VERTEX *v1, VERTEX *v2) {
    if (!check3(v0, v1, p)) return false;
    if (!check3(v1, v2, p)) return false;
    if (!check3(v2, v0, p)) return false;
    return true;
}

static inline bool depth_test(u32 compare_mode, f32 new_z, f32 stored_z) {
    switch (compare_mode) {
        case 0: return false; // never
        case 1: return new_z < stored_z; // less
        case 2: return new_z == stored_z; // equal
        case 3: return new_z <= stored_z; // less or equal
        case 4: return new_z > stored_z; // greater
        case 5: return new_z != stored_z; // not equal
        case 6: return new_z >= stored_z; // greater or equal
        case 7: return true; // always
    }
    return true;
}

static f32 fog_coef(f32 invw, u32 fog_density, const u32 *table) {
    i32 density_exponent = static_cast<i32>(static_cast<i8>(fog_density & 0xFF));
    u32 density_mantissa = (fog_density >> 8) & 0xFF;
    f32 density = (density_mantissa / 128.0f) * powf(2.0f, static_cast<f32>(density_exponent));
    if (density <= 0.0f || invw <= 0.0f) return 0.0f;
    f32 scaled_w = invw * density;
    if (scaled_w < 1.0f) scaled_w = 1.0f;
    else if (scaled_w > 255.9999f) scaled_w = 255.9999f;
    i32 w_exponent = 0;
    f32 w_mantissa = scaled_w;
    while (w_mantissa >= 2.0f && w_exponent < 7) {
        w_mantissa *= 0.5f;
        w_exponent++;
    }
    f32 w_fraction = w_mantissa - 1.0f;
    f32 w_fraction16 = w_fraction * 16.0f;
    i32 top4 = static_cast<i32>(w_fraction16);
    if (top4 > 15) top4 = 15;
    i32 addr = (w_exponent << 4) | top4;
    if (addr > 127) addr = 127;
    f32 frac = w_fraction16 - static_cast<f32>(top4);
    f32 fog_here = ((table[addr] >> 8) & 0xFF) / 255.0f;
    f32 fog_next = (table[addr] & 0xFF) / 255.0f;
    return fog_here + (fog_next - fog_here) * frac;
}

template<bool do_debug>
void core::draw_tri(VERTEX *v0, VERTEX *v1, VERTEX *v2) {
    VERTEX scaled0, scaled1, scaled2;
    if (hscale_xmul != 1.0f) {
        scaled0 = *v0;
        scaled1 = *v1;
        scaled2 = *v2;
        scaled0.x *= hscale_xmul;
        scaled1.x *= hscale_xmul;
        scaled2.x *= hscale_xmul;
        v0 = &scaled0;
        v1 = &scaled1;
        v2 = &scaled2;
    }
    f32 minX = MIN3(v0->x, v1->x, v2->x);
    f32 minY = MIN3(v0->y, v1->y, v2->y);
    f32 maxX = MAX3(v0->x, v1->x, v2->x);
    f32 maxY = MAX3(v0->y, v1->y, v2->y);
    minX = MAX(minX, x_min);
    maxX = MIN(maxX, x_max);
    minY = MAX(minY, y_min);
    maxY = MIN(maxY, y_max);
    if (minX > maxX || minY > maxY) {
        return;
    }
    f32 u_mul, v_mul;
    f32 pix_r, pix_g, pix_b, pix_a;

    f32 cross_product_z = cpz(v0, v1, v2);

    if (tex_on && tex_mipmapped) {
        f32 screen_area = 0.5f * fabsf(cross_product_z);
        f32 uv_cross = (v1->u - v0->u) * (v2->v - v0->v) - (v2->u - v0->u) * (v1->v - v0->v);
        f32 full = static_cast<f32>(1u << tex_mi);
        f32 texel_area = 0.5f * fabsf(uv_cross) * full * full;
        u32 mip_level = 0;
        if (screen_area > 0.0f && texel_area > screen_area) {
            i32 rounded_level = static_cast<i32>(0.5f * log2f(texel_area / screen_area) + 0.5f);
            mip_level = rounded_level < 0 ? 0u : static_cast<u32>(rounded_level);
        }
        set_mip_level(mip_level);
    }

    const f32 AX0 = v0->x, AY0 = v0->y, AX1 = v1->x, AY1 = v1->y, AX2 = v2->x, AY2 = v2->y;
    const f32 area = (AX0 - AX2) * (AY1 - AY2) - (AY0 - AY2) * (AX1 - AX2);
    if (fabsf(area) < 1e-6f) return;
    if (cull_tri(area, cull_mode)) return;
    const f32 sgn = area > 0.0f ? -1.0f : 1.0f;
    const f32 DX01 = sgn * (AX0 - AX1), DY01 = sgn * (AY0 - AY1);
    const f32 DX12 = sgn * (AX1 - AX2), DY12 = sgn * (AY1 - AY2);
    const f32 DX20 = sgn * (AX2 - AX0), DY20 = sgn * (AY2 - AY0);
    const bool top_left0 = (DY01 < 0.0f) || (DY01 == 0.0f && DX01 > 0.0f);
    const bool top_left1 = (DY12 < 0.0f) || (DY12 == 0.0f && DX12 > 0.0f);
    const bool top_left2 = (DY20 < 0.0f) || (DY20 == 0.0f && DX20 > 0.0f);

    const f32 sample_offset = HALF_OFFSET.fpu_pixel_sampling_pos ? 0.5f : 0.0f;
    i32 ylo = static_cast<i32>(floor(minY)) - 1, yhi = static_cast<i32>(ceil(maxY)) + 1;
    i32 xlo = static_cast<i32>(floor(minX)) - 1, xhi = static_cast<i32>(ceil(maxX)) + 1;
    if (ylo < static_cast<i32>(y_min)) ylo = static_cast<i32>(y_min);
    if (yhi > static_cast<i32>(y_max) + 1) yhi = static_cast<i32>(y_max) + 1;
    if (xlo < static_cast<i32>(x_min)) xlo = static_cast<i32>(x_min);
    if (xhi > static_cast<i32>(x_max) + 1) xhi = static_cast<i32>(x_max) + 1;
    VERTEX point;
    f32 lambda[3];
    for (i32 y = ylo; y < yhi; y++) {
        for (i32 x = xlo; x < xhi; x++) {
            const f32 sample_x = x + sample_offset, sample_y = y + sample_offset;
            const f32 edge0 = DX01 * (sample_y - AY0) - DY01 * (sample_x - AX0);
            const f32 edge1 = DX12 * (sample_y - AY1) - DY12 * (sample_x - AX1);
            const f32 edge2 = DX20 * (sample_y - AY2) - DY20 * (sample_x - AX2);
            if (!((top_left0 ? edge0 >= 0.0f : edge0 > 0.0f) &&
                  (top_left1 ? edge1 >= 0.0f : edge1 > 0.0f) &&
                  (top_left2 ? edge2 >= 0.0f : edge2 > 0.0f))) continue;
            point.x = sample_x;
            point.y = sample_y;
            {
                compute_barycentric(cross_product_z, &point, v0, v1, v2, lambda);

                i32 px = x, py = y;
                if (px < 0 || px >= 640 || py < 0 || py >= 480) continue;
                if (uclip_mode) { // User Tile Clip: 2=keep inside the rect, 3=keep outside it (sec. 3.4.9.1)
                    bool inside = px >= uclip_x0 && px <= uclip_x1 && py >= uclip_y0 && py <= uclip_y1;
                    if (uclip_mode == 2 ? !inside : inside) continue;
                }
                f32 z_mul = (lambda[0] * v0->z) + (lambda[1] * v1->z) + (lambda[2] * v2->z);
                f32 &stored_z = depth_buf[py * 640 + px];
                if (!depth_test(depth_cmp, z_mul, stored_z)) continue;

                f32 inv_z = z_mul != 0.0f ? 1.0f / z_mul : 0.0f;
                pix_r = COL01((lambda[0] * v0->r * v0->z + lambda[1] * v1->r * v1->z + lambda[2] * v2->r * v2->z) * inv_z);
                pix_g = COL01((lambda[0] * v0->g * v0->z + lambda[1] * v1->g * v1->z + lambda[2] * v2->g * v2->z) * inv_z);
                pix_b = COL01((lambda[0] * v0->b * v0->z + lambda[1] * v1->b * v1->z + lambda[2] * v2->b * v2->z) * inv_z);
                pix_a = COL01((lambda[0] * v0->a * v0->z + lambda[1] * v1->a * v1->z + lambda[2] * v2->a * v2->z) * inv_z);
                if (tex_on) {
                    f32 u_times_z = (lambda[0] * v0->u * v0->z) + (lambda[1] * v1->u * v1->z) + (lambda[2] * v2->u * v2->z);
                    f32 v_times_z = (lambda[0] * v0->v * v0->z) + (lambda[1] * v1->v * v1->z) + (lambda[2] * v2->v * v2->z);
                    u_mul = u_times_z * inv_z;
                    v_mul = v_times_z * inv_z;
                    f32 tex[4];
                    sample_texture_f<do_debug>(u_mul * tex_w, v_mul * tex_h, tex);
                    f32 tex_a = tex[0], tex_r = tex[1], tex_g = tex[2], tex_b = tex[3];
                    if (tex_fmt == 4) { // Bump map (sec. 3.4.7.3.1): texel = normal angles S/R; offset colour = light K1K2K3Q.
                        constexpr f32 HALF_PI = 1.57079632679f, TWO_PI = 6.28318530718f;
                        // texel decoded as 4444: S byte = A,R nibbles; R byte = G,B nibbles
                        f32 s_angle = HALF_PI * (tex_a * 15.0f * 16.0f + tex_r * 15.0f) / 255.0f; // S: 0..90 deg
                        f32 r_angle = TWO_PI * (tex_g * 15.0f * 16.0f + tex_b * 15.0f) / 255.0f; // R: 0..360 deg
                        f32 K1 = lambda[0] * v0->offset.a + lambda[1] * v1->offset.a + lambda[2] * v2->offset.a; // 1-strength
                        f32 K2 = lambda[0] * v0->offset.r + lambda[1] * v1->offset.r + lambda[2] * v2->offset.r; // strength*sin(t')
                        f32 K3 = lambda[0] * v0->offset.g + lambda[1] * v1->offset.g + lambda[2] * v2->offset.g; // strength*cos(t')
                        f32 Q = lambda[0] * v0->offset.b + lambda[1] * v1->offset.b + lambda[2] * v2->offset.b; // light rotation
                        f32 brightness = K1 + K2 * sinf(s_angle) + K3 * cosf(s_angle) * cosf(r_angle - TWO_PI * Q); // brightness I
                        tex_a = brightness < 0.0f ? 0.0f : brightness > 1.0f ? 1.0f : brightness; // in alpha; RGB fixed white
                        tex_r = tex_g = tex_b = 1.0f;
                    }
                    switch (tex_shading) {
                        case 0: pix_r = tex_r; pix_g = tex_g; pix_b = tex_b; pix_a = tex_a; break; // decal
                        case 1: pix_r = tex_r * pix_r; pix_g = tex_g * pix_g; pix_b = tex_b * pix_b; pix_a = tex_a; break; // modulate
                        case 2: pix_r = tex_r * tex_a + pix_r * (1.0f - tex_a); // decal alpha
                                pix_g = tex_g * tex_a + pix_g * (1.0f - tex_a);
                                pix_b = tex_b * tex_a + pix_b * (1.0f - tex_a);
                                break;
                        default: pix_r = tex_r * pix_r; pix_g = tex_g * pix_g; pix_b = tex_b * pix_b; pix_a = tex_a * pix_a; break; // modulate alpha
                    }
                }
                if (poly_offset && tex_fmt != 4) { // sec. 3.7.9.2: PIX_RGB += OFFSET_RGB; bump uses offset as K1K2K3Q
                    pix_r = COL01(pix_r + lambda[0] * v0->offset.r + lambda[1] * v1->offset.r + lambda[2] * v2->offset.r);
                    pix_g = COL01(pix_g + lambda[0] * v0->offset.g + lambda[1] * v1->offset.g + lambda[2] * v2->offset.g);
                    pix_b = COL01(pix_b + lambda[0] * v0->offset.b + lambda[1] * v1->offset.b + lambda[2] * v2->offset.b);
                }
                if (fog_ctrl != 2) { // fog (sec. 3.4.8): fc 0=table RGB, 1=vertex RGB, 3=table alpha
                    f32 fog_amount = (fog_ctrl == 1)
                        ? COL01(lambda[0] * v0->offset.a + lambda[1] * v1->offset.a + lambda[2] * v2->offset.a)
                        : fog_coef(z_mul, FOG_DENSITY.u, FOG_TABLE);
                    if (fog_ctrl == 3) {
                        pix_a = COL01(fog_amount);
                    } else if (fog_amount > 0.0f) {
                        f32 fog_r = ((fog_col >> 16) & 0xFF) / 255.0f, fog_g = ((fog_col >> 8) & 0xFF) / 255.0f, fog_b = (fog_col & 0xFF) / 255.0f;
                        pix_r += (fog_r - pix_r) * fog_amount;
                        pix_g += (fog_g - pix_g) * fog_amount;
                        pix_b += (fog_b - pix_b) * fog_amount;
                    }
                }
                if (alpha_test && pix_a < alpha_ref) continue;
                if (blend_on) blend_pixel<do_debug>(px, py, pix_r, pix_g, pix_b, pix_a);
                else fb_write_pixel<do_debug>(px, py, pix_a, pix_r, pix_g, pix_b);
                if constexpr (do_debug) if (render_dbg.cur_pixel) render_dbg.cur_pixel[py * 640 + px] = render_dbg.cur_idx;
                if (depth_write) stored_z = z_mul;
            }
        }
    }
}


void core::ingest_tri(VERTEX *v0, VERTEX *v1, VERTEX *v2) {
    if (ta.list_type > HPL_punchthru) return;
    auto &list_p = ta.poly_lists[ta.list_type].push();
    ta.cur_poly.num_vtx = 3;
    list_p.copy(ta.cur_poly);
    list_p.vtx[0].copy(v0);
    list_p.vtx[1].copy(v1);
    list_p.vtx[2].copy(v2);
    list_p.num_vtx = 3;
    for (u32 i = 0; i < 3; i++) {
        auto &vertex = list_p.vtx[i];
        vertex.a = COL01(vertex.a);
        vertex.r = COL01(vertex.r);
        vertex.g = COL01(vertex.g);
        vertex.b = COL01(vertex.b);
    }
}

void core::ingest_quad(VERTEX *v0, VERTEX *v1, VERTEX *v2, VERTEX *v3) {
    ingest_tri(v0, v1, v2);
    ingest_tri(v0, v2, v3);
}


void core::end_parse() {
    if (ta.vtx_list.size() < 3) return;
    if (ta.vtx_list.size() == 3) {
        ingest_tri(&ta.vtx_list[0], &ta.vtx_list[1], &ta.vtx_list[2]);
        return;
    }
    if (ta.end_of_strip) {
        auto *v0 = &ta.vtx_list[0];
        auto *v1 = &ta.vtx_list[1];
        for (u32 i = 2; i < ta.vtx_list.size(); i++) {
            auto *v2 = &ta.vtx_list[i];
            // Triangle strip: consecutive triangles alternate winding.
            if (i & 1) ingest_tri(v1, v0, v2);
            else ingest_tri(v0, v1, v2);
            v0 = v1;
            v1 = v2;
        }
        return;
    }
    if (ta.vtx_list.size() % 4 == 0) {
        for (u32 i = 0; i < ta.vtx_list.size() - 3; i += 4) {
            ingest_quad(&ta.vtx_list[i], &ta.vtx_list[i + 1], &ta.vtx_list[i + 2], &ta.vtx_list[i + 3]);
        }
    }
    else {
        if (ta.vtx_list.size() % 3 != 0) {
            printf("\nWARN NON-STRIP NON-ARRAY POLY DATA! %ld", ta.vtx_list.size());
            return;
        }
        for (u32 i = 0; i < ta.vtx_list.size() - 2; i += 3) {
            ingest_tri(&ta.vtx_list[i], &ta.vtx_list[i + 1], &ta.vtx_list[i + 2]);
        }
    }
}

void core::scanout_geometry(u32 &width_px, u32 &height, u32 &line_gap) const {
    static constexpr u32 px_size[4] = {2, 2, 3, 4};
    const u32 px_stride = px_size[FB_R_CTRL.fb_depth];
    // FB_R_SIZE.fb_x_size is the line length in 32-bit words, not pixels
    width_px = (FB_R_SIZE.fb_x_size + 1) * 4 / px_stride;
    // FB_R_SIZE.fb_modulus is the inter-line gap in 32-bit words. In interlaced mode the SPG reads
    // every other RAM line per field.
    line_gap = (FB_R_SIZE.fb_modulus - 1) * 4;
    height = FB_R_SIZE.fb_y_size + 1;
    if (SPG_CONTROL.interlace) {
        line_gap = 0;
        height *= 2;
    }
    if (height > 480) height = 480;
    if (width_px > 640) width_px = 640;
}

void core::note_scanout_size() {
    u32 width_px, height, line_gap;
    scanout_geometry(width_px, height, line_gap);
    display->cur_output_width = width_px;
    display->cur_output_height = height;
}

void core::copy_fb() {
    u32 *where = cur_output;
    u32 addr = FB_R_SOF1.field << 2; // 32-bit-area byte address
    static constexpr u32 px_size[4] = {2, 2, 3, 4};
    u32 px_stride = px_size[FB_R_CTRL.fb_depth];
    u32 width_px, height, line_gap;
    scanout_geometry(width_px, height, line_gap);
    display->cur_output_width = width_px;
    display->cur_output_height = height;
    touch_area32(addr & 0x7FFFFC, std::min((addr & 0x7FFFFC) + height * (width_px * px_stride + line_gap) + 4, 0x80'0000u));

    u32 *out;
    for (u32 y = 0; y < height; y++) {
        out = (where + (y * 640));
        for (u32 x = 0; x < width_px; x++) {
            u32 r, g, b;
            u32 pixel;
            // 555/565 -> 888: the DC fills the missing low bits with FB_R_CTRL.fb_concat,
            // the 6-bit green gets fb_concat>>1.
            const u32 concat = FB_R_CTRL.fb_concat & 7;
            switch (FB_R_CTRL.fb_depth) {
                case 0: // 555: R high [14:10], B low [4:0]
                    pixel = cR32(RAM, pvr_map32(addr));
                    r = (((pixel >> 10) & 0x1F) << 3) | concat;
                    g = (((pixel >> 5) & 0x1F) << 3) | concat;
                    b = ((pixel & 0x1F) << 3) | concat;
                    break;
                case 1: // 565: R high [15:11], B low [4:0]
                    pixel = cR32(RAM, pvr_map32(addr));
                    r = (((pixel >> 11) & 0x1F) << 3) | concat;
                    g = (((pixel >> 5) & 0x3F) << 2) | (concat >> 1);
                    b = ((pixel & 0x1F) << 3) | concat;
                    break;
                case 2: { // 888 PACKED: 3-byte pixels, so addr cycles through all four word alignments and
                    u32 word_addr = addr & ~3u;
                    u64 pair = static_cast<u64>(cR32(RAM, pvr_map32(word_addr)))
                             | (static_cast<u64>(cR32(RAM, pvr_map32(word_addr + 4))) << 32);
                    pixel = static_cast<u32>(pair >> ((addr & 3u) * 8));
                    b = pixel & 0xFF;
                    g = (pixel >> 8) & 0xFF;
                    r = (pixel >> 16) & 0xFF;
                    break; }
                case 3: // 0888
                    pixel = cR32(RAM, pvr_map32(addr));
                    b = pixel & 0xFF;
                    g = (pixel >> 8) & 0xFF;
                    r = (pixel >> 16) & 0xFF;
                    break;
            }

            *out = (r << 0) | (g << 8) | (b << 16) | 0xFF000000;
            addr += px_stride;
            out++;
        }
        addr += line_gap;
    }
}


const u32 *core::scanout_buffer(u32 &w, u32 &h) {
    w = display ? display->cur_output_width : 0;
    h = display ? display->cur_output_height : 0;
    return cur_output;
}

static inline i32 dither4(i32 x, i32 y) {
    static const i32 bayer[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
    return bayer[(y & 3) * 4 + (x & 3)];
}

static inline u32 pack565_dithered(i32 x, i32 y, f32 r, f32 g, f32 b) {
    f32 dither = dither4(x, y);
    i32 red8 = CLAMP(static_cast<i32>(r * 255.0f + (dither * 0.5f)), 0, 255);
    i32 green8 = CLAMP(static_cast<i32>(g * 255.0f + (dither * 0.25f)), 0, 255);
    i32 blue8 = CLAMP(static_cast<i32>(b * 255.0f + (dither * 0.5f)), 0, 255);
    return ((red8 >> 3) << 11) | ((green8 >> 2) << 5) | (blue8 >> 3); // DC FB RGB565: R high [15:11], B low [4:0]
}

static inline f32 blend_coef(u32 instr, f32 src_alpha, f32 dst_alpha, f32 other) {
    switch (instr) {
        case 0: return 0.0f; // zero
        case 1: return 1.0f; // one
        case 2: return other; // other color
        case 3: return 1.0f - other;
        case 4: return src_alpha; // src alpha
        case 5: return 1.0f - src_alpha;
        case 6: return dst_alpha; // dst alpha
        case 7: return 1.0f - dst_alpha;
    }
    return 0.0f;
}

// The scanout framebuffer lives in the 32-bit-area interleave. A render-to-texture target,
// FB_W_SOF1 bit 24 set, is written linearly into VRAM instead.
static inline u32 fb_map(u32 fb_sof, u32 byte_addr) {
    return (fb_sof & 0x0100'0000u) ? (byte_addr & 0x7F'FFFFu) : pvr_map32(byte_addr);
}

void core::setpix_rgb565(i32 x, i32 y, f32 r, f32 g, f32 b) {
    if ((x < x_min) || (x > x_max) || (y < y_min) || (y > y_max)) return;
    u32 base = FB_W_SOF1.u + (y * (FB_W_LINESTRIDE.u) * 8) + (x * 2);
    cW16(RAM, fb_map(FB_W_SOF1.u, base), pack565_dithered(x, y, r, g, b));
}

static inline u32 fb_bpp(u32 mode) {
    static const u8 pixel_bytes[8] = {2, 2, 2, 2, 3, 4, 4, 2};
    return pixel_bytes[mode & 7];
}

// Write one framebuffer pixel in the live FB_W_CTRL.fb_packmode. 16-bit modes are R-high/B-low (like
// copy_fb/setpix_rgb565, matches HW + texture decode); 24/32-bit are B-low-byte/G/R/(K|A)-high. VRAM is
// addressed through fb_map (32-bit interleave for scanout, linear for an RTT target). fb_dither only applies to 565 (mode 1).
template<bool do_debug>
void core::fb_write_pixel(i32 x, i32 y, f32 a, f32 r, f32 g, f32 b) {
    if (x < 0 || x >= 640 || y < 0 || y >= 480) return;
    if constexpr (do_debug) {
        if (sw_inspect_out) {
            auto to_byte = [](f32 value) {
                i32 scaled = static_cast<i32>(value * 255.0f + 0.5f);
                return static_cast<u32>(scaled < 0 ? 0 : scaled > 255 ? 255 : scaled);
            };
            sw_inspect_out[y * 640 + x] = 0xFF000000u | (to_byte(b) << 16) | (to_byte(g) << 8) | to_byte(r);
            return;
        }
    }
    const u32 mode = FB_W_CTRL.fb_packmode & 7;
    const u32 base = FB_W_SOF1.u + static_cast<u32>(y) * (FB_W_LINESTRIDE.u * 8) + static_cast<u32>(x) * fb_bpp(mode);
    auto to_byte = [](f32 value) {
        i32 scaled = static_cast<i32>(value * 255.0f + 0.5f);
        return static_cast<u32>(scaled < 0 ? 0 : scaled > 255 ? 255 : scaled);
    };
    if (mode == 1 && FB_W_CTRL.fb_dither) {
        cW16(RAM, fb_map(FB_W_SOF1.u, base), pack565_dithered(x, y, r, g, b));
        return;
    }
    if (mode <= 3) {
        const u32 R = to_byte(r), G = to_byte(g), B = to_byte(b), A = to_byte(a);
        u16 packed;
        switch (mode) {
            case 0: packed = static_cast<u16>(((FB_W_CTRL.fb_kval & 0x80) ? 0x8000u : 0u) | ((R >> 3) << 10) | ((G >> 3) << 5) | (B >> 3)); break; // 0555 KRGB
            case 1: packed = static_cast<u16>(((R >> 3) << 11) | ((G >> 2) << 5) | (B >> 3)); break; // 565
            case 2: packed = static_cast<u16>(((A >> 4) << 12) | ((R >> 4) << 8) | ((G >> 4) << 4) | (B >> 4)); break; // 4444 ARGB
            default: packed = static_cast<u16>(((A >= 128) ? 0x8000u : 0u) | ((R >> 3) << 10) | ((G >> 3) << 5) | (B >> 3)); break; // 1555 ARGB
        }
        cW16(RAM, fb_map(FB_W_SOF1.u, base), packed);
    } else if (mode == 4) { // 888 24-bit packed: 3-byte pixels straddle the 4-byte interleave words
        const u32 word_addr = base & ~3u, shift = (base & 3u) * 8;
        u64 pair = static_cast<u64>(cR32(RAM, fb_map(FB_W_SOF1.u, word_addr)))
                 | (static_cast<u64>(cR32(RAM, fb_map(FB_W_SOF1.u, word_addr + 4))) << 32);
        const u64 packed_pixel = static_cast<u64>(to_byte(b) | (to_byte(g) << 8) | (to_byte(r) << 16));
        pair = (pair & ~(0xFF'FFFFull << shift)) | (packed_pixel << shift);
        cW32(RAM, fb_map(FB_W_SOF1.u, word_addr), static_cast<u32>(pair));
        if (shift > 8) cW32(RAM, fb_map(FB_W_SOF1.u, word_addr + 4), static_cast<u32>(pair >> 32));
    } else { // 0888 KRGB / 8888 ARGB
        const u32 high_byte = (mode == 6) ? to_byte(a) : (FB_W_CTRL.fb_kval & 0xFF);
        cW32(RAM, fb_map(FB_W_SOF1.u, base), to_byte(b) | (to_byte(g) << 8) | (to_byte(r) << 16) | (high_byte << 24));
    }
}

template<bool do_debug>
void core::fb_read_pixel(i32 x, i32 y, f32 &a, f32 &r, f32 &g, f32 &b) {
    if constexpr (do_debug) {
        if (sw_inspect_out) {
            u32 pixel = (x >= 0 && x < 640 && y >= 0 && y < 480) ? sw_inspect_out[y * 640 + x] : 0;
            a = 1.0f;
            r = (pixel & 0xFF) / 255.f;
            g = ((pixel >> 8) & 0xFF) / 255.f;
            b = ((pixel >> 16) & 0xFF) / 255.f;
            return;
        }
    }
    const u32 mode = FB_W_CTRL.fb_packmode & 7;
    const u32 base = FB_W_SOF1.u + static_cast<u32>(y) * (FB_W_LINESTRIDE.u * 8) + static_cast<u32>(x) * fb_bpp(mode);
    a = 1.0f;
    if (mode <= 3) {
        u32 pixel = cR16(RAM, fb_map(FB_W_SOF1.u, base));
        switch (mode) {
            case 0: r = ((pixel >> 10) & 0x1F) / 31.f; g = ((pixel >> 5) & 0x1F) / 31.f; b = (pixel & 0x1F) / 31.f; break;
            case 1: r = ((pixel >> 11) & 0x1F) / 31.f; g = ((pixel >> 5) & 0x3F) / 63.f; b = (pixel & 0x1F) / 31.f; break;
            case 2: a = ((pixel >> 12) & 0xF) / 15.f; r = ((pixel >> 8) & 0xF) / 15.f; g = ((pixel >> 4) & 0xF) / 15.f; b = (pixel & 0xF) / 15.f; break;
            default: a = (pixel & 0x8000) ? 1.f : 0.f; r = ((pixel >> 10) & 0x1F) / 31.f; g = ((pixel >> 5) & 0x1F) / 31.f; b = (pixel & 0x1F) / 31.f; break;
        }
    } else if (mode == 4) { // 888 24-bit packed
        const u32 word_addr = base & ~3u, shift = (base & 3u) * 8;
        const u64 pair = static_cast<u64>(cR32(RAM, fb_map(FB_W_SOF1.u, word_addr)))
                       | (static_cast<u64>(cR32(RAM, fb_map(FB_W_SOF1.u, word_addr + 4))) << 32);
        const u32 v24 = static_cast<u32>(pair >> shift);
        b = (v24 & 0xFF) / 255.f;
        g = ((v24 >> 8) & 0xFF) / 255.f;
        r = ((v24 >> 16) & 0xFF) / 255.f;
    } else {
        u32 pixel = cR32(RAM, fb_map(FB_W_SOF1.u, base));
        b = (pixel & 0xFF) / 255.f;
        g = ((pixel >> 8) & 0xFF) / 255.f;
        r = ((pixel >> 16) & 0xFF) / 255.f;
        if (mode == 6) a = ((pixel >> 24) & 0xFF) / 255.f;
    }
}

// DST:= SRC*BlendFunc + DST*BlendFunc, all 0..1
template<bool do_debug>
void core::blend_pixel(i32 x, i32 y, f32 src_r, f32 src_g, f32 src_b, f32 src_a) {
    if ((x < x_min) || (x > x_max) || (y < y_min) || (y > y_max)) return;
    if (modvol_t_active && (modvol_t_buf[y * 640 + x] & 1)) {
        src_r *= modvol_t_scale;
        src_g *= modvol_t_scale;
        src_b *= modvol_t_scale;
    }
    f32 dst_a, dst_r, dst_g, dst_b;
    fb_read_pixel<do_debug>(x, y, dst_a, dst_r, dst_g, dst_b);

    f32 r = src_r * blend_coef(blend_src, src_a, dst_a, dst_r) + dst_r * blend_coef(blend_dst, src_a, dst_a, src_r);
    f32 g = src_g * blend_coef(blend_src, src_a, dst_a, dst_g) + dst_g * blend_coef(blend_dst, src_a, dst_a, src_g);
    f32 b = src_b * blend_coef(blend_src, src_a, dst_a, dst_b) + dst_b * blend_coef(blend_dst, src_a, dst_a, src_b);
    fb_write_pixel<do_debug>(x, y, src_a, r, g, b);
}

void core::rasterize_modvol(VERTEX *v0, VERTEX *v1, VERTEX *v2, bool or_mode) {
    f32 minX = MAX(MIN3(v0->x, v1->x, v2->x), x_min);
    f32 maxX = MIN(MAX3(v0->x, v1->x, v2->x), x_max);
    f32 minY = MAX(MIN3(v0->y, v1->y, v2->y), y_min);
    f32 maxY = MIN(MAX3(v0->y, v1->y, v2->y), y_max);
    if (minX > maxX || minY > maxY) return;
    f32 cross_z = cpz(v0, v1, v2);
    if (cross_z < 0) {
        VERTEX *saved_v0 = v0;
        v0 = v1;
        v1 = saved_v0;
        cross_z = cpz(v0, v1, v2);
    }
    VERTEX point;
    f32 lambda[3];
    for (i32 y = static_cast<i32>(floor(minY)); y < static_cast<i32>(ceil(maxY)); y++) {
        for (i32 x = static_cast<i32>(floor(minX)); x < static_cast<i32>(ceil(maxX)); x++) {
            if (x < 0 || x >= 640 || y < 0 || y >= 480) continue;
            point.x = x + 0.5f;
            point.y = y + 0.5f;
            if (!is_inside_triangle(&point, v0, v1, v2)) continue;
            compute_barycentric(cross_z, &point, v0, v1, v2, lambda);
            f32 z = lambda[0] * v0->z + lambda[1] * v1->z + lambda[2] * v2->z;
            if (z >= depth_buf[y * 640 + x]) {
                if (or_mode) modvol_buf[y * 640 + x] |= 0b10;
                else modvol_buf[y * 640 + x] ^= 0b10;
            }
        }
    }
}

// Opaque modifier volumes, list 1: Inclusion 1=OR, exclusion 2=AND ~state at the volume's last
// polygon, Volume Instruction in isp_tsp_word.depth_compare_mode. TA global modifier-volume
// headers define parameter groups; the Volume bit chooses closed-volume XOR versus open-volume OR.
void core::compute_modvol_area(std::span<POLY> mvlist, std::vector<MODVOL_GROUP> &groups) {
    memset(modvol_buf, 0, 640 * 480);

    std::vector<MODVOL_GROUP> fallback;
    if (groups.empty() && !mvlist.empty()) {
        fallback.push_back({0, 0, static_cast<u32>(mvlist.size()), mvlist[0].pcw, mvlist[0].isp_tsp_word});
    }
    auto &use_groups = groups.empty() ? fallback : groups;

    for (auto &group : use_groups) {
        u32 end = group.first + group.count;
        if (group.first >= mvlist.size()) continue;
        if (end > mvlist.size()) end = static_cast<u32>(mvlist.size());
        u32 instr = group.isp.depth_compare_mode; // 1 = Inside-Last, 2 = Outside-Last
        bool or_mode = !group.pcw.volume && instr > 0;
        for (u32 j = group.first; j < end; j++) {
            auto &poly = mvlist[j];
            const auto &a = poly.vtx[0], &b = poly.vtx[1], &c = poly.vtx[2];
            f32 area = (a.x - c.x) * (b.y - c.y) - (a.y - c.y) * (b.x - c.x);
            if (cull_tri(area, group.isp.culling_mode)) continue;
            rasterize_modvol(&poly.vtx[0], &poly.vtx[1], &poly.vtx[2], or_mode);
        }
        if (instr != 1 && instr != 2) continue;
        for (i32 i = 0; i < 640 * 480; i++) {
            u8 area = modvol_buf[i] & 1, state = (modvol_buf[i] >> 1) & 1;
            modvol_buf[i] = (instr == 1) ? (area | state) : (area & (state ^ 1));
        }
    }
}

template<bool do_debug>
void core::apply_modvols_sw(std::span<POLY> mvlist, std::vector<MODVOL_GROUP> &groups) {
    if (mvlist.empty()) return;
    compute_modvol_area(mvlist, groups);
    const f32 scale = (FPU_SHAD_SCALE.scale & 0xFF) / 256.0f; // 8-bit shadow multiplier
    for (i32 y = static_cast<i32>(y_min); y <= static_cast<i32>(y_max); y++) {
        for (i32 x = static_cast<i32>(x_min); x <= static_cast<i32>(x_max); x++) {
            if (!(modvol_buf[y * 640 + x] & 1)) continue;
            f32 a, r, g, b;
            fb_read_pixel<do_debug>(x, y, a, r, g, b);
            fb_write_pixel<do_debug>(x, y, a, r * scale, g * scale, b * scale);
        }
    }
}

void core::prep_modvol_translu(std::span<POLY> mvlist, std::vector<MODVOL_GROUP> &groups) {
    modvol_t_active = false;
    if (mvlist.empty()) return;
    compute_modvol_area(mvlist, groups);
    memcpy(modvol_t_buf, modvol_buf, 640 * 480);
    modvol_t_scale = (FPU_SHAD_SCALE.scale & 0xFF) / 256.0f;
    modvol_t_active = true;
}

// DC stores a twiddled pyramid 1x1->full
void core::set_mip_level(u32 level) {
    if (level > tex_mi) level = tex_mi;
    u32 idx = tex_mi - level;
    tex_w = tex_h = (1u << tex_mi) >> level;
    if (tex_vq) tex_vq_idx_base = tex_cb_base + VQMipPoint[idx];
    else tex_base = tex_cb_base + OtherMipPoint[idx] * tex_bpp / 8;
}

// TSP address mode: clamp overrides mirror overrides plain repeat.
static inline i32 tex_wrap(i32 coord, u32 dim, bool clamp, bool flip) {
    if (clamp) return coord < 0 ? 0 : coord >= static_cast<i32>(dim) ? static_cast<i32>(dim) - 1 : coord;
    const u32 mask = dim - 1;
    if (flip) {
        u32 cycle = static_cast<u32>(coord) & ((dim << 1) - 1);
        return (cycle & dim) ? static_cast<i32>(mask - (cycle & mask)) : static_cast<i32>(cycle & mask);
    }
    return static_cast<i32>(static_cast<u32>(coord) & mask); // repeat
}

template<bool do_debug>
void core::sample_texture(i32 tx, i32 ty, f32 *out_argb) {
    tx = tex_wrap(tx, tex_w, tex_clamp_u, tex_flip_u);
    ty = tex_wrap(ty, tex_h, tex_clamp_v, tex_flip_v);
    if (tex_fmt == 5 || tex_fmt == 6) { // Pal4 / Pal8: twiddled index -> CLUT bank in PALETTE_RAM
        u32 off = twiddle(tx, ty, tex_w, tex_h);
        u32 palette_index;
        if (tex_fmt == 6) { // Pal8: 1 byte/texel, pal_select[5:4] = 256-entry bank
            palette_index = (((tex_pal & 0x30) << 4) | static_cast<u32>(tex_R8<do_debug>(tex_base + off))) & 0x3FF;
        } else { // Pal4: 1 nibble/texel, pal_select = 16-entry bank
            u32 byte = static_cast<u32>(tex_R8<do_debug>(tex_base + (off >> 1)));
            palette_index = ((tex_pal << 4) | ((byte >> ((off & 1) * 4)) & 0xF)) & 0x3FF;
        }
        u32 entry = pal_entry<do_debug>(palette_index);
        switch (pal_ctrl_reg<do_debug>() & 3) { // CLUT entry format
            case 0: out_argb[0] = (entry & 0x8000) ? 1.f : 0.f; out_argb[1] = ((entry >> 10) & 0x1F) / 31.f; out_argb[2] = ((entry >> 5) & 0x1F) / 31.f; out_argb[3] = (entry & 0x1F) / 31.f; break; // 1555
            case 1: out_argb[0] = 1.f; out_argb[1] = ((entry >> 11) & 0x1F) / 31.f; out_argb[2] = ((entry >> 5) & 0x3F) / 63.f; out_argb[3] = (entry & 0x1F) / 31.f; break; // 565
            case 2: out_argb[0] = ((entry >> 12) & 0xF) / 15.f; out_argb[1] = ((entry >> 8) & 0xF) / 15.f; out_argb[2] = ((entry >> 4) & 0xF) / 15.f; out_argb[3] = (entry & 0xF) / 15.f; break; // 4444
            default: out_argb[0] = ((entry >> 24) & 0xFF) / 255.f; out_argb[1] = ((entry >> 16) & 0xFF) / 255.f; out_argb[2] = ((entry >> 8) & 0xFF) / 255.f; out_argb[3] = (entry & 0xFF) / 255.f; break; // 8888
        }
        return;
    }
    if (tex_fmt == 3) { // YUV422: texel pair shares U,V; even=[Y0|U], odd=[Y1|V]. CAN be VQ.
        u32 even_texel, odd_texel;
        if (tex_vq) { // VQ-YUV422: even/odd of the pair share one 2x2 codebook block
            u32 idx = static_cast<u32>(tex_R8<do_debug>(tex_vq_idx_base + twiddle(static_cast<u32>(tx) >> 1, static_cast<u32>(ty) >> 1, tex_w >> 1, tex_h >> 1)));
            u32 sub = static_cast<u32>(ty) & 1;
            even_texel = tex_R16<do_debug>(tex_base + idx * 8 + sub * 2);
            odd_texel = tex_R16<do_debug>(tex_base + idx * 8 + (sub | 2u) * 2);
        } else {
            i32 even_x = tx & ~1, odd_x = tx | 1;
            u32 even_offset = tex_twiddled ? twiddle(even_x, ty, tex_w, tex_h) : static_cast<u32>(ty) * tex_row_stride + even_x;
            u32 odd_offset = tex_twiddled ? twiddle(odd_x, ty, tex_w, tex_h) : static_cast<u32>(ty) * tex_row_stride + odd_x;
            even_texel = tex_R16<do_debug>(tex_base + even_offset * 2);
            odd_texel = tex_R16<do_debug>(tex_base + odd_offset * 2);
        }
        f32 Y = (tx & 1) ? (odd_texel >> 8) : (even_texel >> 8), r, g, b;
        yuv_to_rgb(Y, even_texel & 0xFF, odd_texel & 0xFF, r, g, b);
        out_argb[0] = 1.0f;
        out_argb[1] = r / 255.0f;
        out_argb[2] = g / 255.0f;
        out_argb[3] = b / 255.0f;
        return;
    }
    u32 texel;
    if (tex_vq) {
        // 2KB codebook (256 entries, each a twiddled 2x2 block of 16-bit texels) then a twiddled
        // (w/2 x h/2) map of 1-byte codebook indices. sub-texel = 2x2 twiddle of the low bits.
        u32 idx = static_cast<u32>(tex_R8<do_debug>(tex_vq_idx_base + twiddle(static_cast<u32>(tx) >> 1, static_cast<u32>(ty) >> 1, tex_w >> 1, tex_h >> 1)));
        u32 sub = (static_cast<u32>(ty) & 1) | ((static_cast<u32>(tx) & 1) << 1);
        texel = tex_R16<do_debug>(tex_base + idx * 8 + sub * 2);
    } else {
        u32 off = tex_twiddled ? twiddle(tx, ty, tex_w, tex_h) : static_cast<u32>(ty) * tex_row_stride + tx;
        texel = tex_R16<do_debug>(tex_base + off * 2);
    }
    switch (tex_fmt) {
        case 0: // ARGB1555
            out_argb[0] = (texel & 0x8000) ? 1.0f : 0.0f;
            out_argb[1] = ((texel >> 10) & 0x1F) / 31.0f;
            out_argb[2] = ((texel >> 5) & 0x1F) / 31.0f;
            out_argb[3] = (texel & 0x1F) / 31.0f;
            break;
        case 1: // RGB565
            out_argb[0] = 1.0f;
            out_argb[1] = ((texel >> 11) & 0x1F) / 31.0f;
            out_argb[2] = ((texel >> 5) & 0x3F) / 63.0f;
            out_argb[3] = (texel & 0x1F) / 31.0f;
            break;
        default: // ARGB4444
            out_argb[0] = ((texel >> 12) & 0xF) / 15.0f;
            out_argb[1] = ((texel >> 8) & 0xF) / 15.0f;
            out_argb[2] = ((texel >> 4) & 0xF) / 15.0f;
            out_argb[3] = (texel & 0xF) / 15.0f;
            break;
    }
}

template<bool do_debug>
void core::sample_texture_f(f32 fx, f32 fy, f32 *out_argb) {
    if (!tex_filter) {
        sample_texture<do_debug>(static_cast<i32>(fx), static_cast<i32>(fy), out_argb);
        return;
    }
    fx -= 0.5f;
    fy -= 0.5f;
    i32 x0 = static_cast<i32>(floorf(fx)), y0 = static_cast<i32>(floorf(fy));
    f32 dx = fx - static_cast<f32>(x0), dy = fy - static_cast<f32>(y0);
    f32 c00[4], c10[4], c01[4], c11[4];
    sample_texture<do_debug>(x0, y0, c00);
    sample_texture<do_debug>(x0 + 1, y0, c10);
    sample_texture<do_debug>(x0, y0 + 1, c01);
    sample_texture<do_debug>(x0 + 1, y0 + 1, c11);
    for (i32 i = 0; i < 4; i++)
        out_argb[i] = (c00[i] * (1 - dx) + c10[i] * dx) * (1 - dy)
                    + (c01[i] * (1 - dx) + c11[i] * dx) * dy;
}

void core::mark_framebuffer_written(u32 addr, u32 bytes) {
    if (addr & 0x01000000u) {
        mark_vram_written(addr, bytes);
        return;
    }
    // Each 4 MiB CPU bank interleaves four-byte words into the same 8 MiB RAM.
    while (bytes) {
        const u32 count = std::min(bytes, 0x400000u - (addr & 0x3fffffu));
        mark_vram_written(pvr_map32(addr & ~3u), ((count + (addr & 3) + 3) & ~3u) * 2);
        addr += count;
        bytes -= count;
    }
}

u32 core::framebuffer_pixel_bytes(u32 packmode) { return fb_bpp(packmode & 7); }

u32 core::framebuffer_bytes(u32 w, u32 h, u32 fb_stride, u32 packmode) {
    const u32 bpp = fb_bpp(packmode & 7);
    const u32 stride = fb_stride ? fb_stride : w * bpp;
    return w && h ? (h - 1) * stride + w * bpp : 0;
}

void core::write_framebuffer_rgba(const u32 *rgba, u32 w, u32 h, u32 fb_addr, u32 fb_stride, u32 packmode) {
    // The IP.BIN draws the SEGA splash over the boot's last render target.
    const u32 bytes = framebuffer_bytes(w, h, fb_stride, packmode);
    if (bytes && !(fb_addr & 0x0100'0000u) && cpu_wrote_range(fb_addr & 0x7F'FFFF, (fb_addr & 0x7F'FFFF) + bytes))
        return;
    store_framebuffer_rgba(rgba, w, h, fb_addr, fb_stride, packmode, FB_W_CTRL.fb_kval);
}

void core::store_framebuffer_rgba(const u32 *rgba, u32 w, u32 h, u32 fb_addr, u32 fb_stride, u32 packmode,
                                  u32 kval, u32 pitch) {
    if (!pitch) pitch = w;
    const u32 mode = packmode & 7;
    const u32 bpp = fb_bpp(mode);
    const u32 stride = fb_stride ? fb_stride : w * bpp;
    if (w && h) mark_framebuffer_written(fb_addr, (h - 1) * stride + w * bpp);
    if (mode == 4) { // 888 24-bit packed: 3-byte pixels straddle the 4-byte interleave words.
        u8 row[4096 * 3];
        const u32 row_bytes = w * 3 < sizeof(row) ? w * 3 : static_cast<u32>(sizeof(row));
        for (u32 y = 0; y < h; y++) {
            const u32 line = fb_addr + y * stride;
            for (u32 x = 0; x < row_bytes / 3; x++) {
                const u32 pixel = rgba[y * pitch + x];
                row[x * 3 + 0] = (pixel >> 16) & 0xFF; row[x * 3 + 1] = (pixel >> 8) & 0xFF; row[x * 3 + 2] = pixel & 0xFF; // B,G,R
            }
            u32 word_addr = line & ~3u;
            const u32 end = line + row_bytes;
            for (; word_addr < end; word_addr += 4) {
                u32 word;
                if (word_addr >= line && word_addr + 4 <= end) {
                    memcpy(&word, row + (word_addr - line), 4);
                } else {
                    word = static_cast<u32>(cR32(RAM, fb_map(fb_addr, word_addr)));
                    for (u32 b = 0; b < 4; b++) {
                        const u32 addr = word_addr + b;
                        if (addr >= line && addr < end)
                            word = (word & ~(0xFFu << (b * 8))) | (static_cast<u32>(row[addr - line]) << (b * 8));
                    }
                }
                cW32(RAM, fb_map(fb_addr, word_addr), word);
            }
        }
        return;
    }
    for (u32 y = 0; y < h; y++) {
        const u32 line = fb_addr + y * stride;
        for (u32 x = 0; x < w; x++) {
            const u32 pixel = rgba[y * pitch + x];
            const u32 R = pixel & 0xFF, G = (pixel >> 8) & 0xFF, B = (pixel >> 16) & 0xFF, A = (pixel >> 24) & 0xFF;
            const u32 base = line + x * bpp;
            if (mode <= 3) {
                u16 packed;
                switch (mode) {
                    case 0: packed = static_cast<u16>(((kval & 0x80) ? 0x8000u : 0u) | ((R >> 3) << 10) | ((G >> 3) << 5) | (B >> 3)); break; // 0555 KRGB
                    case 1: packed = static_cast<u16>(((R >> 3) << 11) | ((G >> 2) << 5) | (B >> 3)); break; // 565
                    case 2: packed = static_cast<u16>(((A >> 4) << 12) | ((R >> 4) << 8) | ((G >> 4) << 4) | (B >> 4)); break; // 4444 ARGB
                    default: packed = static_cast<u16>(((A >= 128) ? 0x8000u : 0u) | ((R >> 3) << 10) | ((G >> 3) << 5) | (B >> 3)); break; // 1555 ARGB
                }
                cW16(RAM, fb_map(fb_addr, base), packed);
            } else { // 0888 KRGB / 8888 ARGB
                const u32 high_byte = (mode == 6) ? A : (kval & 0xFF);
                cW32(RAM, fb_map(fb_addr, base), B | (G << 8) | (R << 16) | (high_byte << 24));
            }
        }
    }

}

void core::read_framebuffer_rgba(u32 *rgba, u32 w, u32 h, u32 fb_addr, u32 fb_stride, u32 packmode) {
    const u32 mode = packmode & 7;
    const u32 bpp = fb_bpp(mode);
    const u32 stride = fb_stride ? fb_stride : w * bpp;
    if (const u32 bytes = framebuffer_bytes(w, h, fb_stride, packmode)) {
        const u32 at = fb_addr & 0x7F'FFFCu;
        if (fb_addr & 0x0100'0000u) touch_linear(at, at + bytes + 4);
        else touch_area32(at, std::min(at + bytes + 4, 0x80'0000u));
    }
    for (u32 y = 0; y < h; y++) {
        const u32 line = fb_addr + y * stride;
        for (u32 x = 0; x < w; x++) {
            const u32 base = line + x * bpp;
            u32 R, G, B, A = 0xFF;
            if (mode <= 3) {
                const u32 pixel = cR16(RAM, fb_map(fb_addr, base));
                switch (mode) {
                    case 0: R = ((pixel >> 10) & 0x1F) << 3; G = ((pixel >> 5) & 0x1F) << 3; B = (pixel & 0x1F) << 3; break; // 0555
                    case 1: R = ((pixel >> 11) & 0x1F) << 3; G = ((pixel >> 5) & 0x3F) << 2; B = (pixel & 0x1F) << 3; break; // 565
                    case 2: A = ((pixel >> 12) & 0xF) << 4; R = ((pixel >> 8) & 0xF) << 4; G = ((pixel >> 4) & 0xF) << 4; B = (pixel & 0xF) << 4; break; // 4444
                    default: A = (pixel & 0x8000) ? 0xFF : 0; R = ((pixel >> 10) & 0x1F) << 3; G = ((pixel >> 5) & 0x1F) << 3; B = (pixel & 0x1F) << 3; break; // 1555
                }
            } else if (mode == 4) { // 888 24-bit packed
                const u32 word_addr = base & ~3u, shift = (base & 3u) * 8;
                const u64 pair = static_cast<u64>(cR32(RAM, fb_map(fb_addr, word_addr)))
                               | (static_cast<u64>(cR32(RAM, fb_map(fb_addr, word_addr + 4))) << 32);
                const u32 pixel = static_cast<u32>(pair >> shift);
                B = pixel & 0xFF;
                G = (pixel >> 8) & 0xFF;
                R = (pixel >> 16) & 0xFF;
            } else {
                const u32 pixel = cR32(RAM, fb_map(fb_addr, base));
                B = pixel & 0xFF;
                G = (pixel >> 8) & 0xFF;
                R = (pixel >> 16) & 0xFF;
                if (mode == 6) A = (pixel >> 24) & 0xFF;
            }
            rgba[y * w + x] = R | (G << 8) | (B << 16) | (A << 24);
        }
    }
}

void core::setup_setpix() {
    // FB_W_CTRL.fb_packmode: 0=0555 1=565 2=4444 3=1555 4=888 5=0888 6=8888.
    setpix = FB_W_CTRL.fb_packmode == 1 ? &core::setpix_rgb565 : &core::setpix_packmode;
}

void core::setpix_packmode(i32 x, i32 y, f32 r, f32 g, f32 b) {
    if ((x < x_min) || (x > x_max) || (y < y_min) || (y > y_max)) return;
    fb_write_pixel<false>(x, y, 1.0f, r, g, b);
}