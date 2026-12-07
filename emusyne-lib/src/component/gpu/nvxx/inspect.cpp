#include "inspect.h"
#include "render_batch.h"
#include "texture/format.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace NVxx::inspect {
namespace {
void appendf(std::string &out, const char *format, ...) {
    char line[1024];
    va_list args;
    va_start(args, format);
    const i32 length = std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (length > 0) out.append(line, static_cast<size_t>(std::min<i32>(length, static_cast<i32>(sizeof line) - 1)));
}

f32 as_float(u32 bits) {
    f32 value;
    std::memcpy(&value, &bits, 4);
    return value;
}

// BEGIN_END's primitives (GL's, one up).
const char *primitive(u32 prim) {
    static const char *const names[] = {"end", "points", "lines", "line-loop", "line-strip", "triangles",
                                        "tri-strip", "tri-fan", "quads", "quad-strip", "polygon"};
    return prim < 11 ? names[prim] : "?";
}

// The depth, stencil and alpha tests' functions (GL's 200h-207h).
const char *compare(u32 func) {
    static const char *const names[] = {"never", "less", "equal", "lequal", "greater", "notequal", "gequal", "always"};
    return names[func & 7];
}

const char *stencil_op(u32 op) {
    static const char *const names[] = {"keep", "keep", "zero", "replace", "incr-sat", "decr-sat", "invert", "incr",
                                        "decr"};
    return names[std::min(op, 8u)];
}

const char *blend_factor(u32 factor) {
    switch (factor) {
        case 0x0000: return "0";
        case 0x0001: return "1";
        case 0x0300: return "src";
        case 0x0301: return "1-src";
        case 0x0302: return "srcA";
        case 0x0303: return "1-srcA";
        case 0x0304: return "dstA";
        case 0x0305: return "1-dstA";
        case 0x0306: return "dst";
        case 0x0307: return "1-dst";
        case 0x0308: return "srcA-sat";
        case 0x8001: return "const";
        case 0x8002: return "1-const";
        case 0x8003: return "constA";
        case 0x8004: return "1-constA";
        default: return "?";
    }
}

const char *blend_equation(u32 equation) {
    switch (equation) {
        case 0x8006: return "add";
        case 0x8007: return "min";
        case 0x8008: return "max";
        case 0x800a: return "sub";
        case 0x800b: return "rsub";
        case 0xf005: return "rsub-signed";
        case 0xf006: return "add-signed";
        default: return "?";
    }
}

const char *polygon_mode(u32 mode) { return mode == 0x1b00 ? "point" : mode == 0x1b01 ? "line" : "fill"; }
const char *cull_face(u32 face) { return face == 0x0404 ? "front" : face == 0x0405 ? "back" : face == 0x0408                                                           ? "both" : "?"; }

// SET_SURFACE_FORMAT's color (bits 3:0) and zeta (bits 7:4) formats.
const char *color_format(u32 format) {
    static const char *const names[] = {"none", "X1R5G5B5-Z", "X1R5G5B5-O", "R5G6B5", "X8R8G8B8-Z", "X8R8G8B8-O",
                                        "X1A7R8G8B8-Z", "X1A7R8G8B8-O", "A8R8G8B8", "B8", "G8B8", "?", "?", "?", "?", "?"};
    return names[format & 0xf];
}

const char *zeta_format(u32 format) {
    const u32 zeta = (format >> 4) & 0xf;
    return zeta == 1 ? "Z16" : zeta == 2 ? "Z24S8" : zeta == 5 ? "F16" : zeta == 6 ? "F24S8" : "none";
}

// The texture shader's stage programs (SET_SHADER_STAGE_PROGRAM, five bits a stage).
const char *stage_mode(u32 mode) {
    static const char *const names[] = {"none", "2d", "3d", "cube", "pass-through", "clip-plane", "bumpenv",
                                        "bumpenv-lum", "brdf", "dot-st", "dot-zw", "dot-reflect-diffuse",
                                        "dot-reflect-specular", "dot-str-3d", "dot-str-cube", "dependent-ar",
                                        "dependent-gb", "dot-product", "dot-reflect-specular-const"};
    return mode < 19 ? names[mode] : "?";
}

// SET_VERTEX_DATA_ARRAY_FORMAT's types (bits 3:0).
const char *vertex_type(u32 type) {
    switch (type) {
        case 0: return "ub-d3d";
        case 1: return "s16";
        case 2: return "f32";
        case 4: return "ub-ogl";
        case 5: return "s32k";
        case 6: return "cmp";
        default: return "?";
    }
}

// The register combiners' registers, as an input names them (bits 3:0) and an output writes them.
const char *combiner_register(u32 reg) {
    static const char *const names[] = {"zero", "c0", "c1", "fog", "v0", "v1", "r6?", "r7?",
                                        "t0", "t1", "t2", "t3", "r0", "r1", "v1+r0", "e*f"};
    return names[reg & 0xf];
}

// One combiner input (eight bits): register, channel (bit 4: alpha, or blue in an alpha portion) and
// mapping (bits 7:5).
std::string combiner_input(u32 input, bool alpha_portion) {
    const u32 reg = input & 0xf, mapping = (input >> 5) & 7;
    std::string name = combiner_register(reg);
    if (reg) name += (input & 0x10) ? ".a" : alpha_portion ? ".b" : ".rgb";
    switch (mapping) {
        case 0: return name; // unsigned identity
        case 1: return "(1-" + name + ")"; // unsigned invert
        case 2: return "expand(" + name + ")"; // 2x-1
        case 3: return "-expand(" + name + ")";
        case 4: return "halfbias(" + name + ")"; // x-0.5
        case 5: return "-halfbias(" + name + ")";
        case 6: return "signed(" + name + ")";
        default: return "-signed(" + name + ")";
    }
}

// One general combiner portion: its four inputs (ICW) and its outputs (OCW).
void combiner_portion(std::string &out, u32 stage, bool alpha, u32 icw, u32 ocw) {
    const std::string a = combiner_input(icw >> 24, alpha), b = combiner_input((icw >> 16) & 0xff, alpha);
    const std::string c = combiner_input((icw >> 8) & 0xff, alpha), d = combiner_input(icw & 0xff, alpha);
    const u32 cd_dst = ocw & 0xf, ab_dst = (ocw >> 4) & 0xf, sum_dst = (ocw >> 8) & 0xf, flags = ocw >> 12;
    const bool cd_dot = !alpha && (flags & 1), ab_dot = !alpha && (flags & 2), mux = flags & 4;
    static const char *const ops[] = {"", " bias", " x2", " x2 bias", " x4", " ?", " /2", " ?"};
    const char *suffix = alpha ? ".a" : ".rgb";
    const std::string ab = ab_dot ? "dot(" + a + ", " + b + ")" : a + " * " + b;
    const std::string cd = cd_dot ? "dot(" + c + ", " + d + ")" : c + " * " + d;
    appendf(out, "  stage%u %s:", stage, alpha ? "A  " : "RGB");
    bool any = false;
    if (ab_dst) {
        appendf(out, " %s%s = %s;", combiner_register(ab_dst), suffix, ab.c_str());
        any = true;
    }
    if (cd_dst) {
        appendf(out, " %s%s = %s;", combiner_register(cd_dst), suffix, cd.c_str());
        any = true;
    }
    if (sum_dst) {
        appendf(out, " %s%s = %s;", combiner_register(sum_dst), suffix,
                mux ? ("mux(" + ab + " | " + cd + ")").c_str() : ("(" + ab + ") + (" + cd + ")").c_str());
        any = true;
    }
    if (!any) appendf(out, " (no output)");
    if (const char *op = ops[(flags >> 3) & 7]; *op) appendf(out, "  [%s]", op + 1);
    if (!alpha && (flags & 0x80)) appendf(out, "  [ab blue->alpha]");
    if (!alpha && (flags & 0x40)) appendf(out, "  [cd blue->alpha]");
    appendf(out, "\n");
}

std::string surface_line(const graphics::surface_t &s) {
    std::string out;
    appendf(out, "color %08x %s pitch %u %s", s.color_offset, color_format(s.format), s.pitch,
            s.type == 2 ? "swizzled" : "linear");
    if (s.type == 2) appendf(out, " 2^%u x 2^%u", (s.format >> 16) & 0xff, s.format >> 24);
    appendf(out, " | zeta %08x %s pitch %u | clip %u,%u %ux%u", s.zeta_offset, zeta_format(s.format), s.zeta_pitch,
            s.clip_x, s.clip_y, s.clip_w, s.clip_h);
    if (const u32 mode = (s.format >> 12) & 0xf) appendf(out, " | %s", mode == 1 ? "2 samples" : mode == 2 ? "4 samples" : "?");
    return out;
}

void fragment(std::string &out, const graphics::draw_capture_t &draw) {
    appendf(out, "texture shader:");
    bool any_stage = false;
    for (u32 stage = 0; stage < 4; ++stage) {
        const u32 mode = (draw.stage_program >> (stage * 5)) & 0x1f;
        if (!mode) continue;
        appendf(out, " t%u=%s", stage, stage_mode(mode));
        any_stage = true;
    }
    if (!any_stage) appendf(out, " (all stages off)");
    if (draw.stage_input) appendf(out, "  input %08x", draw.stage_input);
    if (draw.dot_rgbmapping) appendf(out, "  dot-mapping %03x", draw.dot_rgbmapping);
    if (draw.shadow_func) appendf(out, "  shadow-compare %s", compare(draw.shadow_func));
    appendf(out, "\n");
    for (u32 stage = 0; stage < 4; ++stage) {
        const auto &t = draw.stages[stage];
        if (!(t.control0 & (1u << 30))) continue;
        const texture_layout layout = layout_of(t);
        appendf(out, "  t%u %08x fmt %02x %ux%u", stage, t.offset, layout.color, layout.width, layout.height);
        if (layout.volume) appendf(out, "x%u", layout.depth);
        appendf(out, " %s%s levels %u filter %08x address %08x control0 %08x control1 %08x", layout.linear ? "linear" : "swizzled",
                layout.cube ? " cube" : "", layout.levels, t.filter, t.address, t.control0, t.control1);
        if (layout.color == 0x0b) appendf(out, " palette %08x", t.palette);
        if (t.image_rect) appendf(out, " rect %ux%u", t.image_rect >> 16, t.image_rect & 0xffff);
        if (draw.raster.color_key[stage]) appendf(out, " color-key %08x", draw.raster.color_key[stage]);
        appendf(out, "\n");
    }
    const u32 stages = std::min(draw.combiner_control & 0xff, 8u);
    appendf(out, "combiners: %u stage%s, control %08x\n", stages, stages == 1 ? "" : "s", draw.combiner_control);
    for (u32 stage = 0; stage < stages; ++stage) {
        combiner_portion(out, stage, false, draw.color_icw[stage], draw.color_ocw[stage]);
        combiner_portion(out, stage, true, draw.alpha_icw[stage], draw.alpha_ocw[stage]);
        if (draw.factor0[stage] || draw.factor1[stage])
            appendf(out, "  stage%u    c0 = %08x  c1 = %08x\n", stage, draw.factor0[stage], draw.factor1[stage]);
    }
    // The final combiner: A*B + (1-A)*C + D for color, G for alpha; E*F and V1+R0 its extra inputs.
    const u32 f0 = draw.final0, f1 = draw.final1;
    appendf(out, "  final RGB = %s * %s + (1-%s) * %s + %s\n", combiner_input(f0 >> 24, false).c_str(),
            combiner_input((f0 >> 16) & 0xff, false).c_str(), combiner_input(f0 >> 24, false).c_str(),
            combiner_input((f0 >> 8) & 0xff, false).c_str(), combiner_input(f0 & 0xff, false).c_str());
    appendf(out, "  final A   = %s   (E = %s, F = %s)%s%s%s\n", combiner_input((f1 >> 8) & 0xff, true).c_str(),
            combiner_input(f1 >> 24, false).c_str(), combiner_input((f1 >> 16) & 0xff, false).c_str(),
            (f1 & 0x80) ? " clamp-sum" : "", (f1 & 0x40) ? " 1-v1" : "", (f1 & 0x20) ? " 1-r0" : "");
    if (draw.final_factor0 || draw.final_factor1)
        appendf(out, "  final c0 = %08x  c1 = %08x\n", draw.final_factor0, draw.final_factor1);
}

// The output registers' names (oPos 0, oD0 3, oD1 4, oFog 5, oPts 6, oB0 7, oB1 8, oT0-oT3 9-12).
std::string output_register(u32 index) {
    static const char *const names[] = {"oPos", "o1", "o2", "oD0", "oD1", "oFog", "oPts", "oB0",
                                        "oB1", "oT0", "oT1", "oT2", "oT3", "o13", "o14", "o15"};
    return names[index & 0xf];
}

// A write mask: X is bit 3, W bit 0.
std::string write_mask(u32 mask) {
    if (mask == 0xf) return "";
    std::string out = ".";
    if (mask & 8) out += 'x';
    if (mask & 4) out += 'y';
    if (mask & 2) out += 'z';
    if (mask & 1) out += 'w';
    return out;
}

std::string swizzle(u32 bits) {
    static const char components[] = "xyzw";
    if (bits == 0x1b) return "";
    const char x = components[(bits >> 6) & 3], y = components[(bits >> 4) & 3];
    const char z = components[(bits >> 2) & 3], w = components[bits & 3];
    if (x == y && y == z && z == w) return std::string(".") + x;
    return std::string(".") + x + y + z + w;
}
}

const char *category_name(u32 category) {
    switch (category) {
        case clears: return "clear";
        case opaque: return "opaque";
        case blended: return "blended";
        case depth_only: return "depth only";
        case stencil_write: return "stencil write";
        case stencil_tested: return "stencil tested";
        case blits: return "blit";
        case reports: return "report";
        default: return "?";
    }
}

u32 category_of(const graphics::render_command &command) {
    if (std::holds_alternative<graphics::clear_capture_t>(command)) return clears;
    if (std::holds_alternative<graphics::blit_capture_t>(command)) return blits;
    if (std::holds_alternative<graphics::report_capture_t>(command)) return reports;
    const auto &rs = std::get<graphics::draw_capture_t>(command).rs;
    const bool stencil_writes = rs.stencil_test_enable && rs.stencil_write_mask &&
                                (rs.stencil_op_fail > 1 || rs.stencil_op_zfail > 1 || rs.stencil_op_zpass > 1);
    if (!rs.color_mask) return stencil_writes ? stencil_write : depth_only;
    if (rs.stencil_test_enable && (rs.stencil_func & 7) != 7) return stencil_tested;
    return rs.blend_enable ? blended : opaque;
}

std::string summary(const graphics::render_command &command) {
    std::string out;
    if (const auto *clear = std::get_if<graphics::clear_capture_t>(&command)) {
        const auto &s = clear->surface_state;
        appendf(out, "clear%s%s%s @%08x", (s.clear_flags & 0xf0) ? " color" : "", (s.clear_flags & 1) ? " Z" : "",
                (s.clear_flags & 2) ? " stencil" : "", s.color_offset);
        if (s.clear_flags & 0xf0) appendf(out, " %08x", s.clear_color);
        if (s.clear_flags & 3) appendf(out, " zs %08x", s.clear_zstencil);
        return out;
    }
    if (const auto *blit = std::get_if<graphics::blit_capture_t>(&command)) {
        appendf(out, "blit %ux%u %08x -> %08x", blit->width, blit->height, blit->source_offset,
                blit->surface_state.color_offset);
        if (blit->beta != 255) appendf(out, " B%u/255", blit->beta);
        return out;
    }
    if (const auto *report = std::get_if<graphics::report_capture_t>(&command)) {
        appendf(out, report->serial ? "report %u" : "report clear", report->serial);
        return out;
    }
    const auto &draw = std::get<graphics::draw_capture_t>(command);
    const auto &rs = draw.rs;
    appendf(out, "%s %u %s @%08x", primitive(draw.prim), draw.count, draw.execution_mode ? "vp" : "ff", draw.surface_state.color_offset);
    if (rs.depth_test_enable) appendf(out, " Z%s%s", compare(rs.depth_func), rs.depth_mask ? "+w" : "");
    else if (rs.depth_mask) appendf(out, " Zw");
    if (rs.stencil_test_enable)
        appendf(out, " S%s/%02x %s/%s/%s", compare(rs.stencil_func), rs.stencil_ref, stencil_op(rs.stencil_op_fail),
                stencil_op(rs.stencil_op_zfail), stencil_op(rs.stencil_op_zpass));
    if (rs.blend_enable) appendf(out, " B%s,%s", blend_factor(rs.blend_sfactor & 0xffff), blend_factor(rs.blend_dfactor & 0xffff));
    if (rs.alpha_test_enable) appendf(out, " A%s/%02x", compare(rs.alpha_func), rs.alpha_ref);
    if (rs.color_mask != 0xffffffffu) appendf(out, " M%08x", rs.color_mask);
    if (rs.cull_enable) appendf(out, " cull-%s", cull_face(rs.cull_face));
    u32 textures = 0;
    for (const auto &stage : draw.stages) textures += (stage.control0 >> 30) & 1;
    if (textures) appendf(out, " tex%u", textures);
    return out;
}

std::string describe(const graphics::render_command &command, u32 program_id, u32 constants_id) {
    std::string out;
    out += summary(command);
    out += '\n';
    if (const auto *clear = std::get_if<graphics::clear_capture_t>(&command)) {
        const auto &s = clear->surface_state;
        appendf(out, "%s\nclear flags %08x color %08x zstencil %08x rect %u,%u %ux%u\n", surface_line(s).c_str(),
                s.clear_flags, s.clear_color, s.clear_zstencil, s.clear_rect_x, s.clear_rect_y, s.clear_rect_w,
                s.clear_rect_h);
        return out;
    }
    if (const auto *blit = std::get_if<graphics::blit_capture_t>(&command)) {
        appendf(out, "%s\nfrom %08x pitch %u at %u,%u to %u,%u, %ux%u\nbeta %u/255, alpha %s\n",
                surface_line(blit->surface_state).c_str(), blit->source_offset, blit->source_pitch, blit->source_x,
                blit->source_y, blit->x, blit->y, blit->width, blit->height, blit->beta,
                blit->alpha == blit->source ? "the source's" : blit->alpha == blit->zeros ? "0" : "FFh");
        return out;
    }
    if (const auto *report = std::get_if<graphics::report_capture_t>(&command)) {
        appendf(out, "%s\n", surface_line(report->surface_state).c_str());
        return out;
    }
    const auto &draw = std::get<graphics::draw_capture_t>(command);
    const auto &rs = draw.rs;
    appendf(out, "%s\n", surface_line(draw.surface_state).c_str());
    appendf(out, "vertices %u (%u records)", draw.count, draw.records);
    if (!draw.parts.empty()) {
        appendf(out, ", %zu draws recorded as one", draw.parts.size());
        size_t other = 0;
        bool mixed = false;
        for (const auto &part : draw.parts) {
            other += part.cull_face != rs.cull_face;
            mixed |= part.prim != draw.prim;
        }
        if (other) appendf(out, " (%zu culling %s)", other, cull_face(rs.cull_face == 0x0404 ? 0x0405 : 0x0404));
        if (mixed) {
            appendf(out, ":");
            for (const auto &part : draw.parts) appendf(out, " %s %u", primitive(part.prim), static_cast<u32>(part.count));
        }
    }
    if (draw.execution_mode) appendf(out, ", program at %u", draw.prog_start);
    else appendf(out, ", fixed function");
    if (program_id) appendf(out, " (program #%u)", program_id);
    if (constants_id) appendf(out, " constants #%u", constants_id);
    appendf(out, "\n");
    // The fixed function's lighting, which decides a vertex's colors.
    if (!draw.execution_mode) out += fixed_function(draw);
    appendf(out, "depth: test %u %s write %u%s%s clip %.9g..%.9g", rs.depth_test_enable, compare(rs.depth_func), rs.depth_mask,
            rs.w_buffer ? " w-buffer" : "", rs.depth_clamp ? " clamp" : "", as_float(draw.clip_min), as_float(draw.clip_max));
    if (rs.offset_fill || rs.offset_line || rs.offset_point)
        appendf(out, " offset %g x slope + %g (fill %u line %u point %u)", as_float(draw.offset_factor),
                as_float(draw.offset_bias), rs.offset_fill, rs.offset_line, rs.offset_point);
    if (rs.depth_replace) appendf(out, " replaced (dot-zw)");
    appendf(out, "\n");
    appendf(out, "stencil: test %u write %u %s ref %02x read %02x write %02x fail %s zfail %s zpass %s\n",
            rs.stencil_test_enable, rs.stencil_write_enable, compare(rs.stencil_func), rs.stencil_ref,
            rs.stencil_read_mask, rs.stencil_write_mask, stencil_op(rs.stencil_op_fail), stencil_op(rs.stencil_op_zfail),
            stencil_op(rs.stencil_op_zpass));
    appendf(out, "color: mask %08x blend %u %s %s %s constant %08x alpha-test %u %s %02x dither %u\n", rs.color_mask,
            rs.blend_enable, blend_factor(rs.blend_sfactor & 0xffff), blend_factor(rs.blend_dfactor & 0xffff),
            blend_equation(rs.blend_equation), draw.blend_color, rs.alpha_test_enable, compare(rs.alpha_func), rs.alpha_ref,
            rs.dither_enable);
    appendf(out, "raster: cull %u %s front %s polygon %s/%s shade %s", rs.cull_enable, cull_face(rs.cull_face),
            rs.front_face == 0x0900 ? "cw" : "ccw", polygon_mode(rs.front_polygon_mode),
            polygon_mode(rs.back_polygon_mode), draw.raster.shade_mode == 0x1d00 ? "flat" : "smooth");
    if (draw.raster.window_clip_type || draw.raster.window_clip_horizontal[0] != 0x0fff0000 ||
        draw.raster.window_clip_vertical[0] != 0x0fff0000)
        appendf(out, " window-clip %s %08x/%08x", draw.raster.window_clip_type ? "exclusive" : "inclusive",
                draw.raster.window_clip_horizontal[0], draw.raster.window_clip_vertical[0]);
    if (draw.fixed_function && draw.fixed_function->two_side) appendf(out, " two-side");
    if (draw.raster.stipple_enable) appendf(out, " stipple");
    if (draw.raster.logic_op_enable) appendf(out, " logic-op %04x", draw.raster.logic_op);
    if (draw.raster.line_smooth) appendf(out, " line-smooth");
    if (draw.raster.poly_smooth) appendf(out, " poly-smooth");
    if (draw.raster.antialiasing_control) appendf(out, " aa %08x", draw.raster.antialiasing_control);
    if (draw.prim == 1 || rs.front_polygon_mode == 0x1b00)
        appendf(out, " point %g%s", static_cast<f32>(draw.raster.point_size) / 8.f, draw.raster.point_sprite ? " sprite" : "");
    if (draw.prim >= 2 && draw.prim <= 4) appendf(out, " line %g", static_cast<f32>(draw.raster.line_width) / 8.f);
    if (draw.count_zpass) appendf(out, " counts-zpass");
    appendf(out, "\n");
    appendf(out, "attributes:");
    for (u32 a = 0; a < 16; ++a) {
        const u32 format = draw.vfmt[a], size = (format >> 4) & 0xf;
        if (draw.slot[a] >= 0) appendf(out, " v%u=%s x%u/%u", a, vertex_type(format & 0xf), size, format >> 8);
        else if (draw.constant[a] != std::array<f32, 4>{0, 0, 0, 1})
            appendf(out, " v%u=(%g %g %g %g)", a, draw.constant[a][0], draw.constant[a][1], draw.constant[a][2], draw.constant[a][3]);
    }
    appendf(out, "\n");
    fragment(out, draw);
    return out;
}

std::string fragment_program(const graphics::draw_capture_t &draw) {
    std::string out;
    fragment(out, draw);
    return out;
}

std::string fixed_function(const graphics::draw_capture_t &draw) {
    std::string out;
    if (!draw.fixed_function) return out;
    const auto &fixed = *draw.fixed_function;
    appendf(out, "lighting %u lights %08x model %08x color-material %08x normalize %u specular %u two-side %u\n",
            fixed.lighting, fixed.enabled_lights, fixed.light_model, fixed.color_material, fixed.normalize, fixed.specular,
            fixed.two_side);
    appendf(out, "scene (%g %g %g) factor (%g %g %g) alpha %g skin %u\n", fixed.scene[0], fixed.scene[1], fixed.scene[2],
            fixed.factor[0], fixed.factor[1], fixed.factor[2], fixed.alpha, fixed.skin_mode);
    for (u32 light = 0; light < 8; ++light) {
        const u32 kind = (fixed.enabled_lights >> (2 * light)) & 3;
        if (!kind) continue;
        const auto &light_state = fixed.lights[light];
        appendf(out, "light%u %s ambient (%g %g %g) diffuse (%g %g %g) specular (%g %g %g)", light,
                kind == 1 ? "infinite" : kind == 2 ? "local" : "spot", light_state.ambient[0], light_state.ambient[1], light_state.ambient[2],
                light_state.diffuse[0], light_state.diffuse[1], light_state.diffuse[2], light_state.specular[0], light_state.specular[1], light_state.specular[2]);
        if (kind == 1) appendf(out, " direction (%g %g %g)\n", light_state.direction[0], light_state.direction[1], light_state.direction[2]);
        else appendf(out, " position (%g %g %g) attenuation (%g %g %g) range %g\n", light_state.position[0], light_state.position[1],
                     light_state.position[2], light_state.attenuation[0], light_state.attenuation[1], light_state.attenuation[2], light_state.range);
    }
    for (u32 stage = 0; stage < 4; ++stage) {
        const auto &gen = fixed.texgen[stage];
        if (gen[0] || gen[1] || gen[2] || gen[3] || fixed.texture_matrix_enable[stage])
            appendf(out, "texgen%u %04x %04x %04x %04x matrix %u\n", stage, gen[0], gen[1], gen[2], gen[3],
                    fixed.texture_matrix_enable[stage]);
    }
    appendf(out, "fog enable %u mode %08x coord %08x color %08x coefficients (%g %g %g)\n", fixed.fog_enable, fixed.fog_mode,
            fixed.fog_coord, fixed.fog_color, fixed.fog_coefficients[0], fixed.fog_coefficients[1], fixed.fog_coefficients[2]);
    return out;
}

std::string disassemble(const VSH::program_words &program, u32 start) {
    static const char *const mac_names[] = {"nop", "mov", "mul", "add", "mad", "dp3", "dph", "dp4",
                                            "dst", "min", "max", "slt", "sge", "arl", "mac14", "mac15"};
    static const char *const ilu_names[] = {"nop", "mov", "rcp", "rcc", "rsq", "exp", "log", "lit"};
    std::string out;
    for (u32 at = start; at < VSH::program_slots; ++at) {
        const u32 d1 = program[at * 4 + 1], d2 = program[at * 4 + 2], d3 = program[at * 4 + 3];
        const u32 ilu = (d1 >> 25) & 7, mac = (d1 >> 21) & 0xf, creg = (d1 >> 13) & 0xff, vreg = (d1 >> 9) & 0xf;
        const u32 out_mac = (d3 >> 24) & 0xf, out_r = (d3 >> 20) & 0xf, out_ilu = (d3 >> 16) & 0xf;
        const u32 out_o = (d3 >> 12) & 0xf, out_orb = (d3 >> 11) & 1, out_address = (d3 >> 3) & 0xff;
        const u32 out_mux = (d3 >> 2) & 1, relative = (d3 >> 1) & 1, final = d3 & 1;
        const auto operand = [&](u32 mux, u32 reg, u32 swizzle_bits, u32 negate) {
            std::string name;
            switch (mux) {
                case 1: name = reg == 12 ? "oPos" : "r" + std::to_string(reg); break;
                case 2: name = "v" + std::to_string(vreg); break;
                case 3: name = relative ? "c[a0.x+" + std::to_string(creg) + "]" : "c" + std::to_string(creg); break;
                default: name = "?"; break;
            }
            return (negate ? "-" : "") + name + swizzle(swizzle_bits);
        };
        const std::string a = operand((d2 >> 26) & 3, (d2 >> 28) & 0xf, d1 & 0xff, (d1 >> 8) & 1);
        const std::string b = operand((d2 >> 11) & 3, (d2 >> 13) & 0xf, (d2 >> 17) & 0xff, (d2 >> 25) & 1);
        const std::string c = operand((d3 >> 28) & 3, ((d2 & 3) << 2) | ((d3 >> 30) & 3), (d2 >> 2) & 0xff, (d2 >> 10) & 1);
        // The output register or constant (a vertex state program's write) the unit out_mux names.
        const std::string output = out_o ? (out_orb ? output_register(out_address) : "c" + std::to_string(out_address)) +
                                               write_mask(out_o)
                                         : "";
        appendf(out, "%3u:", at);
        if (mac == 0 && ilu == 0) {
            appendf(out, " nop%s\n", final ? "  ; final" : "");
            if (final) break;
            continue;
        }
        if (mac) {
            std::string destinations;
            if (out_mac) destinations = "r" + std::to_string(out_r) + write_mask(out_mac);
            if (!out_mux && !output.empty()) destinations += (destinations.empty() ? "" : ", ") + output;
            if (destinations.empty()) destinations = "(none)";
            std::string sources;
            switch (mac) {
                case 1: case 13: sources = a; break;
                case 3: sources = a + ", " + c; break;
                case 4: sources = a + ", " + b + ", " + c; break;
                default: sources = a + ", " + b; break;
            }
            appendf(out, " %s %s, %s", mac_names[mac], destinations.c_str(), sources.c_str());
        }
        if (ilu) {
            // With both units at work the ILU writes r1.
            std::string destinations;
            if (out_ilu) destinations = "r" + std::to_string(mac ? 1 : out_r) + write_mask(out_ilu);
            if (out_mux && !output.empty()) destinations += (destinations.empty() ? "" : ", ") + output;
            if (destinations.empty()) destinations = "(none)";
            appendf(out, "%s %s %s, %s", mac ? "  +" : "", ilu_names[ilu], destinations.c_str(), c.c_str());
        }
        appendf(out, "%s\n", final ? "  ; final" : "");
        if (final) break;
    }
    return out;
}

std::string constants(const graphics::constant_block &block) {
    std::string out;
    for (u32 i = 0; i < 192; ++i) {
        const u32 *v = &block[i * 4];
        if (!v[0] && !v[1] && !v[2] && !v[3]) continue;
        appendf(out, "c%-3u %12g %12g %12g %12g\n", i, as_float(v[0]), as_float(v[1]), as_float(v[2]), as_float(v[3]));
    }
    return out;
}
}
