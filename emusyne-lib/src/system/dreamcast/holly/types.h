#pragma once

#include <algorithm>
#include <atomic>
#include <vector>

#include "helpers/int.h"

namespace DREAMCAST::HOLLY {

// 32-bit-area VRAM bank interleave -> 64-bit-order index.
static inline u32 pvr_map32(u32 addr) {
    static constexpr u32 VRAM_MASK = 0x7F'FFFF;
    static constexpr u32 VRAM_BANK_BIT = 0x40'0000;
    static constexpr u32 static_bits = VRAM_MASK - (VRAM_BANK_BIT * 2 - 1) + 3;
    static constexpr u32 offset_bits = (VRAM_BANK_BIT - 1) & ~3;
    u32 bank = (addr & VRAM_BANK_BIT) / VRAM_BANK_BIT;
    u32 mapped = addr & static_bits;
    mapped |= (addr & offset_bits) * 2;
    mapped |= bank * 4;
    return mapped & VRAM_MASK;
}

static inline u32 pvr_unmap32(u32 linear) {
    return ((linear >> 1) & 0x3F'FFFC) | (((linear >> 2) & 1) << 22) | (linear & 3);
}


enum interrupthi {
    holly_nrm = 0,
    holly_ext = 0x100,
    holly_err = 0x200
};

enum interruptmasks {
    hirq_render_done_video = holly_nrm | 0,
    hirq_render_done_isp = holly_nrm | 1,
    hirq_render_done_tsp = holly_nrm | 2,
    hirq_vblank_in = holly_nrm | 3,
    hirq_vblank_out = holly_nrm | 4,
    hirq_hblank_in = holly_nrm | 5,

    hirq_YUV_DMA = holly_nrm | 6,
    hirq_opaque_list = holly_nrm | 7,
    hirq_opaque_modifier_list = holly_nrm | 8,
    hirq_translucent_list = holly_nrm | 9,

    hirq_translucent_modifier_list = holly_nrm | 10,
    hirq_maple_dma = holly_nrm | 12,
    hirq_maple_vblank_over = holly_nrm | 13,
    hirq_gdrom_dma = holly_nrm | 14, //bit 14 = End of DMA interrupt : GD-ROM-DMA

    hirq_SPU_DMA = holly_nrm | 15, //bit 15 = End of DMA interrupt : AICA-DMA
    hirq_EXT_DMA1 = holly_nrm | 16, //bit 16 = End of DMA interrupt : Ext-DMA1(External 1)
    hirq_EXT_DMA2 = holly_nrm | 17, //bit 17 = End of DMA interrupt : Ext-DMA2(External 2)
    hirq_DEV_DMA = holly_nrm | 18, //bit 18 = End of DMA interrupt : Dev-DMA(Development tool DMA)
    hirq_ch2_dma = holly_nrm | 19,
    hirq_sort_dma = holly_nrm | 20,
    hirq_punchthru = holly_nrm | 21,

    hirq_gdrom_cmd = holly_ext | 0,
    hirq_aica = holly_ext | 1,

    hirq_PRIM_NOMEM = holly_err | 0x02, //bit 2 = TA : ISP/TSP Parameter Overflow
    hirq_MATR_NOMEM = holly_err | 0x03, //bit 3 = TA : Object List Pointer Overflow
    hirq_ILLEGAL_PARAM = holly_err | 0x04 //bit 4 = TA : Illegal Parameter


};

static constexpr char HIRQ_NRM_NAMES[22][50] = {
    "00 Video Done", "01 ISP Done", "02 TSP Done", "03 VBlank In", "04 VBlank Out",
    "05 HBlank In", "06 YUV DMA complete", "07 Opaque List Complete", "08 Opaque Modifier List Complete",
    "09 Translucent List Complete", "10 Translucent Modifier List Complete", "11 UNKNOWN",
    "12 Maple", "13 Maple VBlank Over", "14 UKN", "15 SPU DMA Complete",
    "16 Ext-DMA1 Complete", "17 Ext-DMA2 Complete", "18 Dev DMA complete", "19 TA FIFO/ch2 DMA complete",
    "20 Sort DMA Complete", "21 Punch-Through List Complete"
};

static constexpr char HIRQ_EXT_NAMES[22][50] = {
    "00 GDROM Cmd", "01 AICA", "02 Unknown", "03 Unknown",
    "04 Unknown", "05 Unknown", "06 Unknown", "07 Unknown",
    "08 Unknown", "09 Unknown", "10 Unknown", "11 Unknown",
    "12 Unknown", "13 Unknown", "14 Unknown", "15 Unknown",
    "16 Unknown", "17 Unknown", "18 Unknown", "19 Unknown",
    "20 Unknown", "21 Unknown"
};

static constexpr char HIRQ_ERR_NAMES[22][50] = {
    "00 Unknown", "01 Unknown", "02 PRIM_NOMEM", "03 MATR_NOMEM",
    "04 ILLEGAL_PARAM", "05 Unknown", "06 Unknown", "07 Unknown",
    "08 Unknown", "09 Unknown", "10 Unknown", "11 Unknown",
    "12 Unknown", "13 Unknown", "14 Unknown", "15 Unknown",
    "16 Unknown", "17 Unknown", "18 Unknown", "19 Unknown",
    "20 Unknown", "21 Unknown"
};


enum PCW_listtype {
    HPL_opaque = 0,
    HPL_opaque_mv = 1,
    HPL_translucent = 2,
    HPL_translucent_mv = 3,
    HPL_punchthru = 4,
    HPL_none = 10
};

enum PCW_paratype {
    ctrl_end_of_list = 0,
    ctrl_user_tile_clip = 1,
    ctrl_object_list_set = 2,
    ctrl_reserved = 3,
    global_polygon_or_modifier_volume = 4,
    global_sprite = 5,
    global_reserved = 6,
    vertex_parameter = 7
};

union PCW {
    struct {
        u32 uv_is_16bit : 1; // 0
        u32 gouraud : 1; // 1
        u32 offset : 1; // 2
        u32 texture : 1; // 3
        u32 col_type : 2; // 4-5
        u32 volume : 1; // 6
        u32 shadow : 1; // 7
        u32 : 8; // 8-15

        u32 user_clip : 2; // 16-17
        u32 strip_len : 2; // 18-19
        u32 : 3; // 20-22
        u32 group_en : 1; // 23

        u32 list_type : 3; // 24-26
        u32 : 1; // 27
        u32 end_of_strip : 1; // 28
        u32 para_type : 3; // 29-31
    };
    u32 u{};
};

union TCW_palette {
    struct {
        u32 tex_addr : 21;
        u32 pal_select : 6;
        u32 pixel_format : 3;
        u32 vq_compressed : 1;
        u32 mipmapped : 1;
    };
    u32 u{};
};

union TCW_normal {
    struct {
        u32 tex_addr : 21;
        u32 : 4;
        u32 stride_select : 1;
        u32 scan_order : 1;
        u32 pixel_format : 3;
        u32 vq_compressed : 1;
        u32 mipmapped : 1;
    };
    u32 u{};
};

union TCW {
    TCW_palette palette;
    TCW_normal normal;
};

union TSP_WORD {
    struct {
        u32 tex_v_size : 3; // DC TSP layout: V size in bits [2:0], U in [5:3] (size = 8 << field)
        u32 tex_u_size : 3;
        u32 tex_shading_instruction : 2;
        u32 mipmap_d_adjust : 4;
        u32 super_sample_texture : 1;
        u32 filter_mode : 2;
        u32 clamp_uv : 2;
        u32 flip_uv : 2;
        u32 ignore_tex_alpha : 1;
        u32 use_alpha : 1;
        u32 color_clamp : 1;
        u32 fog_ctrl : 2;
        u32 DST_select : 1;
        u32 SRC_select : 1;
        u32 DST_alpha_instr : 3;
        u32 SRC_alpha_instr : 3;
    };
    u32 u{};
};

union ISP_TSP_WORD {
    struct {
        u32 : 20;
        u32 dcalc_ctrl : 1;
        u32 cache_bypass : 1;
        u32 uv_16bit : 1;
        u32 gouraud : 1;
        u32 offset : 1;
        u32 texture : 1;
        u32 z_write_disable : 1;
        u32 culling_mode : 2;
        u32 depth_compare_mode : 3;
    };
    u32 u{};
};

struct VERTEX {
    f32 x{}, y{}, z{};
    f32 u{}, v{};
    f32 r{}, g{}, b{}, a{};
    struct {
        f32 r{}, g{}, b{}, a{};
    } offset{};

    void copy(const VERTEX *other) {
        x = other->x;
        y = other->y;
        z = other->z;
        u = other->u;
        v = other->v;
        r = other->r;
        g = other->g;
        b = other->b;
        a = other->a;
        offset.r = other->offset.r;
        offset.g = other->offset.g;
        offset.b = other->offset.b;
        offset.a = other->offset.a;
    }
};

struct POLY {
    void copy(const POLY &other) {
        pcw = other.pcw;
        isp_tsp_word = other.isp_tsp_word;
        tsp_word = other.tsp_word;
        tcw = other.tcw;
        user_clip_mode = other.user_clip_mode;
        clip_x0 = other.clip_x0;
        clip_y0 = other.clip_y0;
        clip_x1 = other.clip_x1;
        clip_y1 = other.clip_y1;
    }

    void clear() {
        num_vtx = 0;
        face.r = face.g = face.b = face.a = 0;
    }
    struct {
        f32 r{}, g{}, b{}, a{};
    } face{};
    u32 num_vtx{};
    VERTEX vtx[3]{};
    PCW pcw{};
    ISP_TSP_WORD isp_tsp_word{};
    TSP_WORD tsp_word{};
    TCW tcw{};
    bool sprite{};
    // User Tile Clip: 0=off, 2=inside-enable, 3=outside-enable. The rect is in pixels, inclusive:
    // tile units * 32, max tile +1.
    u8 user_clip_mode{};
    u16 clip_x0{}, clip_y0{}, clip_x1{}, clip_y1{};
};

struct MODVOL_GROUP {
    u8 list{};
    u32 first{};
    u32 count{};
    PCW pcw{};
    ISP_TSP_WORD isp{};
};

struct poly_arena {
    std::vector<POLY> buf;
    u32 n{};
    POLY &push() {
        if (n >= buf.size()) buf.resize(buf.empty() ? 1024 : buf.size() * 2);
        return buf[n++];
    }

    void clear() { n = 0; }
    [[nodiscard]] size_t size() const { return n; }
    [[nodiscard]] bool empty() const { return n == 0; }
    void swap(poly_arena &other) {
        buf.swap(other.buf);
        std::swap(n, other.n);
    }

    POLY *data() { return buf.data(); }
    const POLY *data() const { return buf.data(); }
    POLY *begin() { return buf.data(); }
    POLY *end() { return buf.data() + n; }
    const POLY *begin() const { return buf.data(); }
    const POLY *end() const { return buf.data() + n; }
    POLY &operator[](size_t i) { return buf[i]; }
    const POLY &operator[](size_t i) const { return buf[i]; }
};

static inline bool cull_tri(f32 area, u32 mode, f32 cull_val) {
    if (mode == 0) return false;
    const f32 abs_area = area < 0.0f ? -area : area;
    if (abs_area < cull_val) return true;
    return (mode == 2 && area < 0.0f) || (mode == 3 && area > 0.0f);
}

struct render_registers {
    u32 fog_table[128]{};
    u32 fog_col_ram{}, fog_col_vert{}, fog_density{};
    u32 pt_alpha_ref{0x80};
    u32 shad_scale{};
    f32 cull_val{};
    u32 palette[1024]{};
    u32 pal_ctrl{};
    u32 text_control{};
    u32 fb_kval{};
    // FPU_CULL_VAL culls |area| below it in every nonzero mode; 2 culls negative, 3 positive.
    [[nodiscard]] bool cull_tri(f32 area, u32 mode) const { return HOLLY::cull_tri(area, mode, cull_val); }
};

struct texture_dependency {
    u64 vram{}, palette{};
    u32 stride{};
    bool operator==(const texture_dependency &) const = default;
};

struct texture_source {
    const u8 *vram{};
    const std::atomic<u64> *live_versions{};
    const u64 *versions{};
    const u32 *palette{};
    u32 pal_ctrl{}, text_control{};
    [[nodiscard]] u64 range_version(u32 off, u32 size) const;
};
void decode_texture_to_rgba(const texture_source &source, const TCW &tcw, const TSP_WORD &tsp, u32 *out,
                            u32 mip_level = 0);
void texture_vram_range(u32 text_control, const TCW &tcw, const TSP_WORD &tsp, u32 &base, u32 &size);
texture_dependency texture_version(const texture_source &source, const TCW &tcw, const TSP_WORD &tsp);
u64 texture_source_hash(const texture_source &source, const TCW &tcw, const TSP_WORD &tsp);

}
