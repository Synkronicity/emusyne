#include "../nvxx.h"
#include "helpers/report_unmodelled.h"

namespace NVxx {
// SET_LOGIC_OP combines a draw's bytes with the target's and replaces its blend; nothing draws it. 1503h is COPY: no blend.
static void report_logic_op(u32 enabled, u32 op) {
    if (enabled && op != 0x1503) [[unlikely]] report_unmodelled("NVxx", "a logic op (SET_LOGIC_OP, its draws blended or copied instead)", op);
}

core::method_outcome core::raster_method(u32 method, u32 parameter) {
    // Texture stages: one per 40h bytes from 1B00h.
    if (method >= 0x1b00 && method < 0x1b00 + 4 * 0x40) {
        const u32 stage = (method - 0x1b00) / 0x40, stage_offset = (method - 0x1b00) % 0x40;
        auto &texture_stage = pgraph.texture_stages[stage];
        switch (stage_offset) {
            case 0x00: texture_stage.offset = parameter; break;
            case 0x04: texture_stage.format = parameter; break;
            case 0x08: texture_stage.address = parameter; break;
            case 0x0c: texture_stage.control0 = parameter; break;
            case 0x10: texture_stage.control1 = parameter; break;
            case 0x14: texture_stage.filter = parameter; break;
            case 0x1c: texture_stage.image_rect = parameter; break;
            case 0x20: texture_stage.palette = parameter; break;
            case 0x24: texture_stage.border_color = parameter; break;
            case 0x28: case 0x2c: case 0x30: case 0x34: case 0x38: case 0x3c: texture_stage.bump[(stage_offset - 0x28) / 4] = parameter; break;
            default: break;
        }
        return method_outcome::applied;
    }
    if (method == 0x0290) {
        // SET_CONTROL0 carries stencil-write enable, Z format and Z perspective. Alpha/depth
        // tests and colour/depth write masks are independent NV097 methods.
        pgraph.render_state.stencil_write_enable = parameter & 1;
        pgraph.render_state.w_buffer = (parameter >> 16) & 1;
        pgraph.raster.affine = !(parameter >> 20 & 1);
        pgraph.render_state.color_space_convert = parameter >> 28 != 0;
        if (parameter >> 28 > 1) [[unlikely]]
            report_unmodelled("NVxx", "CONTROL0 COLOR_SPACE_CONVERT other than 1 (taken as 1)", parameter >> 28);
        pgraph.surface.format = (pgraph.surface.format & ~graphics::float_zeta) | (parameter >> 6 & graphics::float_zeta);
        return method_outcome::applied;
    }
    if (method >= 0x0300 && method <= 0x03a0) {
        auto &render_state = pgraph.render_state;
        switch (method) {
            case 0x0300: render_state.alpha_test_enable = parameter; return method_outcome::applied;
            case 0x0304: render_state.blend_enable = parameter; return method_outcome::applied;
            case 0x0308: render_state.cull_enable = parameter; return method_outcome::applied;
            case 0x030c: render_state.depth_test_enable = parameter; return method_outcome::applied;
            case 0x0310: render_state.dither_enable = parameter; return method_outcome::applied;
            case 0x032c: render_state.stencil_test_enable = parameter; return method_outcome::applied;
            case 0x0318: pgraph.raster.point_params_enable = parameter & 1; return method_outcome::applied;
            case 0x031c: pgraph.raster.point_sprite = parameter & 1; return method_outcome::applied;
            case 0x0320: pgraph.raster.line_smooth = parameter & 1; return method_outcome::applied;
            case 0x0324: pgraph.raster.poly_smooth = parameter & 1; return method_outcome::applied;
            case 0x037c:
                if (parameter != 0x1d00 && parameter != 0x1d01) return method_outcome::rejected;
                pgraph.raster.shade_mode = parameter;
                return method_outcome::applied;
            case 0x0380: pgraph.raster.line_width = parameter & 0x1ff; return method_outcome::applied;
            case 0x0330: render_state.offset_point = parameter & 1; return method_outcome::applied;
            case 0x0334: render_state.offset_line = parameter & 1; return method_outcome::applied;
            case 0x0338: render_state.offset_fill = parameter & 1; return method_outcome::applied;
            case 0x034c: pgraph.blend_color = parameter; return method_outcome::applied;
            case 0x0384: pgraph.polygon_offset_factor = parameter; return method_outcome::applied;
            case 0x0388: pgraph.polygon_offset_bias = parameter; return method_outcome::applied;
            case 0x0394: pgraph.clip_min = parameter; return method_outcome::applied;
            case 0x0398: pgraph.clip_max = parameter; return method_outcome::applied;
            case 0x033c: render_state.alpha_func = parameter; return method_outcome::applied;
            case 0x0340: render_state.alpha_ref = parameter; return method_outcome::applied;
            case 0x0344: render_state.blend_sfactor = blend_factor_on(parameter, pgraph.surface.format); return method_outcome::applied;
            case 0x0348: render_state.blend_dfactor = blend_factor_on(parameter, pgraph.surface.format); return method_outcome::applied;
            case 0x0350: render_state.blend_equation = parameter; return method_outcome::applied;
            case 0x0354: render_state.depth_func = parameter; return method_outcome::applied;
            case 0x0358:
                pgraph.color_mask_written = parameter;
                render_state.color_mask = parameter & stored_color_mask(pgraph.surface.format);
                return method_outcome::applied;
            case 0x035c: render_state.depth_mask = parameter; return method_outcome::applied;
            case 0x0360: render_state.stencil_write_mask = parameter & 0xff; return method_outcome::applied;
            case 0x0364: render_state.stencil_func = parameter & 7; return method_outcome::applied;
            case 0x0368: render_state.stencil_ref = parameter & 0xff; return method_outcome::applied;
            case 0x036c: render_state.stencil_read_mask = parameter & 0xff; return method_outcome::applied;
            case 0x0370:
            case 0x0374:
            case 0x0378: {
                u32 op = 1;
                switch (parameter) {
                    case 0x0000: op = 2; break; // ZERO
                    case 0x1e01: op = 3; break; // REPLACE
                    case 0x1e02: op = 4; break; // INCRSAT
                    case 0x1e03: op = 5; break; // DECRSAT
                    case 0x150a: op = 6; break; // INVERT
                    case 0x8507: op = 7; break; // INCR (wrap)
                    case 0x8508: op = 8; break; // DECR (wrap)
                    default: op = 1; break; // KEEP
                }
                if (method == 0x0370) render_state.stencil_op_fail = op;
                else if (method == 0x0374) render_state.stencil_op_zfail = op;
                else render_state.stencil_op_zpass = op;
                return method_outcome::applied;
            }
            case 0x038c: render_state.front_polygon_mode = parameter; return method_outcome::applied;
            case 0x0390: render_state.back_polygon_mode = parameter; return method_outcome::applied;
            case 0x039c: render_state.cull_face = parameter; return method_outcome::applied;
            case 0x03a0: render_state.front_face = parameter; return method_outcome::applied;
            default: break;
        }
        return method_outcome::not_mine;
    }
    if (method >= 0x0200 && method <= 0x0214) {
        auto &surface = pgraph.surface;
        switch (method) {
            case 0x0200: surface.clip_x = parameter & 0xffff; surface.clip_w = parameter >> 16; break;
            case 0x0204: surface.clip_y = parameter & 0xffff; surface.clip_h = parameter >> 16; break;
            case 0x0208:
                surface.format = (parameter & ~graphics::float_zeta) | (surface.format & graphics::float_zeta);
                surface.type = (parameter >> 8) & 0xf;
                pgraph.render_state.color_mask = pgraph.color_mask_written & stored_color_mask(surface.format);
                pgraph.render_state.depth_clamp = depth_clamp_of(pgraph.zmin_max_control, surface.format);
                pgraph.render_state.blend_sfactor = blend_factor_on(pgraph.render_state.blend_sfactor, surface.format);
                pgraph.render_state.blend_dfactor = blend_factor_on(pgraph.render_state.blend_dfactor, surface.format);
                break;
            case 0x020c:
                surface.pitch = parameter & 0xffff;
                surface.zeta_pitch = parameter >> 16;
                break;
            // The offsets keep 27 bits, as the CRTC's start does: ESPN NFL Football sets its color offset to the
            // address the CPU sees, 83BA0000h, and its pictures are scanned out at 03BA0000h.
            case 0x0210:
                surface.color_offset = parameter & 0x07ffffff;
                note_color_surface();
                break;
            case 0x0214: surface.zeta_offset = parameter & 0x07ffffff; break;
        }
        return method_outcome::applied;
    }
    // Window clipping: the type, then eight rectangles' horizontal and vertical bounds. The first rectangle's go to all
    // eight (nxdk_pgraph_tests' Window clip on a console: what an earlier program left in the others is gone).
    if (method == 0x02b4) {
        pgraph.raster.window_clip_type = parameter & 1;
        return method_outcome::applied;
    }
    if (method >= 0x02c0 && method < 0x02e0) {
        if (method == 0x02c0) pgraph.raster.window_clip_horizontal.fill(parameter);
        else pgraph.raster.window_clip_horizontal[(method - 0x02c0) / 4] = parameter;
        return method_outcome::applied;
    }
    if (method >= 0x02e0 && method < 0x0300) {
        if (method == 0x02e0) pgraph.raster.window_clip_vertical.fill(parameter);
        else pgraph.raster.window_clip_vertical[(method - 0x02e0) / 4] = parameter;
        return method_outcome::applied;
    }
    if (method == 0x043c) {
        pgraph.raster.point_size = std::min(parameter, 0x1ffu);
        return method_outcome::applied;
    }
    if (method >= 0x0a30 && method < 0x0a50) {
        pgraph.raster.point_params[(method - 0x0a30) / 4] = parameter;
        return method_outcome::applied;
    }
    if (method == 0x09fc) {
        pgraph.raster.provoking_vertex = parameter;
        return method_outcome::applied;
    }
    if (method >= 0x0ae0 && method < 0x0af0) {
        pgraph.raster.color_key[(method - 0x0ae0) / 4] = parameter;
        return method_outcome::applied;
    }
    if (method == 0x147c) {
        pgraph.raster.stipple_enable = parameter & 1;
        return method_outcome::applied;
    }
    if (method >= 0x1480 && method < 0x1500) {
        pgraph.raster.stipple_pattern[(method - 0x1480) / 4] = parameter;
        return method_outcome::applied;
    }
    if (method == 0x16bc) {
        pgraph.raster.edge_flag = parameter & 1;
        return method_outcome::applied;
    }
    if (method == 0x1710) return method_outcome::applied; // VTXBUF_VALIDATE
    if (method == 0x17bc) {
        pgraph.raster.logic_op_enable = parameter & 1;
        report_logic_op(pgraph.raster.logic_op_enable, pgraph.raster.logic_op);
        return method_outcome::applied;
    }
    if (method == 0x17c0) {
        pgraph.raster.logic_op = parameter;
        report_logic_op(pgraph.raster.logic_op_enable, pgraph.raster.logic_op);
        return method_outcome::applied;
    }
    if (method == 0x1d7c) {
        pgraph.raster.antialiasing_control = parameter;
        // SAMPLE_ALPHA_TO_COVERAGE and SAMPLE_ALPHA_TO_ONE. (Not the mask of the samples drawn, bits 16 on: Halo 2 and Gunvalkyrie
        // write 1, a mask of none, as they start, and draw with a mask of all.)
        if (parameter & 0x110) [[unlikely]]
            report_unmodelled("NVxx", "alpha to coverage or alpha to one (SET_ANTI_ALIASING_CONTROL)", parameter);
        return method_outcome::applied;
    }
    if (method == 0x09f8) {
        pgraph.unk_09f8 = parameter;
        return method_outcome::applied;
    }
    if (method == 0x1d80) {
        pgraph.unk_1d80 = parameter;
        return method_outcome::applied;
    }
    if (method == 0x1d84) {
        pgraph.unk_1d84 = parameter;
        return method_outcome::applied;
    }
    if (method == 0x1e68) {
        pgraph.shadow_zslope_threshold = parameter;
        return method_outcome::applied;
    }
    if (method == 0x1e98) {
        pgraph.transform_program_cxt_write_enable = parameter;
        return method_outcome::applied;
    }
    if (method == 0x1d78) {
        // SET_ZMIN_MAX_CONTROL: ZCLAMP_EN (bits 7:4) culls (0) or clamps (1) depth outside the clip
        // range.
        const u32 zclamp = (parameter >> 4) & 0xf;
        if (zclamp > 1) return method_outcome::rejected;
        pgraph.zmin_max_control = parameter;
        pgraph.render_state.depth_clamp = depth_clamp_of(parameter, pgraph.surface.format);
        return method_outcome::applied;
    }
    if (method >= 0x1d8c && method <= 0x1d9c) {
        auto &surface = pgraph.surface;
        switch (method) {
            case 0x1d8c: surface.clear_zstencil = parameter; break;
            case 0x1d90: surface.clear_color = parameter; break;
            case 0x1d94:
                // CLEAR_SURFACE executes against the currently bound surface.
                surface.clear_flags = parameter;
                if (host.capture_render_commands && surface.clip_w && surface.clip_h) { // an empty clip lets no pixel through
                    graphics::clear_capture_t clear{surface};
                    clear.surface_state.clear_flags = stored_clear_flags(surface.format, parameter);
                    resolve_surface_addresses(clear.surface_state);
                    note_recorded(clear.surface_state, (clear.surface_state.clear_flags & 0xf0) != 0, nullptr, 0, true,
                                  (clear.surface_state.clear_flags & 3) != 0);
                    host.render_commands.emplace_back(clear);
                }
                break;
            case 0x1d98: {
                const u32 first = parameter & 0xffff, last = parameter >> 16;
                surface.clear_rect_x = first;
                surface.clear_rect_w = last >= first ? last - first + 1 : 0;
                break;
            }
            case 0x1d9c: {
                const u32 first = parameter & 0xffff, last = parameter >> 16;
                surface.clear_rect_y = first;
                surface.clear_rect_h = last >= first ? last - first + 1 : 0;
                break;
            }
        }
        return method_outcome::applied;
    }
    // Register combiners: the general stages' inputs, outputs and factors, and the final combiner.
    if (method >= 0x0260 && method <= 0x027c) {
        pgraph.comb_alpha_icw[(method - 0x0260) / 4] = parameter;
        return method_outcome::applied;
    }
    if (method == 0x0288) {
        pgraph.comb_spec_fog0 = parameter;
        return method_outcome::applied;
    }
    if (method == 0x028c) {
        pgraph.comb_spec_fog1 = parameter;
        return method_outcome::applied;
    }
    if (method >= 0x0a60 && method <= 0x0a7c) {
        pgraph.comb_factor0[(method - 0x0a60) / 4] = parameter;
        return method_outcome::applied;
    }
    if (method >= 0x0a80 && method <= 0x0a9c) {
        pgraph.comb_factor1[(method - 0x0a80) / 4] = parameter;
        return method_outcome::applied;
    }
    if (method >= 0x0aa0 && method <= 0x0abc) {
        pgraph.comb_alpha_ocw[(method - 0x0aa0) / 4] = parameter;
        return method_outcome::applied;
    }
    if (method >= 0x0ac0 && method <= 0x0adc) {
        pgraph.comb_color_icw[(method - 0x0ac0) / 4] = parameter;
        return method_outcome::applied;
    }
    if (method >= 0x1e40 && method <= 0x1e5c) {
        pgraph.comb_color_ocw[(method - 0x1e40) / 4] = parameter;
        return method_outcome::applied;
    }
    if (method == 0x1e60) {
        pgraph.comb_control = parameter;
        return method_outcome::applied;
    }
    if (method == 0x1e6c) {
        pgraph.shadow_depth_func = parameter & 7;
        return method_outcome::applied;
    }
    if (method == 0x1e70) {
        pgraph.shader_stage_program = parameter;
        pgraph.render_state.depth_replace = 0;
        for (u32 stage = 1; stage < 4; ++stage) if (((parameter >> (stage * 5)) & 31) == 10) pgraph.render_state.depth_replace = 1;
        return method_outcome::applied;
    }
    if (method == 0x1e74) {
        pgraph.dot_rgbmapping = parameter & 0xfff;
        return method_outcome::applied;
    }
    if (method == 0x1e78) {
        pgraph.other_stage_input = parameter;
        return method_outcome::applied;
    }
    if (method == 0x17f8) {
        pgraph.shader_clip_plane_mode = parameter;
        return method_outcome::applied;
    }
    if (method >= 0x181c && method < 0x1828) {
        pgraph.eye_vector[(method - 0x181c) / 4] = parameter;
        return method_outcome::applied;
    }
    if (method == 0x1e20) {
        pgraph.comb_spec_fog_factor0 = parameter;
        return method_outcome::applied;
    }
    if (method == 0x1e24) {
        pgraph.comb_spec_fog_factor1 = parameter;
        return method_outcome::applied;
    }
    return method_outcome::not_mine;
}
}
