#pragma once

#include <algorithm>
#include <vector>
#include <deque>
#include <unordered_map>
#include <span>
#include <atomic>
#include <string>
#include <mutex>

#include "helpers/int.h"
#include "helpers/dc_diag.h"
#include "helpers/scheduler.h"
#include "holly_ta_async.h"

#include "../dreamcast.h"

namespace DREAMCAST {
    struct core;
}

namespace DREAMCAST::HOLLY {

// 32-bit-area VRAM bank interleave -> 64-bit-order index.
static inline u32 pvr_map32(u32 addr) {
    static constexpr u32 VRAM_MASK = 0x7F'FFFF;
    static constexpr u32 VRAM_BANK_BIT = 0x40'0000;
    static constexpr u32 static_bits = VRAM_MASK - (VRAM_BANK_BIT * 2 - 1) + 3;
    static constexpr u32 offset_bits = (VRAM_BANK_BIT - 1) & ~3;
    u32 bank = (addr & VRAM_BANK_BIT) / VRAM_BANK_BIT;
    u32 rv = addr & static_bits;
    rv |= (addr & offset_bits) * 2;
    rv |= bank * 4;
    return rv & VRAM_MASK;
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
        clip_x0 = other.clip_x0; clip_y0 = other.clip_y0;
        clip_x1 = other.clip_x1; clip_y1 = other.clip_y1;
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
    void swap(poly_arena &o) { buf.swap(o.buf); std::swap(n, o.n); }
    POLY *data() { return buf.data(); }
    const POLY *data() const { return buf.data(); }
    POLY *begin() { return buf.data(); }
    POLY *end() { return buf.data() + n; }
    const POLY *begin() const { return buf.data(); }
    const POLY *end() const { return buf.data() + n; }
    POLY &operator[](size_t i) { return buf[i]; }
    const POLY &operator[](size_t i) const { return buf[i]; }
};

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
    [[nodiscard]] bool cull_tri(f32 area, u32 mode) const {
        if (mode == 0) return false;
        const f32 aa = area < 0.0f ? -area : area;
        if (aa < cull_val) return true;
        return (mode == 2 && area < 0.0f) || (mode == 3 && area > 0.0f);
    }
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

struct core;
typedef void (core::*setpix_func)(i32 x, i32 y, f32 r, f32 g, f32 b);

struct core {
    explicit core(DREAMCAST::core *parent);
    ~core();
    DREAMCAST::core *bus;

    void copy_fb();
    void scanout_geometry(u32 &width_px, u32 &height, u32 &line_gap) const;
    void note_scanout_size();

    u32 in_vblank{};
    u32 spg_field{}; // SPG_STATUS.fieldnum (bit 10): toggles each frame in interlaced mode
    u64 frame_start_cycle{};

    u32 *cur_output{};
    JSM_DISPLAY *display{};

    void reset();
    template<bool do_debug> void start_render();
    void set_poly_tex(POLY &p);
    // 0 none; 1 cull-if-small; 2 cull-if-negative; 3 cull-if-positive. Every nonzero mode also culls
    // |area| < FPU_CULL_VAL.
    inline bool cull_tri(f32 area, u32 mode) const {
        if (mode == 0) return false;
        const f32 aa = area < 0.0f ? -area : area;
        if (aa < FPU_CULL_VAL.f) return true;
        return (mode == 2 && area < 0.0f) || (mode == 3 && area > 0.0f);
    }
    void render_inspect(u32 *out_rgba);
    void vblank_in();
    void vblank_out();
    void new_frame();
    void recalc_interrupts();
    void process_global_pcw(PCW cmd);
    void capture_user_clip();
    u64 read_io(u32 addr, u8 sz, bool *success);
    void write_io(u32 addr, u8 sz, u64 val, bool *success);
    void write_ta_fifo(u32 addr, u8 sz, u64 val, bool *success);
    void ta_fifo_burst32(const u8 *data);

#if DC_RENDLOG
    u64 ta_hash_run{0xcbf29ce484222325ull};
    u64 ta_hash_last{};
    void ta_hash32(u32 v) {
        ta_hash_run = (ta_hash_run ^ v) * 0x100000001b3ull;
    }

    void ta_hash_latch() {
        ta_hash_last = ta_hash_run;
        ta_hash_run = 0xcbf29ce484222325ull;
    }
#endif

    ta_async ta_q;
    bool ta_async_on{};
#if DC_TA_PROF || DC_RENDLOG
    u64 dbg_ta_fifo_ns{}, dbg_ta_drain_ns{}, dbg_ta_bursts{}, dbg_ta_dmas{};
    u64 dbg_ta_sq_bursts{}, dbg_ta_wr_bursts{};
    u64 dbg_ta_tsc{};
#endif
    u32 ta_sq_pub_ctr{};
    u8 ta_stage[32]{};
    u32 ta_stage_idx{};
    void ta_process_burst(const u8 *data);
    void ta_async_submit(const u8 *burst32);
    void set_ta_async(bool on);

    struct {
        u32 bursts_left{};
        u32 list_type = HPL_none;
        bool first_gp = true;
        bool sprite{}; // a sprite (para_type 5) -> 64B vertices
        u8 glob_lo8{};
    } ta_prod;
    void ta_producer_step(const u8 *burst32);
    u32 ta_prod_cmd_len(PCW cmd);
    void ta_prod_reset();
    interruptmasks ta_list_irq(u32 list_type);

    void soft_reset();
    void TA_cmd();
#if DC_DIAG
    void request_ta_dump(std::string path);
#endif
    void parse_polygon();
    void parse_vertex(PCW cmd);
    void parse_sprite();
    void parse_sprite_vertex();
    void parse_mv();
    void parse_modvol_tri(); // one modifier-volume triangle: 64B para_type 7
    void start_modvol_group();
    void finish_modvol_group();
    void TA_list_init(bool continuation); // TA_LIST_INIT / TA_LIST_CONT, bit 31 written as 1
    void TA_FIFO_load(u32 src_addr, u32 tx_len, void *src);
    void TA_FIFO_DMA(u32 src_addr, u32 tx_len, void *src, u32 src_len);

    struct {
        u64 cycles_per_line{};
        u64 cycles_per_frame{};
        struct {
            u64 vblank_in_start{}, vblank_out_start{};
        } interrupt{};
    } timing{};

    // SPG_HBLANK_INT line-compare interrupt
    u64 hblank_sch_id{};
    bool hblank_still_sch{};
    u64 hblank_frame_start{};
    u32 hblank_line{};
    void schedule_hblank(u64 frame_start_clock, bool from_write);
    void hblank_fire();

    u64 master_frame{};

    u8 *RAM{};

    struct render_debug_t {
        struct cap_t {
            std::vector<POLY> snap;
            std::vector<u8> snap_list;
            std::vector<u32> snap_idx;
            std::vector<i32> pixel;
            u32 fb_addr{}, fb_stride{}, fb_packmode{};
        };
        cap_t buf[2];
        i32 wbuf{0}, rbuf{1};
        i32 *cur_pixel{};
        i32 cur_idx{-1};
        i32 hover_x{-1}, hover_y{-1}, sel_idx{-1};
        i32 ext_x{-1}, ext_y{-1};
        bool ext_valid{false}, ext_click{false};
        bool overlay{false};
        POLY sel_poly{}; u8 sel_list{}; bool has_sel{false};
        i32 sel_snap{-1};
        u64 cl_gen{};
        i32 cl_sel{-2};
    } render_dbg;
    void eval_interrupt(interruptmasks irq_num, bool is_true);
    void lower_interrupt(interruptmasks irq_num);
    void raise_interrupt(interruptmasks irq_num, i64 delay);
    void recalc_frame_timing();
    u64 schedule_frame(scheduler_callback vblankfunc, u64 cur_clock);
    u32 get_polygon_typenum(u8 wrd);
    u32 get_vertex_typenum(u8 wrd);
    u32 get_sprite_typenum(u8 wrd);
    u32 poly_size(u32 poly_kind);
    u32 vertex_size(u32 vertex_kind);
    u32 sprite_vertex_size(u32 vertex_kind);

    struct {
        u32 list_type{}; // 0-4, or 5 if Sprite

        u32 tri_type{};

        u32 cmd_buffer_index{};
        u8 cmd_buffer[64];


        bool first_gp{};
        PCW global_params{};

        u16 uclip_x0{}, uclip_y0{}, uclip_x1{0xFFFF}, uclip_y1{0xFFFF};

        u32 poly_kind{};
        u32 vertex_kind{};
        POLY cur_poly{};
        poly_arena poly_lists[6];
        std::vector<MODVOL_GROUP> modvol_groups[6];
        MODVOL_GROUP cur_modvol_group{};
        bool modvol_group_active{};
        std::vector<VERTEX> vtx_list;
        bool end_of_strip{};
        struct {
            f32 a, r, g, b{};
        } intensity{};
        // Persistent intensity Face Color register: written by Mode-1 (col_type 2) poly headers,
        // reused by Mode-2 (col_type 3) polys whose Type-0 header carries no colour.
        struct {
            f32 a{}, r{}, g{}, b{};
        } face_base{};
        // Persistent intensity Face Offset (specular) Color register (Type-2 headers, offset 0x30).
        struct {
            f32 a{}, r{}, g{}, b{};
        } face_offset{};
    } ta{};
    // TA parameter double-buffering: a game ping-pongs TA_ISP_BASE, where the TA writes, against
    // PARAM_BASE, what CORE renders from, so it can submit frame N+1 while N still renders.
    u64 ta_bytes{}, ta_parked_bytes{};
    // List input 0 from TA_LIST_INIT, +1 per TA_LIST_CONT. The region array holds a tile's entries
    // for each input consecutively, so input N's entry for a tile is N entries after its first.
    u32 ta_render_pass{};
    static constexpr u64 RENDER_DONE_BASE_CYC = 400'000;
    static constexpr u64 RENDER_DONE_CYC_PER_BYTE = 100;
    static constexpr i64 RENDER_DONE_MAX_CYC = 1'250'000;
    u32 ta_live_base{0xFFFF'FFFFu};
    u32 ta_parked_base{0xFFFF'FFFFu};
    poly_arena ta_parked_lists[6];
    std::vector<MODVOL_GROUP> ta_parked_mv[6];
    void ta_select_param_buffer(u32 base);
    void ta_bind_render_buffer(u32 base);
    void ta_unbind_render_buffer();
    // The TA allocates one OPB per tile per list type from TA_OL_BASE, sized by TA_ALLOC_CTRL; the
    // REGION_BASE region array has one entry per tile holding those pointers.
    void ta_mark_object_list_blocks(u32 render_pass);
    [[nodiscard]] u32 ta_context_addr(u32 render_pass = 0) const;
    void ta_region_tile_addr_and_size(u32 &addr, u32 &size) const;
    // CORE writes back no tile past the region array's tiles.
    void region_extent(u16 &w, u16 &h) const;
    static constexpr u32 ta_opb_size(u32 n) { return n == 0 ? 0 : 16u << n; }
    bool ta_render_bound{};
    void ingest_tri(VERTEX *v0, VERTEX *v1, VERTEX *v2);
    void rasterize_modvol(VERTEX *v0, VERTEX *v1, VERTEX *v2, bool or_mode);
    void compute_modvol_area(std::span<POLY> mvlist, std::vector<MODVOL_GROUP> &groups);
    template<bool do_debug> void apply_modvols_sw(std::span<POLY> mvlist, std::vector<MODVOL_GROUP> &groups);
    void prep_modvol_translu(std::span<POLY> mvlist, std::vector<MODVOL_GROUP> &groups);
    void ingest_quad(VERTEX *v0, VERTEX *v1, VERTEX *v2, VERTEX *v3);
    void end_parse();
    void setup_setpix();
    setpix_func setpix;
    void setpix_rgb565(i32 x, i32 y, f32 r, f32 g, f32 b);
    void setpix_packmode(i32 x, i32 y, f32 r, f32 g, f32 b);
    template<bool do_debug> void fb_write_pixel(i32 x, i32 y, f32 a, f32 r, f32 g, f32 b);
    template<bool do_debug> void fb_read_pixel(i32 x, i32 y, f32 &a, f32 &r, f32 &g, f32 &b);
    template<bool do_debug> void blend_pixel(i32 x, i32 y, f32 sr, f32 sg, f32 sb, f32 sa);
    template<bool do_debug> void sample_texture(i32 tx, i32 ty, f32 *out_argb);
    template<bool do_debug> void sample_texture_f(f32 fx, f32 fy, f32 *out_argb);
    void decode_texture_to_rgba(const TCW &tcw, const TSP_WORD &tsp, u32 *out, u32 mip_level = 0);
    u64 texture_source_hash(const TCW &tcw, const TSP_WORD &tsp);
    void texture_vram_range(const TCW &tcw, const TSP_WORD &tsp, u32 &vbase, u32 &vsize) const;



private:
    u32 get_SPG_line();
    u32 get_frame_cycle();
    void update_poly_vertex_type();

public:
    union {
        struct {
            u32 fb_packmode : 3; // 0 = 555 KRGB. 1=565 RGB. 2=4444ARGB. 3=1555 ARGB. 4=888RGB/24bit. 5=0888KRGB. 6=8888ARGB. 7=bad
            u32 fb_dither : 1; // 0 = discard lower bits. 1 = dither
            u32 _res : 4;
            u32 fb_kval : 8; // value to use for K
            u32 fb_alpha_threshold : 8;
        };
        u32 u{};
    } FB_W_CTRL{};

    union {
        struct {
            u32 fb_enable : 1;
            u32 fb_line_double : 1;
            u32 fb_depth : 2; // 0 = 0555. 1 = 565. 2 = 888. 3 = 0888
            u32 fb_concat : 3;
            u32 _ : 1;
            u32 fb_chroma_threshold : 8;
            u32 fb_stripsize : 6;
            u32 fb_strip_buf_en : 1;
            u32 vclk_div : 1;
        };
        u32 u{};
    } FB_R_CTRL{};

    union {
        struct {
            u32 _ : 2;
            u32 field : 21;
        };
        u32 u{};
    } FB_R_SOF1{};

    union {
        struct {
            u32 _ : 2;
            u32 field : 21;
        };
        u32 u{};
    } FB_R_SOF2{};

    union {
        struct {
            u32 _ : 2;
            u32 field : 22;
        };
        u32 u{};
    } FB_W_SOF1{};

    union {
        struct {
            u32 _ : 2;
            u32 field : 22;
        };
        u32 u{};
    } FB_W_SOF2{};

    union {
        struct {
            u32 min : 11;
            u32 _ : 5;
            u32 max : 11;
        };
        u32 u{};
    } FB_X_CLIP{};

    f32 x_min{}, x_max{};
    f32 y_min{}, y_max{};
    bool blend_on{};
    u32 blend_src{}, blend_dst{};

    bool tex_on{};
    u32 tex_base{}; // byte address in VRAM, TCW.tex_addr << 3; VQ codebook base
    u32 tex_vq_idx_base{}; // VQ index-map base: tex_base + 2KB codebook, or + mip offset when mipmapped
    u32 tex_w{}, tex_h{};
    u32 tex_row_stride{}; // TEXT_CONTROL.stride*32 for a stride-select texture
    u32 tex_fmt{}; // 0=ARGB1555, 1=RGB565, 2=ARGB4444
    bool tex_twiddled{};
    bool tex_filter{};
    bool tex_vq{}; // VQ-compressed: 2KB codebook of 2x2 16-bit blocks + twiddled index map
    u32 tex_pal{}; // paletted (Pal4/Pal8): TCW pal_select (6-bit CLUT bank into PALETTE_RAM)
    bool tex_clamp_u{}, tex_clamp_v{}; // tsp.clamp_uv: clamp to edge
    bool tex_flip_u{}, tex_flip_v{}; // tsp.flip_uv: mirror-repeat
    u8 uclip_mode{}; // User Tile Clip: 0=off, 2=inside, 3=outside
    i32 uclip_x0{}, uclip_y0{}, uclip_x1{}, uclip_y1{};
    f32 hscale_xmul{1.0f};
    u32 fog_ctrl{}; // tsp.fog_ctrl: 0/3=table LUT, 1=per-vertex, 2=none
    u32 fog_col{}; // FOG_COL_RAM (fc 0/3) or FOG_COL_VERT (fc 1), 0x00RRGGBB
    bool tex_mipmapped{};
    u32 tex_cb_base{}, tex_mi{}, tex_bpp{};
    void set_mip_level(u32 level);
    u32 tex_shading{}; // tsp_word.tex_shading_instruction: 0=decal 1=modulate 2=decal-a 3=modulate-a
    bool alpha_test{};
    f32 alpha_ref{0.5f};
    u32 PT_ALPHA_REF{0x80}; // 0x005F811C: 8-bit punch-through alpha-test threshold
    bool poly_offset{}; // PCW Offset bit: add the per-vertex offset colour to the shade

    f32 *depth_buf{};
    u8 *modvol_buf{};
    u8 *modvol_t_buf{};
    bool modvol_t_active{}; f32 modvol_t_scale{};
    u32 depth_cmp{};
    bool depth_write{};
    u32 cull_mode{};

    u32 *sw_inspect_out{};
    std::vector<u8> inspect_disabled[6];
    u64 inspect_gen{};
    u64 inspect_last_seq{~0ull};

    struct render_snapshot_t {
        poly_arena lists[6];
        std::vector<MODVOL_GROUP> modvol_groups[6];
        f32 bg_r{}, bg_g{}, bg_b{};
        u32 fb_w{640}, fb_h{480};
        bool hscale{}; // SCALER_CTL.hscale (bit16): geometry submitted at 2x horizontal
        u32 fb_addr{}, fb_stride{}, fb_packmode{};
        u8 fb_read_depth{}; // FB_R_CTRL depth: 0=0555, 1=565, 2=888, 3=0888
        u8 fb_concat{}; // low bits appended by scanout when expanding 555/565
        bool fb_dither{}; // FB_W_CTRL ordered dither before 16-bit framebuffer packing
        // FB_X/Y_CLIP pixel-writeback window, inclusive. Everything the CORE emits, background
        // included, is clipped to it; FB content outside persists.
        u16 clip_x0{}, clip_y0{}, clip_x1{639}, clip_y1{479};
        u16 region_w{640}, region_h{480};
        u64 seq{};
        bool fb_direct{};
        render_registers regs;
        [[nodiscard]] bool rtt() const { return (fb_addr & 0x0100'0000u) != 0; }
        [[nodiscard]] bool empty() const {
            for (const auto &list : lists)
                if (!list.empty()) return false;
            return true;
        }

        // A degenerate FB_X/Y_CLIP window: the render writes no pixel.
        [[nodiscard]] bool writes_nothing() const { return clip_x1 <= clip_x0 || clip_y1 <= clip_y0; }
        void take(render_snapshot_t &from) {
            for (i32 i = 0; i < 6; i++) {
                lists[i].clear();
                lists[i].swap(from.lists[i]);
                modvol_groups[i].clear();
                modvol_groups[i].swap(from.modvol_groups[i]);
            }
            bg_r = from.bg_r; bg_g = from.bg_g; bg_b = from.bg_b;
            fb_w = from.fb_w; fb_h = from.fb_h;
            hscale = from.hscale;
            fb_addr = from.fb_addr; fb_stride = from.fb_stride; fb_packmode = from.fb_packmode;
            fb_read_depth = from.fb_read_depth; fb_concat = from.fb_concat; fb_dither = from.fb_dither;
            clip_x0 = from.clip_x0; clip_y0 = from.clip_y0; clip_x1 = from.clip_x1; clip_y1 = from.clip_y1;
            region_w = from.region_w; region_h = from.region_h;
            seq = from.seq;
            fb_direct = from.fb_direct;
            regs = from.regs;
        }
    } hw_snap;
    bool capture_hw_snap{false};
    std::vector<render_snapshot_t> render_passes;
    std::mutex render_passes_mtx;
    struct TexEntry { std::vector<u8> bytes; u32 vbase{}, vsize{}, refs{}; };
    struct InspectFrame {
        render_snapshot_t geo;
        std::unordered_map<u64, u64> tex_map;
        std::vector<u64> tex_hashes;
        std::vector<u32> clut;
        u32 pal_ctrl{};
        u64 id{};
    };
    std::deque<InspectFrame> inspect_history;
    std::unordered_map<u64, TexEntry> inspect_tex_pool;
    static inline u64 inspect_texkey(const TCW &tcw, const TSP_WORD &tsp) {
        return (static_cast<u64>(tcw.normal.u) << 6) | (tsp.u & 0x3F);
    }
    const std::unordered_map<u64, u64> *inspect_hist_map{};
    const std::unordered_map<u64, TexEntry> *inspect_hist_tex{};
    const std::vector<u32> *inspect_hist_clut{};
    u32 inspect_hist_pal_ctrl{};
    u32 inspect_history_offset{};
    bool inspect_hold{};
    u64 inspect_next_id{}, inspect_shown_id{};
    static constexpr u32 inspect_history_max = 180;
    std::atomic<u64> inspect_seen_seq{0};
    u32 inspect_pass_sel{};
    u64 render_frame_seq{};
#if DC_SUBSYS_TIMING
    u64 dbg_t_render{};
#endif

    static constexpr u32 VRAM_PAGE_SHIFT = 12;
    static constexpr u32 VRAM_NPAGES = 0x800000u >> VRAM_PAGE_SHIFT;
    std::atomic<u64> vram_write_generation{1};
    std::atomic<u64> vram_page_epoch[VRAM_NPAGES]{};
    template<class Fn> static void for_vram_pages(u32 off, u32 size, Fn fn) {
        if (!size) return;
        if (size >= 0x800000u) {
            for (u32 p = 0; p < VRAM_NPAGES; ++p) fn(p);
            return;
        }
        off &= 0x7fffffu;
        const u32 count = ((off & 4095) + size + 4095) >> VRAM_PAGE_SHIFT;
        for (u32 i = 0, p = off >> VRAM_PAGE_SHIFT; i < count; ++i)
            fn((p + i) & (VRAM_NPAGES - 1));
    }

    void mark_vram_written(u32 off, u32 size) {
        if (!size) return;
        const u64 version = vram_write_generation.fetch_add(1, std::memory_order_relaxed) + 1;
        for_vram_pages(off, size, [&](u32 p) { vram_page_epoch[p].store(version, std::memory_order_release); });
    }

    u64 vram_range_epoch(u32 off, u32 size) const {
        u64 version = 0;
        for_vram_pages(off, size, [&](u32 p) {
            const u64 page_version = vram_page_epoch[p].load(std::memory_order_acquire);
            if (page_version > version) version = page_version;
        });
        return version;
    }
    using texture_dependency = HOLLY::texture_dependency;
    texture_dependency texture_version(const TCW &, const TSP_WORD &) const;
    [[nodiscard]] texture_source live_texture_source() const {
        return {RAM, vram_page_epoch, nullptr, PALETTE_RAM, PAL_RAM_CTRL, TEXT_CONTROL.u};
    }
    void capture_registers(render_registers &regs) const;

    std::vector<u8> rtt_tex_snap_buf;
    const u8 *rtt_tex_snap{};
    u32 rtt_tex_lo{}, rtt_tex_hi{};
    const u8 *inspect_tex_ptr{};
    u32 inspect_tex_lo{}, inspect_tex_hi{};
    template<bool do_debug>
    inline u8 tex_R8(u32 a) const {
        a &= 0x7fffffu;
        if constexpr (do_debug) {
            const u32 historical = (a - inspect_tex_lo) & 0x7fffffu;
            if (inspect_tex_ptr && historical < inspect_tex_hi - inspect_tex_lo)
                return inspect_tex_ptr[historical];
        }
        return (rtt_tex_snap && a >= rtt_tex_lo && a < rtt_tex_hi) ? rtt_tex_snap[a - rtt_tex_lo] : RAM[a];
    }

    template<bool do_debug>
    inline u16 tex_R16(u32 a) const {
        return static_cast<u16>(tex_R8<do_debug>(a) | (static_cast<u16>(tex_R8<do_debug>(a + 1)) << 8));
    }

    template<bool do_debug>
    inline u32 pal_entry(u32 idx) const {
        if constexpr (do_debug) {
            if (inspect_hist_clut) return (*inspect_hist_clut)[idx];
        }
        return PALETTE_RAM[idx];
    }

    template<bool do_debug>
    inline u32 pal_ctrl_reg() const {
        if constexpr (do_debug) {
            if (inspect_hist_clut) return inspect_hist_pal_ctrl;
        }
        return PAL_RAM_CTRL;
    }
    bool render_happened{};
    bool fb_dirty{};
    u32 fb_watch_lo{}, fb_watch_hi{};
    // A frame drawn off-screen and then flipped to: the IP.BIN SEGA splash is drawn into 0x200000
    // while 0x600000 is shown.
    u64 cpu_fb_pages[0x80'0000 / 4096 / 64]{};
    void note_fb_write32(u32 off) {
        cpu_fb_pages[(off >> 18) & 31] |= 1ull << ((off >> 12) & 63);
        if (off >= fb_watch_lo && off < fb_watch_hi) fb_dirty = true;
    }

    bool cpu_wrote_range(u32 lo, u32 hi) const {
        for (u32 p = lo >> 12; p < ((hi + 0xFFF) >> 12) && p < 0x80'0000 / 4096; p++)
            if ((cpu_fb_pages[p >> 6] >> (p & 63)) & 1) return true;
        return false;
    }

    void note_fb_write64(u32 off, u32 bytes) {
        for (u32 o = 0; o < bytes; o += 4) note_fb_write32(pvr_unmap32((off + o) & 0x7F'FFFF));
    }
    const u32 *scanout_buffer(u32 &w, u32 &h);
    bool skip_software_raster{false};
    bool render_skip{false};
    bool bench_parse_only{false};
    void mark_framebuffer_written(u32 addr, u32 bytes);
    void write_framebuffer_rgba(const u32 *rgba, u32 w, u32 h, u32 fb_addr, u32 fb_stride, u32 packmode);
    void read_framebuffer_rgba(u32 *rgba, u32 w, u32 h, u32 fb_addr, u32 fb_stride, u32 packmode);
    void store_framebuffer_rgba(const u32 *rgba, u32 w, u32 h, u32 fb_addr, u32 fb_stride, u32 packmode, u32 kval,
                                u32 pitch = 0);
    // fb_addr: in the 32-bit area for a scanout target (bit 24 clear), in 64-bit order for a texture
    // target.
    static u32 framebuffer_bytes(u32 w, u32 h, u32 fb_stride, u32 packmode);
    static u32 framebuffer_pixel_bytes(u32 packmode);

    struct host_renderer_port {
        void *context{};
        void (*hand_over)(void *context, render_snapshot_t &pass){};
        void (*vblank)(void *context){};
        void (*frame_end)(void *context){};
        void (*touch)(void *context, u32 begin, u32 end){};
    } host_renderer;

    u64 vram_pending_pages[VRAM_NPAGES / 64]{};
    bool vram_pending{};
    void publish_vram_pending(const u64 *pages);
    [[nodiscard]] bool area32_page_pending(u32 area32) const {
        const u32 page = (area32 & 0x7F'FFFFu) >> VRAM_PAGE_SHIFT;
        return (vram_pending_pages[page >> 6] >> (page & 63)) & 1;
    }

    void touch_area32(u32 begin, u32 end) const {
        if (vram_pending && end > begin) host_renderer.touch(host_renderer.context, begin, end);
    }

    void touch_linear(u32 begin, u32 end) const {
        if (!vram_pending || end <= begin) return;
        for_area32_spans(begin, end, [&](u32 from, u32 to) { host_renderer.touch(host_renderer.context, from, to); });
    }

    // 64-bit-order VRAM: the even words are bank 0's, the odd words bank 1's.
    template<class Fn> static void for_area32_spans(u32 begin, u32 end, Fn fn) {
        const u32 length = end - begin;
        if (length >= 0x80'0000u) {
            fn(0u, 0x80'0000u);
            return;
        }
        begin &= 0x7F'FFFFu;
        const auto spans = [&fn](u32 from, u32 to) {
            const u32 first = from >> 2, last = (to + 3) >> 2;
            if ((last + 1) / 2 > (first + 1) / 2) fn((first + 1) / 2 * 4, (last + 1) / 2 * 4);
            if (last / 2 > first / 2) fn(0x40'0000u + first / 2 * 4, 0x40'0000u + last / 2 * 4);
        };
        if (begin + length <= 0x80'0000u) {
            spans(begin, begin + length);
        } else {
            spans(begin, 0x80'0000u);
            spans(0u, begin + length - 0x80'0000u);
        }
    }

    void end_frame() {
        if (host_renderer.frame_end && !render_skip) host_renderer.frame_end(host_renderer.context);
    }

    union {
        struct {
            u32 min : 10;
            u32 _ : 6;
            u32 max : 10;
        };
        u32 u{};
    } FB_Y_CLIP{};

    union {
        struct {
            u32 scale : 8;
            u32 intensity_shadow_enable : 1;
        };
        u32 u{};
    } FPU_SHAD_SCALE{};

    union {
        u32 u{};
        f32 f;
    } FPU_CULL_VAL{};
    union {
        u32 u{};
        f32 f;
    } ISP_BACKGND_D{};

    union {
        u32 u{};
        f32 f;
    } FPU_PERP_VAL{};

    union {
        struct {
            u32 ptr_first_burst_sz : 4;
            u32 ptr_burst_sz : 4;
            u32 isp_param_burst_trigger_threshold : 6;
            u32 tsp_param_burst_trigger_threshold : 6;
            u32 R : 1;
            u32 region_header_type : 1;
        };
        u32 u{};
    } FPU_PARAM_CFG{};

    union {
        struct {
            u32 fb_x_size : 10;
            u32 fb_y_size : 10;
            u32 fb_modulus : 10;
        };
        u32 u{};
    } FB_R_SIZE{};

    union {
        struct {
            u32 tag_offset : 3;
            u32 tag_addr : 21;
            u32 skip : 3;
            u32 shadow : 1;
            u32 cache_bypass : 1;
        };
        u32 u{};
    } ISP_BACKGND_T{};

    union {
        struct {
            u32 fpu_pixel_sampling_pos : 1;
            u32 tsp_pixel_sampling_pos : 1;
            u32 tsp_texel_sampling_pos : 1;
        };
        u32 u{0b111};
    } HALF_OFFSET{};

    u32 SPAN_SORT_CFG{}; // 0x005F8030
    union { // VO_BORDER_COL
        struct {
            u32 blue : 8;
            u32 green : 8;
            u32 red : 8;
            u32 chroma : 1;
        };
        u32 u{};
    } VO_BORDER_COL; // 0x005F8040
    u32 REGION_BASE{};
    u32 PARAM_BASE{};
    union { // FB_W_LINESTRIDE
        struct {
            u32 line_stride : 9;
        };
        u32 u{};
    } FB_W_LINESTRIDE; // 0x005F804C
    union { // ISP_FEED_CFG
        struct {
            u32 pre_sort_mode : 1;
            u32 : 2;
            u32 discard_mode : 1;
            u32 punch_through_chunk_size : 10;
            u32 cache_size_for_translucency : 10;
        };
        u32 u{};
    } ISP_FEED_CFG; // 0x005F8098
    u32 SDRAM_REFRESH{}; // 0x005F80A0
    u32 SDRAM_CFG{}; // 0x005F80A8
    u32 FOG_COL_RAM{}; // 0x005F80B0
    union { // FOG_COL_VERT
        struct {
            u32 blue : 8;
            u32 green : 8;
            u32 red : 8;
        };
        u32 u{};
    } FOG_COL_VERT; // 0x005F80B4
    union { // FOG_DENSITY
        struct {
            u32 exponent : 8;
            u32 mantissa : 8;
        };
        u32 u{};
    } FOG_DENSITY; // 0x005F80B8
    u32 FOG_CLAMP_MAX{}; // 0x005F80BC
    u32 FOG_CLAMP_MIN{}; // 0x005F80C0
    union { // SPG_HBLANK_INT
        struct {
            u32 line_comp_val : 10;
            u32 : 2;
            u32 hblank_int_mode : 2;
            u32 : 2;
            u32 hblank_in_interrupt : 10;
        };
        u32 u{};
    } SPG_HBLANK_INT; // 0x005F80C8
    union { // SPG_VBLANK_INT
        struct {
            u32 vblank_in_line : 10;
            u32 : 6;
            u32 vblank_out_line : 10;
        };
        u32 u{};
    } SPG_VBLANK_INT; // 0x005F80CC
    union { // SPG_CONTROL
        struct {
            u32 mhsync_pol : 1;
            u32 mvsync_pol : 1;
            u32 mcsync_pol : 1;
            u32 spg_lock : 1;
            u32 interlace : 1;
            u32 force_field2 : 1;
            u32 NTSC : 1;
            u32 PAL : 1;
            u32 sync_direction : 1;
            u32 csync_on_h : 1;
        };
        u32 u{};
    } SPG_CONTROL; // 0x005F80D0
    union { // SPG_HBLANK
        struct {
            u32 hbstart : 10;
            u32 : 6;
            u32 hbend : 10;
        };
        u32 u{};
    } SPG_HBLANK; // 0x005F80D4
    union { // SPG_LOAD
        struct {
            u32 hcount : 10;
            u32 : 6;
            u32 vcount : 10;
        };
        u32 u{};
    } SPG_LOAD; // 0x005F80D8
    union { // SPG_VBLANK
        struct {
            u32 vbstart : 10;
            u32 : 6;
            u32 vbend : 10;
        };
        u32 u{};
    } SPG_VBLANK; // 0x005F80DC
    // External-trigger H/V counter latch.
    u32 SPG_TRIGGER_POS{}; // 0x005F80C4
    u32 lightgun_flip{};
    void arm_lightgun(i32 x, i32 y);
    union { // SPG_WIDTH
        struct {
            u32 hswidth : 7;
            u32 : 1;
            u32 vswidth : 4;
            u32 bpwidth : 10;
            u32 eqwidth : 10;
        };
        u32 u{};
    } SPG_WIDTH; // 0x005F80E0
    union { // TEXT_CONTROL
        struct {
            u32 stride : 5;
            u32 : 3;
            u32 bank_bit : 5;
            u32 : 3;
            u32 index_endian_reg : 1;
            u32 cb_endian_reg : 1;
        };
        u32 u{};
    } TEXT_CONTROL; // 0x005F80E4
    union { // VO_CONTROL
        struct {
            u32 hsync_pol : 1;
            u32 vsync_pol : 1;
            u32 blank_pol : 1;
            u32 blank_video : 1;
            u32 field_mode : 4;
            u32 pixel_double : 1;
            u32 : 7;
            u32 pclk_delay : 6;
        };
        u32 u{};
    } VO_CONTROL; // 0x005F80E8
    u32 VO_STARTX{}; // 0x005F80EC
    union { // VO_STARTY
        struct {
            u32 vertical_start_on_field1 : 10;
            u32 : 6;
            u32 vertical_start_on_field2 : 10;
        };
        u32 u{};
    } VO_STARTY; // 0x005F80F0
    union { // SCALER_CTL
        struct {
            u32 vertical_scale_factor : 16;
            u32 horizontal_scroll_enable : 1;
            u32 interlace : 1;
            u32 field_select : 1;
        };
        u32 u{};
    } SCALER_CTL; // 0x005F80F4
    union { // FB_BURSTCTRL
        struct {
            u32 vid_burst : 6;
            u32 : 2;
            u32 vid_lat : 7;
            u32 wr_burst : 4;
        };
        u32 u{};
    } FB_BURSTCTRL; // 0x005F8110
    union { // Y_COEFF
        struct {
            u32 coeff_0_2 : 8;
            u32 coeff_1 : 8;
        };
        u32 u{};
    } Y_COEFF; // 0x005F8118
    union { // TA_OL_BASE
        struct {
            u32 : 5;
            u32 base_addr : 19;
        };
        u32 u{};
    } TA_OL_BASE; // 0x005F8124
    u32 TA_ISP_BASE{}; // 0x005F8128

    // TA YUV-data converter: CH2 DMA feeds YUV420/422 macroblocks; output YUV422 texels to
    // TA_YUV_TEX_BASE in VRAM, the pixel_format 3 layout. U/V_Size = grid in macroblocks minus 1;
    // form bit 24: 0 = YUV420, 1 = YUV422.
    u32 TA_YUV_TEX_BASE{}; // 0x005F8148
    u32 TA_YUV_TEX_CTRL{}; // 0x005F814C
    u32 yuv_mb{}; // macroblock index resets on TA_YUV_TEX_BASE write
    u32 yuv_buf_len{};
    u8 yuv_buf[512]{}; // one macroblock of input: 384 for 420, 512 for 422
    void yuv_dma(u32 src_addr, u32 len);
    void yuv_fifo_write(u64 val, u8 sz); // YUV input FIFO: 0x10800000
    void yuv_emit_macroblock();
    union { // TA_OL_LIMIT
        struct {
            u32 : 5;
            u32 limit_addr : 19;
        };
        u32 u{};
    } TA_OL_LIMIT; // 0x005F812C
    union { // TA_ISP_LIMIT
        struct {
            u32 : 2;
            u32 limit_addr : 22;
        };
        u32 u{};
    } TA_ISP_LIMIT; // 0x005F8130
    u32 TA_NEXT_OPB{}; // 0x005F8134
    u32 TA_ITP_CURRENT{}; // 0x005F8138
    union { // TA_GLOB_TILE_CLIP
        struct {
            u32 tile_x_num : 6;
            u32 : 10;
            u32 tile_y_num : 4;
        };
        u32 u{};
    } TA_GLOB_TILE_CLIP; // 0x005F813C
    union { // TA_ALLOC_CTRL
        struct {
            u32 O_OPB : 2;
            u32 : 2;
            u32 OM_OPB : 2;
            u32 : 2;
            u32 T_OPB : 2;
            u32 : 6;
            u32 PT_OPB : 2;
            u32 : 2;
            u32 OPB_MODE : 1;
        };
        u32 u{};
    } TA_ALLOC_CTRL; // 0x005F8140
    u32 TA_NEXT_OPB_INIT{}; // 0x005F8164
    u32 FOG_TABLE[128]{};
    u32 PALETTE_RAM[1024]{}; // 0x005F9000-0x005F9FFC
    u32 PAL_RAM_CTRL{}; // 0x005F8108: CLUT entry format 0=1555 1=565 2=4444 3=8888
    u32 SB_PDSTAP{}; // 0x005F7C00
    u32 SB_PDSTAR{}; // 0x005F7C04
    u32 SB_PDSLEN{}; // 0x005F7C08
    u32 SB_PDDIR{}; // 0x005F7C0C
    u32 SB_PDTSEL{}; // 0x005F7C10
    u32 SB_PDEN{}; // 0x005F7C14
    u32 SB_PDST{}; // 0x005F7C18
    union { // SB_PDAPRO
        struct {
            u32 bottom_address : 7;
            u32 : 1;
            u32 top_address : 7;
        };
        u32 u{};
    } SB_PDAPRO; // 0x005F7C80
    void pvr_dma_init(u64 val);
    void pvr_dma_irq_trigger();
    void update_dma_trigger(u64 val);
    template<bool do_debug> void draw_tri(VERTEX *v0, VERTEX *v1, VERTEX *v2);
    u32 TA_cmd_len(PCW cmd);
};
}
