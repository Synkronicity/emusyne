#pragma once
#include "helpers/int.h"
#include "fixed_function.h"
#include "context_switch.h"
#include "debug_registers.h"
#include "rdi.h"
#include "vsh.h"
#include <algorithm>
#include <cstring>
#include <memory>
#include <variant>
#include <vector>
#include <vector>

namespace NVxx {
// PGRAPH owns graphics context selection; PFIFO owns queued commands. Context
// images live in shared instance memory.
struct graphics {
    graphics_control control;
    graphics_memory memory;
    graphics_rdi rdi;
    graphics_context context;
    u32 pending{}, enable{};
    u32 dma_notifies{}, dma_semaphore{}, semaphore_offset{};
    // Every SET_CONTEXT_DMA_* (180h-1A8h, by (method-180h)/4) as its resolved instance: notifies,
    // texture A and B, state, colour, zeta, vertex A and B, semaphore, report.
    std::array<u32, 11> context_dma{};
    // Trapped method/parameter and the notification source, read back by the driver.
    u32 trapped_addr{}, trapped_data{}, nsource{};
    // NOTIFY on the 3D object arms a notifier write for the end of the next method.
    bool notify_pending{};
    u32 notify_type{};
    VSH::program_words transform_program{}; // dwords, 4 per instruction
    u32 transform_program_load{};
    std::array<u32, 192 * 4> transform_constants{}; // dwords, 4 per constant
    // RDI 17h and CCh are two banks of the constants: method uploads and context loads write both, an RDI write to 17h
    // that bank alone (console, probe v36). transform_constants is 17h, the bank draws use here; where an RDI write has
    // made CCh differ, CCh's word is kept, while 17h still holds what that write left (an upload since wrote both).
    struct bank_word { u32 index, kept, written; };
    std::vector<bank_word> cc_kept;
    bool rdi_constant_write(u32 value);
    u32 transform_constant_load{};
    u32 transform_execution_mode{}, transform_program_start{};
    // XVSS/vertex-state input (SET_TRANSFORM_DATA).
    std::array<u32, 4> vertex_state_v0{};
    struct vertex_array { u32 format{}, offset{}; };
    std::array<vertex_array, 16> vertex_arrays{};
    u32 primitive_mode{};
    // Texture stage state (SET_TEXTURE_* methods). bump: SET_TEXTURE_SET_BUMP_ENV_MAT's four floats,
    // then its SCALE and OFFSET, the offset-texture shader modes' transform.
    struct tex_stage_t { u32 offset{}, format{}, address{}, control0{}, control1{}, filter{}, image_rect{}, palette{}, border_color{};
        std::array<u32, 6> bump{}; };
    std::array<tex_stage_t, 4> texture_stages{};
    // Raster and output state: tests, blending, culling, polygon modes, stencil, write masks and
    // dithering (NV097 methods 300h-3A0h, and CONTROL0's stencil write).
    struct render_state_t {
        u32 blend_enable{}, blend_sfactor{}, blend_dfactor{}, blend_equation{};
        u32 alpha_test_enable{}, alpha_func{}, alpha_ref{};
        u32 cull_enable{}, cull_face{}, front_face{0x0900};
        u32 depth_test_enable{}, depth_func{}, depth_mask{};
        u32 stencil_test_enable{}, stencil_write_enable{};
        u32 stencil_func{}, stencil_ref{}, stencil_read_mask{0xff};
        u32 stencil_write_mask{0xff};
        u32 stencil_op_fail{1}, stencil_op_zfail{1}, stencil_op_zpass{1};
        u32 color_mask{0xffffffffu};
        u32 dither_enable{}; // 16-bit colour writes are ordered-dithered
        // SET_FRONT/BACK_POLYGON_MODE: how each face rasterises, as GL's POINT, LINE and FILL
        // (1B00h-1B02h).
        u32 front_polygon_mode{0x1b02}, back_polygon_mode{0x1b02};
        // SET_POLY_OFFSET_POINT/LINE/FILL_ENABLE: the polygon offset applies to faces drawn in that
        // mode (330h-338h).
        u32 offset_point{}, offset_line{}, offset_fill{};
        // SET_ZMIN_MAX_CONTROL's ZCLAMP_EN (1D78h bits 7:4), or a B8 target (depth_clamp_of): a fragment
        // whose depth leaves the clip range (SET_CLIP_MIN/MAX) is culled (0) or clamped into it (1).
        u32 depth_clamp{};
        // CONTROL0's Z_PERSPECTIVE_ENABLE (bit 16): the depth is the vertex's w, interpolated with
        // perspective (a w-buffer), rather than z.
        u32 w_buffer{};
        // SET_SHADER_STAGE_PROGRAM (1E70h) runs DOT_ZW (mode 0Ah) in a stage: the fragment's depth
        // is replaced, so a draw writes its own.
        u32 depth_replace{};
        // CONTROL0's COLOR_SPACE_CONVERT (bits 31:28): 1 turns the combiners' output from Y, Cb, Cr (in red, green,
        // blue) into RGB. A YUV texture reaches the combiners as it is stored, Y in red, Cb in green, Cr in blue, so
        // a title can work on its chroma before the conversion. Last: captures before version 10 end before it.
        u32 color_space_convert{};
    } render_state;
    // SET_COLOR_MASK (358h) as written. The render state's mask keeps the channels the target's format stores
    // (stored_color_mask), set again with the format, so a draw writing none of them leaves the target alone.
    u32 color_mask_written{0xffffffffu};
    // SET_BLEND_COLOR (34Ch): the constant the CONSTANT_COLOR and CONSTANT_ALPHA blend factors take,
    // A8R8G8B8. SET_POLYGON_OFFSET_SCALE_FACTOR and _BIAS (384h, 388h): the polygon offset, a factor of
    // the face's depth slope plus a bias in units of the depth buffer, as floats. SET_CLIP_MIN and
    // _MAX (394h, 398h): the depth range fragments are kept in, in depth-buffer units, as floats.
    // SET_ZMIN_MAX_CONTROL (1D78h) as written.
    u32 blend_color{}, polygon_offset_factor{}, polygon_offset_bias{}, clip_min{}, clip_max{};
    u32 zmin_max_control{};
    struct raster_t {
        // Window clipping (SET_WINDOW_CLIP_TYPE 2B4h, _HORIZONTAL 2C0h, _VERTICAL 2E0h): eight
        // rectangles, each bound inclusive (min bits 11:0, max bits 27:16) in pixels; a pixel must
        // lie in one of them (type 0) or in none (1). Xbox Direct3D sets the first to its viewport.
        u32 window_clip_type{};
        std::array<u32, 8> window_clip_horizontal{0x0fff0000}, window_clip_vertical{0x0fff0000};
        // Points: SET_POINT_SIZE (43Ch, eighths of a pixel), the size's attenuation with distance
        // (SET_POINT_PARAMS_ENABLE 318h, SET_POINT_PARAMS A30h: eight floats), and point sprites
        // (SET_POINT_SMOOTH_ENABLE 31Ch: texture coordinate 3 runs across each point). SET_LINE_WIDTH
        // (380h, eighths of a pixel) and the smoothing of lines and faces (320h, 324h). Faces smoothed show
        // no seam where they meet on the console (2002 FIFA World Cup's pitch, Conker's text, ESPN Winter
        // X-Games' snow), so the renderer draws them as it draws faces that are not.
        u32 point_size{8}, point_params_enable{}, point_sprite{}, line_width{8}, line_smooth{}, poly_smooth{};
        std::array<u32, 8> point_params{};
        // SET_SHADE_MODE (37Ch: 1D00h flat, 1D01h smooth) and SET_PROVOKING_VERTEX (9FCh): the vertex
        // whose colours a flat face takes.
        u32 shade_mode{0x1d01}, provoking_vertex{};
        // SET_COLOR_KEY_COLOR (AE0h): each texture stage's colour key, A8R8G8B8.
        std::array<u32, 4> color_key{};
        // SET_POLYGON_STIPPLE_ENABLE (147Ch) and _PATTERN (1480h: 32 rows of 32 bits).
        u32 stipple_enable{};
        std::array<u32, 32> stipple_pattern{};
        // SET_LOGIC_OP_ENABLE (17BCh) and SET_LOGIC_OP (17C0h, GL's operations).
        u32 logic_op_enable{}, logic_op{0x1503};
        // SET_ANTI_ALIASING_CONTROL (1D7Ch): bit 0 enables multisampling, bits 31:16 the sample mask.
        u32 antialiasing_control{};
        // SET_EDGE_FLAG (16BCh): whether the following vertices start edges a LINE-mode face draws.
        u32 edge_flag{1};
        // CONTROL0's TEXTURE_PERSPECTIVE_ENABLE (bit 20) clear: colors, fog and texture coordinates run straight across the
        // screen, whatever the vertices' w. Last: captures before version 12 end before it.
        u32 affine{};
    } raster;
    // Registers 9F8h, 1D80h, 1D84h, SET_SHADOW_ZSLOPE_THRESHOLD (1E68h) and
    // SET_TRANSFORM_PROGRAM_CXT_WRITE_EN (1E98h).
    u32 unk_09f8{}, unk_1d80{}, unk_1d84{}, shadow_zslope_threshold{}, transform_program_cxt_write_enable{};
    fixed_function_state fixed_function;
    // Register combiner state (general stages + final combiner).
    std::array<u32, 8> comb_color_icw{}, comb_color_ocw{}, comb_alpha_icw{}, comb_alpha_ocw{};
    std::array<u32, 8> comb_factor0{}, comb_factor1{};
    u32 comb_control{};
    u32 comb_spec_fog0{}, comb_spec_fog1{};
    u32 comb_spec_fog_factor0{}, comb_spec_fog_factor1{};
    u32 shader_stage_program{};
    u32 other_stage_input{};
    u32 shadow_depth_func{};
    // Texture shader state: SET_DOT_RGBMAPPING (how each dot-product stage expands its input texel,
    // four bits per stage from stage 1), SET_SHADER_CLIP_PLANE_MODE and SET_EYE_VECTOR (the constant eye
    // of the reflect-cube stage, as floats).
    u32 dot_rgbmapping{};
    u32 shader_clip_plane_mode{};
    std::array<u32, 3> eye_vector{};
    // SET_ZPASS_PIXEL_COUNT_ENABLE: the draws count the samples that pass the depth and stencil tests,
    // for the visibility tests' reports (GET_REPORT).
    u32 zpass_pixel_count_enable{};
    // Render target (SET_SURFACE_*): colour/zeta surface pointers, pitch,
    // format and clip, and the last CLEAR_SURFACE's values, flags and rectangle. A zeta buffer's depths are
    // floating point by CONTROL0's Z_FORMAT (bits 15:12); the format keeps that in a bit of its zeta field.
    static constexpr u32 float_zeta = 0x40;
    struct surface_t {
        u32 color_offset{}, zeta_offset{}, pitch{}, zeta_pitch{}, format{};
        u32 type{}; // SET_SURFACE_FORMAT_TYPE: 1=PITCH, 2=SWIZZLE
        u32 clip_x{}, clip_y{}, clip_w{}, clip_h{};
        u32 clear_color{}, clear_zstencil{};
        u32 clear_rect_x{}, clear_rect_y{}, clear_rect_w{}, clear_rect_h{};
        u32 clear_flags{};
    } surface;
    VSH::core vsh;
    using constant_block = std::array<u32, 192 * 4>;
    template<class T> struct shared_blocks {
        std::array<std::shared_ptr<const T>, 8> recent;
        bool written{true};
        const std::shared_ptr<const T> &share(const T &live) {
            if (!written && recent[0]) return recent[0];
            written = false;
            for (size_t i = 0; i < recent.size() && recent[i]; ++i)
                if (std::memcmp(recent[i].get(), &live, sizeof(T)) == 0) {
                    std::rotate(recent.begin(), recent.begin() + i, recent.begin() + i + 1);
                    return recent[0];
                }
            std::rotate(recent.begin(), recent.end() - 1, recent.end());
            recent[0] = std::make_shared<const T>(live);
            return recent[0];
        }
    };
    shared_blocks<VSH::program_words> program_blocks;
    shared_blocks<constant_block> constant_blocks;
    shared_blocks<fixed_function_state> fixed_blocks;
#if defined(NVXX_KEPT_VERTICES)
    struct raw_run {
        static constexpr u32 no_guest = ~0u;
        u32 guest, bytes;
        u64 block;
    };
    struct raw_span { u32 first{}, count{}, bytes{}; };
    struct raw_run_table {
        std::vector<raw_run> runs;
        std::vector<raw_span> spans;
        void clear() {
            runs.clear();
            spans.clear();
        }
    };
#endif
    struct draw_capture_t {
        std::shared_ptr<const VSH::program_words> program;
        std::shared_ptr<const constant_block> constants;
        std::shared_ptr<const fixed_function_state> fixed_function;
        // An attribute with no slot has one value for every vertex: SET_VERTEX_DATA's, or
        // (0, 0, 0, 1).
        std::vector<std::array<f32, 4>> vertices;
        std::array<i32, 16> slot{};
        u32 stride{};
        std::array<std::array<f32, 4>, 16> constant{};
        const std::array<f32, 4> &attribute(u32 a, u32 record) const {
            return slot[a] < 0 ? constant[a]
                             : (input_provider ? input_provider->vertices : vertices)[static_cast<size_t>(record) * stride + static_cast<u32>(slot[a])];
        }
        std::vector<u32> elements;
        const draw_capture_t *input_provider{};
        mutable u32 input_record{~0u};
        mutable u32 raw_portion{~0u}, raw_portions{};
        mutable u32 elements_at{~0u};
        u32 records{};
        u32 record(u32 vertex) const { return elements.empty() ? vertex : elements[vertex]; }
        bool raw_pending{};
        std::vector<u8> raw;
        std::array<u32, 16> raw_at{}, raw_format{};
        u32 raw_low{}, raw_high{}, raw_first{};
#if defined(NVXX_KEPT_VERTICES)
        u32 raw_span{~0u};
#endif
        std::vector<u32> raw_indices;
        struct raw_part {
            u32 bytes_at{}, index_at{}, low{}, high{}, first{}, count{}, layout{};
        };
        std::vector<raw_part> raw_parts;
        std::vector<std::array<u32, 16>> raw_layouts;
        u32 count{}, prim{};
        struct draw_part { u32 count : 24 {}, prim : 8 {}; u32 cull_face{}; };
        static_assert(sizeof(draw_part) == 8);
        std::vector<draw_part> parts;
        u32 prog_start{}, execution_mode{};
        tex_stage_t stages[4]{};
        render_state_t rs{};
        surface_t surface_state{};
        std::array<u32, 8> color_icw{}, color_ocw{}, alpha_icw{}, alpha_ocw{};
        std::array<u32, 8> factor0{}, factor1{};
        u32 combiner_control{}, final0{}, final1{}, final_factor0{}, final_factor1{};
        u32 stage_program{}, stage_input{}, shadow_func{};
        u32 dot_rgbmapping{}, clip_plane_mode{};
        std::array<u32, 3> eye_vector{};
        // Each attribute's SET_VERTEX_DATA_ARRAY_FORMAT (size bits 7:4 zero: not supplied).
        std::array<u32, 16> vfmt{};
        bool count_zpass{};
        u32 blend_color{}, offset_factor{}, offset_bias{}, clip_min{}, clip_max{};
        raster_t raster{};
        bool alike_last{};
    };
    struct clear_capture_t {
        surface_t surface_state{};
    };
    // A visibility test's count between the draws: CLEAR_REPORT_VALUE zeroes it, and GET_REPORT
    // takes it for the report.
    struct report_capture_t {
        surface_t surface_state{};
        u32 serial{};
    };
    struct blit_capture_t {
        surface_t surface_state{};
        u32 source_offset{}, source_pitch{};
        u32 source_x{}, source_y{}, x{}, y{}, width{}, height{};
        // Blended over the target by beta / 255; the target's alpha the source's, or what its surface
        // format keeps its unused bits at.
        static constexpr u32 source = 0, zeros = 1, ones = 2;
        u32 beta{255}, alpha{source};
    };
    using render_command = std::variant<draw_capture_t, clear_capture_t, report_capture_t, blit_capture_t>;
    std::vector<u32> inline_array; // BEGIN -> INLINE_ARRAY -> END bytes
    std::vector<u32> inline_elements; // ARRAY_ELEMENT16/32 + DRAW_ARRAYS ranges
    // Xbox Direct3D sends a strip or fan longer than one method's 256 vertices as consecutive
    // ranges, and the primitive runs on through them.
    u32 arrays_start{}, arrays_count{};
    // The vertex arrays as they were for a primitive's vertices up to inline_elements' `end`, where a method moved
    // them before the next (core::keep_arrays).
    struct moved_arrays_t {
        u32 end{};
        std::array<vertex_array, 16> arrays{};
    };
    std::vector<moved_arrays_t> moved_arrays;
    // Current attribute values, SET_VERTEX_DATA* and the NV10-style forms, outlast BEGIN and END.
    std::array<std::array<f32, 4>, 16> imm_value{};
    std::array<bool, 16> imm_given{};
    std::array<bool, 16> imm_populated{};
    // A draw from arrays, an index list or inline vertices leaves its last fetched vertex's values as the
    // current values of the attributes it supplies (a console: a later draw leaving them out takes them). The
    // console's last fetched vertex is the last one past its vertex cache; ours is the last index. An array
    // draw keeps that vertex's bytes in their formats, decoded once a draw leaves the attribute out
    // (fetched_mask), so a draw costs their copy, not a decode.
    std::array<std::array<u8, 16>, 16> fetched_raw{};
    std::array<u32, 16> fetched_format{};
    // Bit a: fetched_raw[a] holds the bytes. Bit 16 + a alone: a draw composed from targets (core::gather_composed)
    // fetched them, from fetched_at[a], before the targets' pixels reached memory.
    u32 fetched_mask{};
    std::array<u32, 16> fetched_at{};
    std::vector<std::array<std::array<f32, 4>, 16>> imm_vertices;
    std::array<u32, 0x4000> regs{};
    // Front-end interface status, the channel/fifo-hold handshake: the driver controls its
    // valid/hold bits as part of context switching.
    u32 ffintfc_status{};
    // PGRAPH FIFO access (400720h bit 0): while it is off PGRAPH takes no methods from PFIFO.
    u32 fifo_access{};
    // Whether PGRAPH takes methods: FIFO access is on and no interrupt it raised is waiting. A raised
    // interrupt holds the pipeline, its trapped method and data intact, until the driver acknowledges
    // it: the Xbox kernel's NOP traps each wake a waiter named by their data, so running on past one
    // loses it. Drivers also switch FIFO access off around their handler (the Xbox kernel and
    // NVIDIA's RM both write 0, acknowledge, then write 1).
    bool accepting() const { return (fifo_access & 1) && !pending; }
    // Per-subchannel bound objects, refreshed by SET_OBJECT: the object's four RAMIN words, then its
    // instance (a byte offset). PGRAPH shows them as CTX_CACHE1-5 (160h + register*20h +
    // subchannel*4) in the order of the NV4 objects they extend: words 0-2, the instance >> 4 (the
    // user instance NVIDIA's resource manager finds its object by), then word 3. load_object makes
    // one the current object (CTX_SWITCH1-5) for the method about to run.
    std::array<std::array<u32, 5>, 8> context_cache{};
    static u32 context_register(const std::array<u32, 5> &object, u32 index) {
        return index < 3 ? object[index] : index == 3 ? object[4] >> 4 : object[3];
    }

    static void set_context_register(std::array<u32, 5> &object, u32 index, u32 value) {
        if (index < 3) object[index] = value;
        else if (index == 3) object[4] = (value & 0xffffu) << 4;
        else object[3] = value;
    }

    void load_object(u32 subchannel) {
        for (u32 i = 0; i < 5; ++i) context.object[i] = context_register(context_cache[subchannel & 7], i);
    }
    // NOTIFY (718h): a notifier write armed by the NOTIFY method (bit 16) and, for NOTIFY_WRITE_AND_
    // AWAKEN, the interrupt it raises (bit 20); an awakening notify stays armed until the driver
    // clears it, which is how its handler knows what trapped (envytools names ARMED and INTR).
    u32 notify{};
    static constexpr u32 notify_armed = 1u << 16, notify_awaken = 1u << 20;
    struct {
        u64 methods{};
        u32 last_method{}, last_subchannel{};
        u32 notifies_handle{}, semaphore_handle{};
        std::array<u32, 8> semaphore_handles{};
        u32 semaphore_handle_count{};
    } evidence;
    static constexpr u32 interrupt_mask = 0x01111311;
    // INTR bits: NOTIFY, the NOTIFY method's type 1, and ERROR, a trapped method.
    static constexpr u32 intr_notify = 1, intr_error = 1u << 20, intr_context_switch = 1u << 12;
    // PATT_COLOR0: the pattern's first monochrome colour.
    static constexpr u32 patt_color0 = 0xb10;
    bool irq() const { return (pending & enable) != 0; }
    u16 context_table{}, context_pointer{};
    bool table_written{}, pointer_written{};
    u32 table_offset() const { return static_cast<u32>(context_table) << 4; }
    u32 context_offset() const { return static_cast<u32>(context_pointer) << 4; }
    bool read(u32 offset, u8 width, u32 &value);
    bool write(u32 offset, u8 width, u32 value);
    // The 3D flip counters (SURFACE, 400710h: WRITE_3D bits 22:20, READ_3D 26:24, MODULO_3D 30:28).
    // The 3D object's FLIP_* methods set them and advance WRITE after each frame; the driver's
    // vblank handler advances READ through INCREMENT (40071Ch bit 1) once a flip is on screen, and
    // FLIP_STALL holds the channel while the two are equal, so rendering never reaches a buffer
    // still waiting to be shown. One set serves every channel: the vblank handler writes INCREMENT
    // whatever channel PGRAPH has loaded.
    u32 flip_read{}, flip_write{}, flip_modulo{};
    // A held channel may go on: INCREMENT moved READ, or the driver acknowledged an interrupt or
    // switched FIFO access back on.
    bool released{};
    u32 next_flip(u32 index) const { return flip_modulo ? (index + 1) % flip_modulo : 0; }
    bool flip_stalled() const { return flip_read == flip_write; }
};

#define NVXX_KELVIN_CONTEXT(X) \
    X(dma_notifies) X(dma_semaphore) X(semaphore_offset) X(context_dma) X(notify_pending) X(notify_type) \
    X(transform_program) X(transform_program_load) X(transform_constants) X(transform_constant_load) \
    X(transform_execution_mode) X(transform_program_start) X(vertex_state_v0) \
    X(vertex_arrays) X(primitive_mode) X(texture_stages) \
    X(render_state) X(color_mask_written) X(fixed_function) X(comb_color_icw) X(comb_color_ocw) X(comb_alpha_icw) \
    X(comb_alpha_ocw) X(comb_factor0) X(comb_factor1) X(comb_control) X(comb_spec_fog0) \
    X(comb_spec_fog1) X(comb_spec_fog_factor0) X(comb_spec_fog_factor1) X(shader_stage_program) \
    X(other_stage_input) X(shadow_depth_func) X(dot_rgbmapping) X(shader_clip_plane_mode) X(eye_vector) \
    X(zpass_pixel_count_enable) X(blend_color) X(polygon_offset_factor) X(polygon_offset_bias) X(clip_min) \
    X(clip_max) X(zmin_max_control) X(raster) X(unk_09f8) X(unk_1d80) X(unk_1d84) X(shadow_zslope_threshold) \
    X(transform_program_cxt_write_enable) X(surface) X(imm_value) X(imm_given) X(imm_populated) \
    X(fetched_raw) X(fetched_format) X(fetched_mask) X(fetched_at)
struct kelvin_context {
#define NVXX_KELVIN_FIELD(name) decltype(graphics::name) name{};
    NVXX_KELVIN_CONTEXT(NVXX_KELVIN_FIELD)
#undef NVXX_KELVIN_FIELD
};

void decode_vertices(graphics::draw_capture_t &draw, std::vector<std::array<f32, 4>> *into = nullptr);
struct raw_portion {
    u32 first_record{}, records{}, bytes_at{}, vertex_first{}, map{~0u};
    const std::array<u32, 16> *at{};
};
struct raw_layout {
    std::vector<raw_portion> portions;
    std::vector<u32> vertex_of;
};
void lay_out_records(graphics::draw_capture_t &draw, raw_layout &layout);
// The attributes a laid out draw's arrays supply for a record, decoded; the others as they are in `attributes`.
void decode_record(const graphics::draw_capture_t &draw, const raw_layout &layout, u32 record,
                   std::array<std::array<f32, 4>, 16> &attributes);
inline const graphics::surface_t &command_surface(const graphics::render_command &command) {
    return std::visit([](const auto &c) -> const graphics::surface_t & { return c.surface_state; }, command);
}

// The color channels a target's format (SET_SURFACE_FORMAT bits 3:0) stores, as SET_COLOR_MASK has them (blue bit
// 0, green 8, red 16, alpha 24): B8 (9) its blue alone, G8B8 (0Ah) blue and green, every other format all four.
inline u32 stored_color_mask(u32 surface_format) {
    const u32 color = surface_format & 0xf;
    return color == 9 ? 0x000000ffu : color == 10 ? 0x0000ffffu : 0xffffffffu;
}

// A target whose format stores no alpha, X1R5G5B5 and R5G6B5 (1-3), X8R8G8B8 (4, 5), B8 (9) and G8B8 (0Ah), blends as
// if its alpha were one: the render state's blend factors keep SET_BLEND_FUNC_SFACTOR/_DFACTOR as written in bits 15:0
// and mark such a target in bit 16, set again with either method and with the format.
constexpr u32 alpha_less_target = 0x10000;
inline u32 blend_factor_on(u32 written, u32 surface_format) {
    const u32 color = surface_format & 0xf;
    const bool alpha_less = (color >= 1 && color <= 5) || color == 9 || color == 10;
    return (written & 0xffff) | (alpha_less ? alpha_less_target : 0);
}

// Whether a fragment's depth past the clip range is clamped into it (1) or culled (0): SET_ZMIN_MAX_CONTROL's ZCLAMP_EN,
// and on a B8 target (SET_SURFACE_FORMAT color 9) always. A B8 target clamps a polygon offset carrying the depth past
// the range's end where G8B8 and 32-bit targets cull it, with or without a zeta buffer and whatever the color mask
// (Advent Rising blurs its shadow mask into B8 with its shadows' offset still on).
inline u32 depth_clamp_of(u32 zmin_max_control, u32 surface_format) {
    return ((zmin_max_control >> 4) & 0xf) != 0 || (surface_format & 0xf) == 9 ? 1u : 0u;
}

// CLEAR_SURFACE's color bits (red 4, green 5, blue 6, alpha 7) as they reach a target's bytes: B8 (9) clears its one
// byte with blue and keeps it for the others, G8B8 (0Ah) its blue and green bytes. A clear of every channel a target
// stores clears its whole pixel, as all four do any other target's.
inline u32 stored_clear_flags(u32 surface_format, u32 flags) {
    const u32 color = surface_format & 0xf;
    if (color != 9 && color != 10) return flags;
    const u32 stored = flags & (color == 9 ? 0x40u : 0x60u);
    return (flags & ~0xf0u) | (stored == (color == 9 ? 0x40u : 0x60u) ? 0xf0u : stored);
}

inline bool writes_colour(const graphics::render_command &command) {
    if (const auto *draw = std::get_if<graphics::draw_capture_t>(&command)) return draw->rs.color_mask != 0;
    if (const auto *clear = std::get_if<graphics::clear_capture_t>(&command))
        return (clear->surface_state.clear_flags & 0xf0) != 0;
    return std::holds_alternative<graphics::blit_capture_t>(command);
}

inline bool scan_alike(const graphics::draw_capture_t &a, const graphics::draw_capture_t &b) {
    static_assert(sizeof(graphics::surface_t) % 4 == 0 && sizeof(graphics::tex_stage_t) % 4 == 0);
    return a.rs.color_mask == b.rs.color_mask && a.rs.depth_test_enable == b.rs.depth_test_enable &&
           a.rs.depth_mask == b.rs.depth_mask && a.rs.stencil_test_enable == b.rs.stencil_test_enable &&
           a.rs.stencil_write_mask == b.rs.stencil_write_mask && a.rs.dither_enable == b.rs.dither_enable &&
           !std::memcmp(&a.surface_state, &b.surface_state, sizeof a.surface_state) &&
           !std::memcmp(a.stages, b.stages, sizeof a.stages);
}

inline bool alike_last(const graphics::render_command &command) {
    const auto *draw = std::get_if<graphics::draw_capture_t>(&command);
    return draw && draw->alike_last;
}
}
