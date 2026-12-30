#include "render/nvxx_renderer_vk.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "component/gpu/nvxx/primitive_faces.h"
#include "component/gpu/nvxx/texture/format.h"
#include "render/vk_context.h"

// The card draws a draw's triangles in order and its texture unit reads memory, so a triangle that reads the target it
// draws into sees what the draw's earlier triangles left there. Minority Report's jetpack smoke and wave gun draw each
// particle in two steps, all in one draw: a quad into the target's top-left corner that reads the screen where the
// particle goes, then the particle, which reads that corner. The next particle's quad draws over the corner. Read from the
// copy made before the draw, the corner gave every particle what it held before any of them (issue 64).
//
// Here each particle's quad draws into a slot of its own, in an image beside the target, and the particle reads that slot:
// a batch of as many particles as there are slots is one pass over the slots and one over the target. The quads of a batch
// read the screen as it was before the batch, so a particle shows the scene behind it but not the smoke the batch drew
// there: a dense trail comes out a little dimmer than the card's. Exact takes a batch for each particle or two, 7 to 20 ms
// of GPU time in such a frame.

namespace {
const u32 nvxx_scratch_reads_spv[] = {
#include "nvxx_scratch_reads.comp.spv.inc"
};
constexpr u32 filled = 0x1b02;

// In the target's 1x pixels, ends exclusive.
struct box {
    i32 x0, y0, x1, y1;
    [[nodiscard]] bool meets(const box &other) const {
        return x0 < other.x1 && other.x0 < x1 && y0 < other.y1 && other.y0 < y1;
    }
    [[nodiscard]] bool within(const box &other) const {
        return x0 >= other.x0 && y0 >= other.y0 && x1 <= other.x1 && y1 <= other.y1;
    }
    [[nodiscard]] box with(const box &other) const {
        return {std::min(x0, other.x0), std::min(y0, other.y0), std::max(x1, other.x1), std::max(y1, other.y1)};
    }
};

// What a batch drew, for the copy before the next: a few boxes, each merged into one it meets.
void add_drawn(std::vector<box> &drawn, box writes) {
    if (const auto meeting = std::ranges::find_if(drawn, [&](const box &earlier) { return earlier.meets(writes); });
        meeting != drawn.end()) {
        *meeting = meeting->with(writes);
    } else if (drawn.size() < 8) {
        drawn.push_back(writes);
    } else {
        for (const box &earlier : drawn) writes = writes.with(earlier);
        drawn.assign(1, writes);
    }
}

VkImageCopy one_layer(VkImageAspectFlags aspect) {
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = {aspect, 0, 0, 1};
    return region;
}
} // namespace

void NVxx_renderer::make_scratch() {
    if (!(scratch.shader = load_shader(nvxx_scratch_reads_spv, sizeof nvxx_scratch_reads_spv))) return;
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 7 * sizeof(u32)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &vertex_layout;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(ctx->device, &layout, nullptr, &scratch.layout) != VK_SUCCESS) return;
    VkComputePipelineCreateInfo compute{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    compute.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    compute.stage.module = scratch.shader;
    compute.stage.pName = "main";
    compute.layout = scratch.layout;
    if (vkCreateComputePipelines(ctx->device, pipeline_cache, 1, &compute, nullptr, &scratch.pipeline) != VK_SUCCESS)
        scratch.pipeline = VK_NULL_HANDLE;
}

void NVxx_renderer::destroy_scratch() {
    if (scratch.draws)
        std::fprintf(stderr, "\nNVxx_renderer: %llu draws of particles through a scratch corner, in %llu batches",
                     static_cast<unsigned long long>(scratch.draws), static_cast<unsigned long long>(scratch.batches_drawn));
    destroy_surface(scratch.slots);
    destroy_depth(scratch.depth);
    if (scratch.pipeline) vkDestroyPipeline(ctx->device, scratch.pipeline, nullptr);
    if (scratch.layout) vkDestroyPipelineLayout(ctx->device, scratch.layout, nullptr);
    if (scratch.shader) vkDestroyShaderModule(ctx->device, scratch.shader, nullptr);
    scratch = {};
}

// The slots: an image like the target, whose coordinates the particles' reads keep, and depth for the quads' tests. Kept
// for the next such draw.
bool NVxx_renderer::ensure_scratch_slots(const gpu_surface &target) {
    gpu_surface &slots = scratch.slots;
    depth_target &depth = scratch.depth;
    if (slots.color && slots.width == target.width && slots.height == target.height && slots.sixths == target.sixths &&
        slots.format == target.format)
        return true;
    if (slots.color)
        defer_destroy([this, old = slots, old_depth = depth]() mutable { destroy_surface(old); destroy_depth(old_depth); });
    slots = {};
    depth = {};
    slots.pitch = target.pitch;
    slots.type = target.type;
    slots.format = target.format;
    depth.width = target.width;
    depth.height = target.height;
    depth.sixths = target.sixths;
    if (make_color_image(slots, target.width, target.height, target.sixths) && make_depth_image(depth)) return true;
    destroy_surface(slots);
    destroy_depth(depth);
    return false;
}

// Whether the draw goes through a scratch corner, and then its particles and batches (scratch). `stage` reads the target.
// A target that a pass begins or ends by converting (begin_pass, end_pass) is left as it was.
// The corner is what the first triangles draw, each meeting those before it, up to the first particle. Every other triangle
// draws only into it or reads only it; a particle is a run of the first kind and then one of the second. Any other draw is
// refused at the first triangle that does neither, its vertices looked at only as far as that.
bool NVxx_renderer::plan_scratch(const NVxx::graphics::draw_capture_t &draw, u32 stage, const gpu_surface &target,
                                 bool window_clipped) {
    const NVxx::graphics::tex_stage_t &read = draw.stages[stage];
    const auto &rs = draw.rs;
    const auto &surface = draw.surface_state;
    const NVxx::texture_layout layout = NVxx::layout_of(read);
    const u32 prim = draw.parts.empty() ? draw.prim : draw.parts.front().prim;
    const u32 count = draw.parts.empty() ? draw.count : draw.parts.front().count;
    if (!scratch.pipeline || !bounds_command || !batch_vertex_set || stereo || window_clipped || target.twin || target.is_twin ||
        !target.depth || !target.depth->image || target.depth->sixths != target.sixths || target.over_zeta ||
        target.smaller_alias || target.row_inner || target.depth->under_colour || draw.parts.size() > 1 || prim < 5 || prim > 10 || draw.count_zpass || !rs.color_mask ||
        rs.front_polygon_mode != filled || rs.back_polygon_mode != filled || (rs.depth_test_enable && rs.depth_mask) ||
        rs.stencil_test_enable || ((draw.stage_program >> (stage * 5)) & 31) != 1 || !layout.linear || layout.cube ||
        layout.volume || read.offset != surface.color_offset || layout.pitch != surface.pitch ||
        NVxx::samples_across(surface.format) != 1 || NVxx::samples_down(surface.format) != 1)
        return false;
    for (u32 other = 0; other < 4; ++other)
        if (other != stage && (draw.stages[other].control0 & (1u << 30)) && draw.stages[other].offset == surface.color_offset)
            return false;

    auto &particles = scratch.particles;
    auto &batches = scratch.batches;
    particles.clear();
    batches.clear();
    scratch.copies.clear();
    scratch.shifts.clear();
    std::vector<std::array<u32, 3>> triangles;
    triangles.reserve(NVxx::primitive_triangles(prim, count));
    NVxx::primitive_faces(prim, count, true, NVxx::flat_quads::none, [&](u32 a, u32 b, u32 c, u32) {
        triangles.push_back({draw.record(a), draw.record(b), draw.record(c)});
    });
    struct place {
        f32 x, y, z, s, t;
        // On the screen, and its texture coordinate in the texture: neither holds at or behind the eye.
        bool drawn, read;
        enum : u8 { unseen, known, unbounded } state;
    };
    std::vector<place> places(draw.records);
    NVxx::VSH::core loaded;
    load_constants(draw, loaded);
    const auto at = [&](u32 record) -> const place & {
        place &p = places[record];
        if (p.state != place::unseen) return p;
        p.state = place::unbounded;
        vertex_attributes attributes;
        if (!batch_attributes(draw, record, attributes)) return p;
        const vertex v = transform_vertex(draw, attributes, 0.f, false, &loaded);
        const f32 q = v.tex[stage][3];
        p.x = v.position[0];
        p.y = v.position[1];
        p.z = v.position[2];
        p.s = v.tex[stage][0] / q;
        p.t = v.tex[stage][1] / q;
        p.drawn = v.position[3] > 0.f && std::isfinite(p.x) && std::isfinite(p.y);
        p.read = q > 0.f && std::isfinite(p.s) && std::isfinite(p.t);
        p.state = place::known;
        return p;
    };
    // A read reaches a texel past its coordinate for the filter, a write a pixel past its corners for the rounding.
    const i32 width = static_cast<i32>(target.width), height = static_cast<i32>(target.height);
    const auto bound = [&](f32 lo_x, f32 lo_y, f32 hi_x, f32 hi_y) {
        const auto pixel = [](f32 v, i32 most) { return static_cast<i32>(std::clamp(v, 0.f, static_cast<f32>(most))); };
        return box{pixel(std::floor(lo_x - 1.f), width), pixel(std::floor(lo_y - 1.f), height),
                   pixel(std::ceil(hi_x + 1.f) + 1.f, width), pixel(std::ceil(hi_y + 1.f) + 1.f, height)};
    };
    // A coordinate past the texture's edge that wraps or mirrors reads anywhere along that axis.
    const bool clamps_s = (read.address & 0xf) >= 3, clamps_t = (read.address >> 8 & 0xf) >= 3;
    struct face {
        box writes, reads;
        f32 area; // 0 for a strip's join, which draws and reads nothing; below 0 one that cannot be bounded
        f32 depth; // its farthest
    };
    const auto look = [&](u32 triangle) -> face {
        const place *corners[3];
        for (u32 i = 0; i < 3; ++i)
            if (corners[i] = &at(triangles[triangle][i]); corners[i]->state != place::known) return {{}, {}, -1.f, 0.f};
        const auto &[a, b, c] = corners;
        const auto one_place = [](const place *p, const place *q) { return p == q || (p->drawn && q->drawn && p->x == q->x && p->y == q->y); };
        if (one_place(a, b) || one_place(b, c) || one_place(c, a)) return {{}, {}, 0.f, 0.f};
        // A particle the camera is in reaches behind the eye: it may draw anywhere, and its quad, whose coordinates are the
        // particle's place on the screen, read anywhere.
        const box anywhere{0, 0, width, height};
        const bool drawn = a->drawn && b->drawn && c->drawn, read_in = a->read && b->read && c->read;
        const auto [x0, x1] = std::minmax({a->x, b->x, c->x});
        const auto [y0, y1] = std::minmax({a->y, b->y, c->y});
        const auto [s0, s1] = std::minmax({a->s, b->s, c->s});
        const auto [t0, t1] = std::minmax({a->t, b->t, c->t});
        face found{drawn ? bound(x0, y0, x1, y1) : anywhere, read_in ? bound(s0, t0, s1, t1) : anywhere,
                   drawn ? std::abs((b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y)) / 2.f : 1.f,
                   std::max({a->z, b->z, c->z})};
        if (!clamps_s && (s0 < 0.f || s1 > static_cast<f32>(layout.width))) found.reads.x0 = 0, found.reads.x1 = width;
        if (!clamps_t && (t0 < 0.f || t1 > static_cast<f32>(layout.height))) found.reads.y0 = 0, found.reads.y1 = height;
        return found;
    };

    // A quad is drawn at the near plane, in front of all the scene: none of its pixels fails the depth test (they lie
    // within a 256th of the range; Minority Report's at a 1000th).
    const f32 front = NVxx::zeta_most[(surface.format >> 4) & 0xf] / 256.f;
    const bool nearer_passes = !rs.depth_test_enable || rs.depth_func == 0x201 || rs.depth_func == 0x203 || rs.depth_func == 0x207;
    if (!nearer_passes || rs.w_buffer) return false;
    constexpr i32 largest = 256, gutter = 2;
    const u32 faces = static_cast<u32>(triangles.size());
    box corner{};
    bool started = false;
    for (u32 index = 0; index < faces; ++index) {
        const face f = look(index);
        if (f.area < 0.f) return false;
        if (f.area == 0.f) continue;
        // The first particle, even one that lies over the corner: it reads only that, and draws past it.
        const box around{corner.x0 - gutter, corner.y0 - gutter, corner.x1 + gutter, corner.y1 + gutter};
        if (started && (!f.writes.meets(corner) || (f.reads.within(around) && !f.writes.within(corner)))) break;
        corner = started ? corner.with(f.writes) : f.writes;
        started = true;
        if (corner.x1 - corner.x0 > largest || corner.y1 - corner.y0 > largest) return false;
    }
    const box near{corner.x0 - gutter, corner.y0 - gutter, corner.x1 + gutter, corner.y1 + gutter};
    const i32 corner_w = corner.x1 - corner.x0, corner_h = corner.y1 - corner.y0;
    if (corner_w <= 0 || corner_h <= 0) return false;
    // The slots, a multiple of 6 pixels from the corner at 1x: whole pixels from it at every render scale.
    const i32 pitch_x = (corner_w + 2 * gutter + 5) / 6 * 6, pitch_y = (corner_h + 2 * gutter + 5) / 6 * 6;
    const i32 base_x = gutter + ((corner.x0 - gutter) % 6 + 6) % 6, base_y = gutter + ((corner.y0 - gutter) % 6 + 6) % 6;
    const i32 columns = (width - base_x - corner_w - gutter) / pitch_x + 1;
    const i32 rows = (height - base_y - corner_h - gutter) / pitch_y + 1;
    if (width < base_x + corner_w + gutter || height < base_y + corner_h + gutter) return false;
    const u32 slots = static_cast<u32>(columns * rows);

    // Of a batch's drawing, what the copy for the next takes: a pixel more on each side at the render scale.
    const auto copy_of = [&](const box &drawn) {
        const u32 x0 = scaled(static_cast<u32>(drawn.x0), target.sixths) - (drawn.x0 ? 1 : 0);
        const u32 y0 = scaled(static_cast<u32>(drawn.y0), target.sixths) - (drawn.y0 ? 1 : 0);
        const u32 x1 = std::min(scaled(static_cast<u32>(drawn.x1), target.sixths) + 1, scaled(target.width, target.sixths));
        const u32 y1 = std::min(scaled(static_cast<u32>(drawn.y1), target.sixths) + 1, scaled(target.height, target.sixths));
        if (x1 <= x0 || y1 <= y0) return;
        VkImageCopy region = one_layer(VK_IMAGE_ASPECT_COLOR_BIT);
        region.srcOffset = region.dstOffset = {static_cast<i32>(x0), static_cast<i32>(y0), 0};
        region.extent = {x1 - x0, y1 - y0, 1};
        scratch.copies.push_back(region);
    };
    // The particle whose reads take each record, -2 for a quad's: one of both kinds, or of two particles, cannot move.
    std::vector<i32> reader(draw.records, -1);
    std::vector<box> drawn; // by the batch's particles
    f32 covered = 0.f;
    bool reading = false;
    const auto close = [&](u32 end) {
        if (reading) particles.back().read_end = end;
        else particles.back().corner_end = end;
        // Its quad covers the corner, as drawing it anew does.
        return covered >= static_cast<f32>(corner_w - 2) * static_cast<f32>(corner_h - 2);
    };
    for (u32 index = 0; index < faces; ++index) {
        const face f = look(index);
        if (f.area < 0.f) return false;
        if (f.area == 0.f) continue;
        const bool into = f.writes.within(corner);
        // A particle may cover the corner too: the next one's quad draws over it.
        if (!into && !f.reads.within(near)) return false;
        if (into && (particles.empty() || reading)) {
            if (!particles.empty() && !close(index)) return false;
            box source = f.reads;
            for (u32 next = index + 1; next < faces; ++next) {
                const face later = look(next);
                if (later.area < 0.f) return false;
                if (later.area == 0.f) continue;
                if (!later.writes.within(corner)) break;
                source = source.with(later.reads);
            }
            // A new batch where the slots run out, or for a quad that reads the corner as the last particle left it.
            const u32 particle = static_cast<u32>(particles.size());
            if (batches.empty() || particle - batches.back().first == slots ||
                (particle > batches.back().first && source.meets(near))) {
                const u32 from = static_cast<u32>(scratch.copies.size());
                for (const box &earlier : drawn) copy_of(earlier);
                batches.push_back({particle, particle, from, static_cast<u32>(scratch.copies.size())});
                drawn.clear();
            }
            const i32 slot = static_cast<i32>(batches.back().end++ - batches.back().first);
            particles.push_back({index, index, index, index, base_x + slot % columns * pitch_x - corner.x0,
                                 base_y + slot / columns * pitch_y - corner.y0});
            covered = 0.f;
            reading = false;
        } else if (!into && !reading) {
            if (particles.empty() || !close(index)) return false;
            particles.back().read_first = index;
            reading = true;
        }
        const i32 particle = static_cast<i32>(particles.size()) - 1;
        if (into && rs.depth_test_enable && !(f.depth < front)) return false;
        if (into) covered += f.area;
        else add_drawn(drawn, f.writes);
        for (const u32 record : triangles[index]) {
            if (into ? reader[record] >= 0 : reader[record] != -1 && reader[record] != particle) return false;
            reader[record] = into ? -2 : particle;
        }
    }
    if (particles.size() < 2 || !close(faces) || !ensure_scratch_slots(target)) return false;
    scratch.corner = {corner.x0, corner.y0, corner.x1, corner.y1};
    for (u32 record = 0; record < draw.records;) {
        const i32 particle = reader[record];
        u32 end = record + 1;
        while (end < draw.records && reader[end] == particle) ++end;
        if (particle >= 0)
            scratch.shifts.push_back({record, end - record, particles[static_cast<u32>(particle)].to_x,
                                      particles[static_cast<u32>(particle)].to_y});
        record = end;
    }
    return !scratch.shifts.empty();
}

// The particles' reads of the corner moved to their slots, after the transform and before every draw (bounds_command).
// The runs are cut from one walk over the records, so no record is in two of them: the dispatches need no barrier between
// them, though the validation layer, which sees the whole buffer bound to each, reports write after write.
void NVxx_renderer::shift_scratch_reads(u32 vertex_base, u32 stage, u32 sixths) {
    const auto barrier = [&](VkPipelineStageFlags readers) {
        VkMemoryBarrier written{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        written.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        written.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(bounds_command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, readers, 0, 1, &written, 0, nullptr, 0, nullptr);
    };
    barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    vkCmdBindPipeline(bounds_command, VK_PIPELINE_BIND_POINT_COMPUTE, scratch.pipeline);
    vkCmdBindDescriptorSets(bounds_command, VK_PIPELINE_BIND_POINT_COMPUTE, scratch.layout, 0, 1, &batch_vertex_set, 0, nullptr);
    const f32 middle = 0.5f * static_cast<f32>(scale_one) / static_cast<f32>(sixths);
    for (const auto &shift : scratch.shifts) {
        const struct {
            u32 first, count, stage;
            f32 dx, dy, low_x, low_y;
        } push{vertex_base + shift.record, shift.count, stage, static_cast<f32>(shift.dx), static_cast<f32>(shift.dy),
               scratch.corner[0] ? 0.f : static_cast<f32>(shift.dx) + middle, scratch.corner[1] ? 0.f : static_cast<f32>(shift.dy) + middle};
        vkCmdPushConstants(bounds_command, scratch.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        vkCmdDispatch(bounds_command, (shift.count + 63) / 64, 1, 1);
    }
    barrier(VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    bounds_recorded = false; // copy_by_box binds its own pipeline again
}

// The corner in the image's pixels, `around` 1x pixels more on every side.
VkRect2D NVxx_renderer::scratch_corner(const gpu_surface &target, i32 around) const {
    const auto pixel = [&](i32 at, u32 most) {
        return static_cast<i32>(scaled(static_cast<u32>(std::clamp(at, 0, static_cast<i32>(most))), target.sixths));
    };
    const i32 x0 = pixel(scratch.corner[0] - around, target.width), y0 = pixel(scratch.corner[1] - around, target.height);
    const i32 x1 = pixel(scratch.corner[2] + around, target.width), y1 = pixel(scratch.corner[3] + around, target.height);
    return {{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
}

// The corner as the last particle before `end` left it, into `image`: the target's copy for the next batch, the target
// itself once the draw is done.
void NVxx_renderer::leave_scratch_corner(VkCommandBuffer command, const gpu_surface &target, u32 end, VkImage image,
                                         VkImageLayout &layout) {
    const scratch_particle &last = scratch.particles[end - 1];
    const VkRect2D corner = scratch_corner(target, 0);
    const i32 sixths = static_cast<i32>(target.sixths), one = static_cast<i32>(scale_one);
    VkImageCopy region = one_layer(VK_IMAGE_ASPECT_COLOR_BIT);
    region.srcOffset = {corner.offset.x + last.to_x * sixths / one, corner.offset.y + last.to_y * sixths / one, 0};
    region.dstOffset = {corner.offset.x, corner.offset.y, 0};
    region.extent = {corner.extent.width, corner.extent.height, 1};
    image_barrier(command, scratch.slots.color, VK_IMAGE_ASPECT_COLOR_BIT, scratch.slots.color_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    image_barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(command, scratch.slots.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
}

// A batch's quads into their slots, between the target's passes. The pipeline, its state and sets stay the draw's, whose
// quads read the target's copy: brought up to date with what the batch before drew, the corner included.
void NVxx_renderer::draw_scratch_quads(VkCommandBuffer command, gpu_surface &target, const scratch_batch &batch, u32 first_index,
                                       VkImageLayout drawn_layout) {
    gpu_surface &slots = scratch.slots;
    depth_target &depth = scratch.depth;
    if (batch.copies_end != batch.copies_first) {
        image_barrier(command, target.color, VK_IMAGE_ASPECT_COLOR_BIT, target.color_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        image_barrier(command, target.copy, VK_IMAGE_ASPECT_COLOR_BIT, target.copy_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyImage(command, target.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target.copy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       batch.copies_end - batch.copies_first, scratch.copies.data() + batch.copies_first);
    }
    if (batch.first) leave_scratch_corner(command, target, batch.first, target.copy, target.copy_layout);

    // Every slot starts as the corner.
    const auto across = [&](i32 pixels) { return pixels * static_cast<i32>(target.sixths) / static_cast<i32>(scale_one); };
    const VkRect2D corner = scratch_corner(target, 0), near = scratch_corner(target, 2);
    scratch.regions.clear();
    for (u32 p = batch.first; p < batch.end; ++p) {
        VkImageCopy region = one_layer(VK_IMAGE_ASPECT_COLOR_BIT);
        region.srcOffset = {near.offset.x, near.offset.y, 0};
        region.dstOffset = {near.offset.x + across(scratch.particles[p].to_x), near.offset.y + across(scratch.particles[p].to_y), 0};
        region.extent = {near.extent.width, near.extent.height, 1};
        scratch.regions.push_back(region);
    }
    image_barrier(command, target.copy, VK_IMAGE_ASPECT_COLOR_BIT, target.copy_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    image_barrier(command, slots.color, VK_IMAGE_ASPECT_COLOR_BIT, slots.color_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(command, target.copy, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slots.color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   static_cast<u32>(scratch.regions.size()), scratch.regions.data());
    image_barrier(command, target.copy, VK_IMAGE_ASPECT_COLOR_BIT, target.copy_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    image_barrier(command, slots.color, VK_IMAGE_ASPECT_COLOR_BIT, slots.color_layout, drawn_layout);
    image_barrier(command, depth.image, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, depth.layout,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = slots.color_view;
    color.imageLayout = drawn_layout;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingAttachmentInfo tested{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    tested.imageView = depth.view;
    tested.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    tested.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; // the quads lie in front of everything (plan_scratch)
    tested.clearValue.depthStencil = {1.f, 0};
    tested.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    VkRenderingInfo pass{VK_STRUCTURE_TYPE_RENDERING_INFO};
    pass.renderArea.extent = {scaled(target.width, target.sixths), scaled(target.height, target.sixths)};
    pass.layerCount = 1;
    pass.colorAttachmentCount = 1;
    pass.pColorAttachments = &color;
    pass.pDepthAttachment = pass.pStencilAttachment = &tested;
    ctx->CmdBeginRendering(command, &pass);
    for (u32 p = batch.first; p < batch.end; ++p) {
        const scratch_particle &particle = scratch.particles[p];
        const i32 dx = across(particle.to_x), dy = across(particle.to_y);
        const VkViewport moved{static_cast<f32>(dx), static_cast<f32>(dy), static_cast<f32>(pass.renderArea.extent.width),
                               static_cast<f32>(pass.renderArea.extent.height), 0.f, 1.f};
        const VkRect2D slot{{corner.offset.x + dx, corner.offset.y + dy}, corner.extent};
        vkCmdSetViewport(command, 0, 1, &moved);
        vkCmdSetScissor(command, 0, 1, &slot);
        vkCmdDrawIndexed(command, (particle.corner_end - particle.corner_first) * 3, 1, first_index + particle.corner_first * 3, 0, 0);
    }
    ctx->CmdEndRendering(command);
    image_barrier(command, slots.color, VK_IMAGE_ASPECT_COLOR_BIT, slots.color_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    ++scratch.batches_drawn;
}
