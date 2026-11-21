
void core::process_global_pcw(PCW cmd) {
    if (cmd.group_en) {
        ta.global_params.strip_len = cmd.strip_len;
        ta.global_params.user_clip = cmd.user_clip;
    }
    ta.global_params.u = (ta.global_params.u & 0xFFFF0000) | cmd.u;
    update_poly_vertex_type();
}

// User Tile Clip mode: user_clip 0=off, 2=inside-enable, 3=outside-enable.
void core::capture_user_clip() {
    ta.cur_poly.user_clip_mode = static_cast<u8>(ta.global_params.user_clip);
    ta.cur_poly.clip_x0 = ta.uclip_x0;
    ta.cur_poly.clip_y0 = ta.uclip_y0;
    ta.cur_poly.clip_x1 = ta.uclip_x1;
    ta.cur_poly.clip_y1 = ta.uclip_y1;
}

u32 core::get_polygon_typenum(u8 wrd) {
    u8 masked = wrd & 0b1111101;
    switch (masked) {
        case 0b0000000:
        case 0b0000100:
        case 0b0000001:
        case 0b0000101: return 0; // PT 0
        case 0b0010000:
        case 0b0010100:
        case 0b0010001:
        case 0b0010101: return 0; // VT 1
        case 0b0100000:
        case 0b0100100:
        case 0b0100001:
        case 0b0100101: return 1; // VT 2
        case 0b0110000:
        case 0b0110100:
        case 0b0110001:
        case 0b0110101: return 0; // VT 2
        case 0b1000000:
        case 0b1000100:
        case 0b1000001:
        case 0b1000101: return 3; // VT 9
        case 0b1100000:
        case 0b1100100:
        case 0b1100001:
        case 0b1100101: return 4; // VT 10
        case 0b1110000:
        case 0b1110100:
        case 0b1110001:
        case 0b1110101: return 3; // VT 10
        case 0b0001000:
        case 0b0001100: return 0; // VT 3
        case 0b0001001:
        case 0b0001101: return 0; // VT 4
        case 0b0011000:
        case 0b0011100: return 0; // VT 5
        case 0b0011001:
        case 0b0011101: return 0; // VT 6
        case 0b0101000: return 1; // VT 7
        case 0b0101100: return 2; // VT 7
        case 0b0101001: return 1; // VT 8
        case 0b0101101: return 2; // VT 8
        case 0b0111000:
        case 0b0111100: return 0; // VT 7
        case 0b0111001:
        case 0b0111101: return 0; // VT 8
        case 0b1001000:
        case 0b1001100: return 3; // VT 11
        case 0b1001001:
        case 0b1001101: return 3; // VT 12
        case 0b1101000:
        case 0b1101100: return 4; // VT 13
        case 0b1101001:
        case 0b1101101: return 4; // VT 14
        case 0b1111000:
        case 0b1111100: return 3; // VT 13
        case 0b1111001:
        case 0b1111101: return 3; // VT 14
    }
    printf("\nBad polygon type!?!?!?");
    return 0;
}

u32 core::get_vertex_typenum(u8 wrd) {
    u8 masked = wrd & 0b1111101;
    switch (masked) {
        case 0b0000000:
        case 0b0000100:
        case 0b0000001:
        case 0b0000101: return 0; // PT 0
        case 0b0010000:
        case 0b0010100:
        case 0b0010001:
        case 0b0010101: return 1; // VT 1
        case 0b0100000:
        case 0b0100100:
        case 0b0100001:
        case 0b0100101: return 2; // VT 2
        case 0b0110000:
        case 0b0110100:
        case 0b0110001:
        case 0b0110101: return 2; // VT 2
        case 0b1000000:
        case 0b1000100:
        case 0b1000001:
        case 0b1000101: return 9; // VT 9
        case 0b1100000:
        case 0b1100100:
        case 0b1100001:
        case 0b1100101: return 10; // VT 10
        case 0b1110000:
        case 0b1110100:
        case 0b1110001:
        case 0b1110101: return 10; // VT 10
        case 0b0001000:
        case 0b0001100: return 3; // VT 3
        case 0b0001001:
        case 0b0001101: return 4; // VT 4
        case 0b0011000:
        case 0b0011100: return 5; // VT 5
        case 0b0011001:
        case 0b0011101: return 6; // VT 6
        case 0b0101000: return 7; // VT 7
        case 0b0101100: return 7; // VT 7
        case 0b0101001: return 8; // VT 8
        case 0b0101101: return 8; // VT 8
        case 0b0111000:
        case 0b0111100: return 7; // VT 7
        case 0b0111001:
        case 0b0111101: return 8; // VT 8
        case 0b1001000:
        case 0b1001100: return 11; // VT 11
        case 0b1001001:
        case 0b1001101: return 12; // VT 12
        case 0b1101000:
        case 0b1101100: return 13; // VT 13
        case 0b1101001:
        case 0b1101101: return 14; // VT 14
        case 0b1111000:
        case 0b1111100: return 13; // VT 13
        case 0b1111001:
        case 0b1111101: return 14; // VT 14
    }
    printf("\nBad vertex type!?!?!?");
    return 0;

}

u32 core::poly_size(u32 poly_kind) {
    switch (poly_kind) {
        case 0:
        case 1:
        case 3: return 32;
        case 2:
        case 4: return 64;
        default: break;
    }
    NOGOHERE;
}

u32 core::vertex_size(u32 vertex_kind) {
    switch (vertex_kind) {
        case 0:
        case 1:
        case 2:
        case 3:
        case 4:
        case 7:
        case 8:
        case 9:
        case 10: return 32;

        case 5:
        case 6:
        case 11:
        case 12:
        case 13:
        case 14: return 64;
        default: NOGOHERE;
    }
}

u32 core::get_sprite_typenum(u8 wrd) {
    return (wrd >> 3) & 1;
}

u32 core::sprite_vertex_size(u32 vertex_kind) {
    return 64;
}


u32 core::TA_cmd_len(PCW cmd) {
    switch (cmd.para_type) {
        case 0:
        case 1:
        case 2:
        case 3:
        case 5:
        case 6:
            return 32;

        case 4:
            return poly_size(get_polygon_typenum(cmd.u & 0xFF));

        case 7:
            if (ta.cur_poly.sprite) return 64;
            if (ta.list_type == 1 || ta.list_type == 3) return 64;
            return vertex_size(get_vertex_typenum(ta.global_params.u & 0xFF));
    }

    NOGOHERE;
}

void core::update_poly_vertex_type() {
    ta.poly_kind = get_polygon_typenum(ta.global_params.u & 0xFF);
    ta.vertex_kind = get_vertex_typenum(ta.global_params.u & 0xFF);
}

static inline f32 COL01(f32 f) {
    return CLAMP(f, 0.0f, 1.0f);
}

void core::parse_vertex(PCW cmd) {
    auto &v = ta.vtx_list.emplace_back();
    ta.end_of_strip = cmd.end_of_strip;
    switch (ta.vertex_kind) {
//#define VERTSCALE * .5f
#define VERTSCALE
        case 0: {
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[4]);
            v.x = (*p++)VERTSCALE;
            v.y = (*p++)VERTSCALE;
            v.z = *p++;
            u32 *c = reinterpret_cast<u32 *>(&ta.cmd_buffer[24]);
            v.a = ((*c >> 24) & 0xFF) / 255.0f;
            v.r = ((*c >> 16) & 0xFF) / 255.0f;
            v.g = ((*c >> 8) & 0xFF) / 255.0f;
            v.b = ((*c) & 0xFF) / 255.0f;
            return;
        }
        case 1: {
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[4]);
            v.x = (*p++)VERTSCALE;
            v.y = (*p++)VERTSCALE;
            v.z = *p++;
            //v.x /= 10;
            //v.y /= 10;
            v.a = COL01(*p++);
            v.r = COL01(*p++);
            v.g = COL01(*p++);
            v.b = COL01(*p++);
            return; }
        case 2: { // Non-textured, Intensity. rgb = face.rgb * sat; alpha = face.alpha
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[4]);
            v.x = (*p++)VERTSCALE;
            v.y = (*p++)VERTSCALE;
            v.z = *p++;
            f32 bi = COL01(*reinterpret_cast<f32 *>(&ta.cmd_buffer[24])); // BaseInt
            auto &f = ta.cur_poly.face;
            v.a = f.a;
            v.r = f.r * bi;
            v.g = f.g * bi;
            v.b = f.b * bi;
            return; }
        case 11: // Textured, Packed Color, Two Volumes: volume-0 layout == VT 3
        case 3: {
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[4]);
            v.x = (*p++)VERTSCALE;
            v.y = (*p++)VERTSCALE;
            v.z = *p++;
            v.u = *p++;
            v.v = *p++;
            u32 *c = reinterpret_cast<u32 *>(&ta.cmd_buffer[24]);
            v.a = ((*c >> 24) & 0xFF) / 255.0f;
            v.r = ((*c >> 16) & 0xFF) / 255.0f;
            v.g = ((*c >> 8) & 0xFF) / 255.0f;
            v.b = ((*c) & 0xFF) / 255.0f;
            c++;
            v.offset.a = ((*c >> 24) & 0xFF) / 255.0f;
            v.offset.r = ((*c >> 16) & 0xFF) / 255.0f;
            v.offset.g = ((*c >> 8) & 0xFF) / 255.0f;
            v.offset.b = ((*c) & 0xFF) / 255.0f;
            return;

        }
        case 12: // Textured, Packed Color, 16-bit UV, Two Volumes: volume-0 layout == VT 4
        case 4: { // Textured, packed color, 16-bit UV
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[4]);
            v.x = (*p++)VERTSCALE;
            v.y = (*p++)VERTSCALE;
            v.z = *p++;
            u32 uv = *reinterpret_cast<u32 *>(&ta.cmd_buffer[16]);
            u32 ub = uv & 0xFFFF0000, vb = uv << 16;
            v.u = *reinterpret_cast<f32 *>(&ub);
            v.v = *reinterpret_cast<f32 *>(&vb);
            u32 *c = reinterpret_cast<u32 *>(&ta.cmd_buffer[24]);
            v.a = ((*c >> 24) & 0xFF) / 255.0f;
            v.r = ((*c >> 16) & 0xFF) / 255.0f;
            v.g = ((*c >> 8) & 0xFF) / 255.0f;
            v.b = ((*c) & 0xFF) / 255.0f;
            c++;
            v.offset.a = ((*c >> 24) & 0xFF) / 255.0f;
            v.offset.r = ((*c >> 16) & 0xFF) / 255.0f;
            v.offset.g = ((*c >> 8) & 0xFF) / 255.0f;
            v.offset.b = ((*c) & 0xFF) / 255.0f;
            return;
        }
        case 13: // Textured, Intensity, Two Volumes: volume-0 layout == VT 7
        case 7: { // Textured, Intensity, 32-bit UV. rgb = face.rgb * sat; alpha = face.alpha
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[4]);
            v.x = (*p++)VERTSCALE;
            v.y = (*p++)VERTSCALE;
            v.z = *p++;
            v.u = *p++;
            v.v = *p++;
            f32 bi = COL01(*p++), oi = COL01(*p++);
            auto &f = ta.cur_poly.face;
            auto &fo = ta.face_offset;
            v.a = f.a;
            v.r = f.r * bi;
            v.g = f.g * bi;
            v.b = f.b * bi;
            v.offset.a = fo.a;
            v.offset.r = fo.r * oi;
            v.offset.g = fo.g * oi;
            v.offset.b = fo.b * oi;
            return;
        }
        case 14: // Textured, Intensity, 16-bit UV, Two Volumes: volume-0 layout == VT 8
        case 8: { // Textured, Intensity, 16-bit UV
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[4]);
            v.x = (*p++)VERTSCALE;
            v.y = (*p++)VERTSCALE;
            v.z = *p++;
            u32 uv = *reinterpret_cast<u32 *>(&ta.cmd_buffer[16]);
            u32 ub = uv & 0xFFFF0000, vb = uv << 16;
            v.u = *reinterpret_cast<f32 *>(&ub);
            v.v = *reinterpret_cast<f32 *>(&vb);
            f32 bi = COL01(*reinterpret_cast<f32 *>(&ta.cmd_buffer[24]));
            f32 oi = COL01(*reinterpret_cast<f32 *>(&ta.cmd_buffer[28]));
            auto &f = ta.cur_poly.face;
            auto &fo = ta.face_offset;
            v.a = f.a;
            v.r = f.r * bi;
            v.g = f.g * bi;
            v.b = f.b * bi;
            v.offset.a = fo.a;
            v.offset.r = fo.r * oi;
            v.offset.g = fo.g * oi;
            v.offset.b = fo.b * oi;
            return;
        }
        case 5: { // Textured, Floating Color: base at 0x20-0x2C, offset at 0x30-0x3C
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[4]);
            v.x = (*p++)VERTSCALE;
            v.y = (*p++)VERTSCALE;
            v.z = *p++;
            v.u = *p++; // 0x10
            v.v = *p++; // 0x14 (0x18/0x1C ignored)
            f32 *b = reinterpret_cast<f32 *>(&ta.cmd_buffer[0x20]);
            v.a = COL01(*b++);
            v.r = COL01(*b++);
            v.g = COL01(*b++);
            v.b = COL01(*b++);
            v.offset.a = COL01(*b++);
            v.offset.r = COL01(*b++);
            v.offset.g = COL01(*b++);
            v.offset.b = COL01(*b++);
            return;
        }
        case 6: { // Textured, Floating Color, 16-bit UV
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[4]);
            v.x = (*p++)VERTSCALE;
            v.y = (*p++)VERTSCALE;
            v.z = *p++;
            u32 uv = *reinterpret_cast<u32 *>(&ta.cmd_buffer[16]); // 0x10 U/V high halves
            u32 ub = uv & 0xFFFF0000, vb = uv << 16;
            v.u = *reinterpret_cast<f32 *>(&ub);
            v.v = *reinterpret_cast<f32 *>(&vb);
            f32 *b = reinterpret_cast<f32 *>(&ta.cmd_buffer[0x20]);
            v.a = COL01(*b++);
            v.r = COL01(*b++);
            v.g = COL01(*b++);
            v.b = COL01(*b++);
            v.offset.a = COL01(*b++);
            v.offset.r = COL01(*b++);
            v.offset.g = COL01(*b++);
            v.offset.b = COL01(*b++);
            return;
        }
        case 9: { // Non-Textured, Packed Color, Two Volumes: Base Color 0 at 0x10
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[4]);
            v.x = (*p++)VERTSCALE;
            v.y = (*p++)VERTSCALE;
            v.z = *p++;
            u32 *c = reinterpret_cast<u32 *>(&ta.cmd_buffer[16]); // 0x10 Base Color 0
            v.a = ((*c >> 24) & 0xFF) / 255.0f;
            v.r = ((*c >> 16) & 0xFF) / 255.0f;
            v.g = ((*c >> 8) & 0xFF) / 255.0f;
            v.b = ((*c) & 0xFF) / 255.0f;
            return;
        }
        case 10: { // Non-Textured, Intensity, Two Volumes: Base Intensity 0 at 0x10
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[4]);
            v.x = (*p++)VERTSCALE;
            v.y = (*p++)VERTSCALE;
            v.z = *p++;
            f32 bi = COL01(*reinterpret_cast<f32 *>(&ta.cmd_buffer[16])); // 0x10 Base Intensity 0
            auto &f = ta.cur_poly.face;
            v.a = f.a;
            v.r = f.r * bi;
            v.g = f.g * bi;
            v.b = f.b * bi;
            return;
        }
    }
    printf("\nMISSING VERTEX PARSE %d!", ta.vertex_kind);
}

void core::parse_polygon() {
    ta.cur_poly.isp_tsp_word.u = cR64(ta.cmd_buffer, 4);
    auto &cp = ta.cur_poly;
    cp.isp_tsp_word.texture = ta.global_params.texture;
    cp.isp_tsp_word.offset = ta.global_params.offset;
    cp.isp_tsp_word.gouraud = ta.global_params.gouraud;
    cp.isp_tsp_word.uv_16bit = ta.global_params.uv_is_16bit;
    cp.tsp_word.u = cR64(ta.cmd_buffer, 8);
    cp.tcw.normal.u = cR64(ta.cmd_buffer, 12);
    // Intensity Mode 1 (col_type 2) headers carry the Face Color and write the persistent register;
    // Mode 2 (col_type 3) uses a Type-0 header with no colour and reuses that register.
    switch (ta.poly_kind) {
        case 0: // no colour in header
        case 3: break; // packed / intensity-Mode-2 two-volume: no face colour in header
        case 1: { // Type 1 intensity header: face colour at 0x10
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[0x10]);
            ta.face_base.a = COL01(*p++);
            ta.face_base.r = COL01(*p++);
            ta.face_base.g = COL01(*p++);
            ta.face_base.b = COL01(*p++);
            break; }
        case 2: { // Type 2 intensity+offset header: face colour at 0x20, offset at 0x30
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[0x20]);
            ta.face_base.a = COL01(*p++);
            ta.face_base.r = COL01(*p++);
            ta.face_base.g = COL01(*p++);
            ta.face_base.b = COL01(*p++);
            ta.face_offset.a = COL01(*p++); // 0x30: Face Offset Color
            ta.face_offset.r = COL01(*p++);
            ta.face_offset.g = COL01(*p++);
            ta.face_offset.b = COL01(*p++);
            break; }
        case 4: { // Intensity, two volumes: Face Color 0 at 0x20
                         // volume-1 colour at 0x30
            f32 *p = reinterpret_cast<f32 *>(&ta.cmd_buffer[0x20]);
            ta.face_base.a = COL01(*p++);
            ta.face_base.r = COL01(*p++);
            ta.face_base.g = COL01(*p++);
            ta.face_base.b = COL01(*p++);
            ta.face_offset.a = ta.face_base.a;
            ta.face_offset.r = ta.face_base.r;
            ta.face_offset.g = ta.face_base.g;
            ta.face_offset.b = ta.face_base.b;
            break; }
        default: printf("\nMISSING POLY PARSE %d!", ta.poly_kind); break;
    }
    cp.face.a = ta.face_base.a;
    cp.face.r = ta.face_base.r;
    cp.face.g = ta.face_base.g;
    cp.face.b = ta.face_base.b;
}

void core::finish_modvol_group() {
    if (!ta.modvol_group_active) return;
    MODVOL_GROUP g = ta.cur_modvol_group;
    if (g.list <= HPL_punchthru) {
        u32 end = static_cast<u32>(ta.poly_lists[g.list].size());
        if (end > g.first) {
            g.count = end - g.first;
            ta.modvol_groups[g.list].push_back(g);
        }
    }
    ta.modvol_group_active = false;
}

void core::start_modvol_group() {
    if (ta.list_type != HPL_opaque_mv && ta.list_type != HPL_translucent_mv) return;
    ta.cur_modvol_group = {};
    ta.cur_modvol_group.list = static_cast<u8>(ta.list_type);
    ta.cur_modvol_group.first = static_cast<u32>(ta.poly_lists[ta.list_type].size());
    ta.cur_modvol_group.pcw = ta.cur_poly.pcw;
    ta.cur_modvol_group.isp = ta.cur_poly.isp_tsp_word;
    ta.modvol_group_active = true;
}

void core::parse_mv() {
    // Modifier-volume global header: ISP/TSP word depth_compare_mode bits [31:29] are the Volume
    // Instruction: 0='Normal'/not-last, 1=Inside-Last/inclusion, 2=Outside-Last/exclusion;
    // culling_mode is also here. Each following modvol triangle inherits this instruction.
    finish_modvol_group();
    ta.cur_poly.isp_tsp_word.u = cR32(ta.cmd_buffer, 4);
    start_modvol_group();
}

// One modifier-volume triangle: para_type 7 in a modvol list = 64B: PCW + A.xyz + B.xyz + C.xyz;
// no colour/UV for volumes.
void core::parse_modvol_tri() {
    const f32 *p = reinterpret_cast<const f32 *>(&ta.cmd_buffer[4]);
    VERTEX a{}, b{}, c{};
    a.x = p[0];
    a.y = p[1];
    a.z = p[2];
    b.x = p[3];
    b.y = p[4];
    b.z = p[5];
    c.x = p[6];
    c.y = p[7];
    c.z = p[8];
    ingest_tri(&a, &b, &c);
}

void core::parse_sprite() {
    auto &cp = ta.cur_poly;
    cp.isp_tsp_word.u = cR64(ta.cmd_buffer, 4);
    cp.isp_tsp_word.texture = ta.global_params.texture;
    cp.isp_tsp_word.offset = ta.global_params.offset;
    cp.isp_tsp_word.gouraud = ta.global_params.gouraud;
    cp.isp_tsp_word.uv_16bit = 1; // sprite UVs are always 16-bit
    cp.tsp_word.u = cR64(ta.cmd_buffer, 8);
    cp.tcw.normal.u = cR64(ta.cmd_buffer, 12);
    u32 base = static_cast<u32>(cR32(ta.cmd_buffer, 16)); // packed ARGB8888 sprite colour
    cp.face.a = ((base >> 24) & 0xFF) / 255.0f;
    cp.face.r = ((base >> 16) & 0xFF) / 255.0f;
    cp.face.g = ((base >> 8) & 0xFF) / 255.0f;
    cp.face.b = (base & 0xFF) / 255.0f;
}

// Sprite quad vertex: 4 corners A,B,C,D, 16-bit UVs.
// Each sprite command is one complete quad -> ingest two triangles immediately.
void core::parse_sprite_vertex() {
    f32 *f = reinterpret_cast<f32 *>(ta.cmd_buffer);
    VERTEX a{}, b{}, c{}, d{};
    a.x = f[1];
    a.y = f[2];
    a.z = f[3];
    b.x = f[4];
    b.y = f[5];
    b.z = f[6];
    c.x = f[7];
    c.y = f[8];
    c.z = f[9];
    d.x = f[10];
    d.y = f[11];
    d.z = a.z + (c.z - b.z);
    if (ta.cur_poly.pcw.texture) {
        auto U = [&](u32 o) {
            u32 h = static_cast<u32>(cR32(ta.cmd_buffer, o)) & 0xFFFF0000;
            return *reinterpret_cast<f32 *>(&h);
        };
        auto V = [&](u32 o) {
            u32 h = static_cast<u32>(cR32(ta.cmd_buffer, o)) << 16;
            return *reinterpret_cast<f32 *>(&h);
        };
        a.u = U(0x34); // AU/AV at byte 0x34, BU/BV 0x38, CU/CV 0x3C
        a.v = V(0x34);
        b.u = U(0x38);
        b.v = V(0x38);
        c.u = U(0x3C);
        c.v = V(0x3C);
        d.u = a.u + (c.u - b.u);
        d.v = a.v + (c.v - b.v);
    }
    auto &fc = ta.cur_poly.face;
    for (VERTEX *v : {&a, &b, &c, &d}) {
        v->r = fc.r;
        v->g = fc.g;
        v->b = fc.b;
        v->a = fc.a;
    }
    ingest_quad(&a, &b, &c, &d);
}
