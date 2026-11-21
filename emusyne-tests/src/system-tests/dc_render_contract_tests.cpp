#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <vector>
#include "render/dc_gpu_renderer_vk.h"
#include "render/vk_context.h"
#include "system/dreamcast/holly/dc_holly.h"

using namespace DREAMCAST::HOLLY;
namespace {
void check(bool ok, const char *what) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); std::abort(); }
}

VKAPI_ATTR VkBool32 VKAPI_CALL validation(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT *data, void *user) {
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        ++*static_cast<unsigned *>(user); std::fprintf(stderr, "%s\n", data->pMessage);
    }
    return VK_FALSE;
}

void fill16(core &h, u32 base, u32 bytes, u16 value) {
    for (u32 i = 0; i < bytes; i += 2) {
        h.RAM[(base + i) & 0x7fffff] = value & 255;
        h.RAM[(base + i + 1) & 0x7fffff] = value >> 8;
    }
    h.mark_vram_written(base, bytes);
}

// A render handed to a renderer as the machine hands it over: the registers as they are, and the VRAM
// pages whose versions changed since that renderer last had them.
void hand_over(core &h, dc_gpu_renderer &renderer, std::vector<u64> &handed, core::render_snapshot_t &pass) {
    h.capture_registers(pass.regs);
    std::vector<u16> pages;
    std::vector<u8> bytes;
    std::vector<u64> versions;
    for (u32 page = 0; page < core::VRAM_NPAGES; ++page) {
        const u64 version = h.vram_page_epoch[page].load();
        if (handed[page] == version) continue;
        handed[page] = version;
        pages.push_back(u16(page));
        versions.push_back(version);
        bytes.insert(bytes.end(), h.RAM + size_t(page) * 4096, h.RAM + size_t(page + 1) * 4096);
    }
    renderer.apply_pages(pages.data(), pages.size(), bytes.data(), versions.data());
}
}

int main() {
    auto h = std::make_unique<core>(nullptr);
    TCW tcw{}; TSP_WORD tsp{};
    tcw.normal.pixel_format = 1; // RGB565
    tcw.normal.tex_addr = 0x7ffff8 / 8;
    tcw.normal.scan_order = 1;
    fill16(*h, 0x7ffff8, 128, 0xf800);
    std::vector<u32> decoded(64);
    h->decode_texture_to_rgba(tcw, tsp, decoded.data());
    check(std::all_of(decoded.begin(), decoded.end(), [](u32 v) { return v == 0xff0000ff; }), "decode across VRAM wrap");
    const auto first = h->texture_version(tcw, tsp);
    h->RAM[2] = 1; h->mark_vram_written(2, 1);
    check(first != h->texture_version(tcw, tsp), "wrapped tail invalidates without frame advance");
    auto before = h->vram_range_epoch(0, 0x800000);
    h->mark_vram_written(0x7ffffc, 8);
    check(h->vram_range_epoch(0, 4) > before && h->vram_range_epoch(0x7ffffc, 4) > before, "mark both wrapped pages");
    check(h->vram_range_epoch(0, 0) == 0, "empty range has no pages");
    h->mark_vram_written(0x1234, 0x800000);
    check(h->vram_range_epoch(0, 1) == h->vram_range_epoch(0x7fffff, 1), "full aperture covers every page");
    tcw.normal.tex_addr = 0;
    tcw.normal.mipmapped = 1;
    auto hash = h->texture_source_hash(tcw, tsp);
    h->RAM[8] ^= 255; h->mark_vram_written(8, 1);
    check(hash != h->texture_source_hash(tcw, tsp), "hash includes lower mip levels");
    tcw.normal.mipmapped = 0;
    tcw.normal.stride_select = 1;
    h->TEXT_CONTROL.stride = 31;
    u32 base, size; h->texture_vram_range(tcw, tsp, base, size);
    check(size == ((7 * 992) + 8) * 2, "stride footprint includes the last row");
    auto dep = h->texture_version(tcw, tsp);
    h->TEXT_CONTROL.stride = 1;
    check(dep != h->texture_version(tcw, tsp), "stride register is a texture dependency");
    // A 64-bit-order range's 32-bit-area spans hold exactly its words (a pending render's footprint).
    for (const auto [from, length] : {std::pair<u32, u32>{0, 8}, {4, 4}, {8, 4}, {0x1002, 0x2000}, {0x7ffff0, 0x20},
                                      {0x123456, 0x40001}}) {
        std::vector<bool> words(0x80'0000 / 4), spanned(0x80'0000 / 4);
        for (u32 at = from & ~3u; at < from + length; at += 4) words[pvr_unmap32(at & 0x7fffff) / 4] = true;
        core::for_area32_spans(from, from + length, [&](u32 begin, u32 end) {
            for (u32 at = begin; at < end; at += 4) spanned[at / 4] = true;
        });
        check(words == spanned, "64-bit-order range as 32-bit-area spans");
    }
    // TA_LIST_INIT starts a display list; TA_LIST_CONT (bit 31) starts its next list input. A continuation
    // keeps TA_NEXT_OPB and TA_ITP_CURRENT, reads back 0, and the TA lays that input's OPBs out at the new
    // TA_OL_BASE, pointed at by the tile's next region array entry.
    {
        bool ok = true;
        const auto wr = [&](u32 addr, u32 value) { h->write_io(addr, 4, value, &ok); };
        const auto rd = [&](u32 addr) { return u32(h->read_io(addr, 4, &ok)); };
        const auto vram = [&](u32 area32) -> u32 & { return *reinterpret_cast<u32 *>(h->RAM + pvr_map32(area32)); };
        constexpr u32 region = 0x200000, input0 = 0x210000, input1 = 0x210100;
        const u32 entries[] = {0x10000000, input0, 0x80000000, 0x80000000, 0x80000000,  // tile 0, first input
                               0xC0000000, input1, 0x80000000, 0x80000000, 0x80000000}; // tile 0, last input
        for (u32 i = 0; i < 10; i++) vram(region + i * 4) = entries[i];                  // type 1: 5 words each
        vram(input0) = vram(input1) = 0;
        wr(0x005F813C, 0);        // TA_GLOB_TILE_CLIP: one tile
        wr(0x005F8140, 1);        // TA_ALLOC_CTRL: opaque OPBs of 8 words
        wr(0x005F802C, region);   // REGION_BASE
        wr(0x005F8124, input0);   // TA_OL_BASE
        wr(0x005F8128, 0x300000); // TA_ISP_BASE
        wr(0x005F8164, 0x220000); // TA_NEXT_OPB_INIT
        wr(0x005F8144, 0x80000000);
        check(rd(0x005F8134) == 0x220000 && rd(0x005F8138) == 0x300000, "TA_LIST_INIT loads TA_NEXT_OPB and TA_ITP_CURRENT");
        check(vram(input0) == input0 && h->ta_context_addr() == input0, "TA_LIST_INIT lays out the first input's OPBs");
        wr(0x005F8128, 0x310000);
        wr(0x005F8164, 0x230000);
        wr(0x005F8124, input1);
        wr(0x005F8160, 0x80000000);
        check(rd(0x005F8160) == 0, "TA_LIST_CONT reads back 0");
        check(rd(0x005F8134) == 0x220000 && rd(0x005F8138) == 0x300000, "TA_LIST_CONT keeps TA_NEXT_OPB and TA_ITP_CURRENT");
        check(vram(input1) == input1 && h->ta_context_addr() == input0, "TA_LIST_CONT lays out the next input's OPBs");
        vram(input1) = 0;
        wr(0x005F8160, 0);
        check(vram(input1) == 0 && h->ta_render_pass == 1, "TA_LIST_CONT with bit 31 clear does nothing");
        vram(input0) = 0;
        wr(0x005F8124, input0);
        wr(0x005F8144, 0x80000000);
        check(rd(0x005F8134) == 0x230000 && rd(0x005F8138) == 0x310000, "TA_LIST_INIT after TA_LIST_CONT starts over");
        check(vram(input0) == input0 && h->ta_render_pass == 0, "TA_LIST_INIT after TA_LIST_CONT takes the first input");
        check(ok, "TA registers decode");
        // A 320x240 screen's region array: 10x8 tiles, the last flagged. CORE writes back no further.
        constexpr u32 tiles = 0x220000;
        for (u32 t = 0; t < 80; t++) {
            vram(tiles + t * 20) = ((t / 10) << 8) | ((t % 10) << 2) | (t == 79 ? 0x80000000u : 0u);
            for (u32 w = 1; w < 5; w++) vram(tiles + t * 20 + w * 4) = 0x80000000;
        }
        wr(0x005F802C, tiles);
        u16 region_w = 0, region_h = 0;
        h->region_extent(region_w, region_h);
        check(region_w == 320 && region_h == 256, "the region array's tiles span 320x256");
    }
    // A store from a wider buffer reads its rows at the buffer's pitch.
    {
        const u32 drawn[] = {0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff};
        h->store_framebuffer_rgba(drawn + 1, 1, 2, 0x100000, 2, 1, 0, 2); // 565, 1x2, from a 2-wide buffer
        const auto texel = [&](u32 at) { return *reinterpret_cast<u16 *>(h->RAM + pvr_map32(at)); };
        check(texel(0x100000) == 0x07e0 && texel(0x100002) == 0xffff, "a store reads its rows at the pitch");
    }

    vk_context context;
    check(context.init(nullptr, true), "Vulkan context");
    unsigned errors = 0;
    VkDebugUtilsMessengerEXT messenger{};
    auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(context.instance, "vkCreateDebugUtilsMessengerEXT"));
    auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(context.instance, "vkDestroyDebugUtilsMessengerEXT"));
    if (context.debug_messenger && create && destroy) {
        VkDebugUtilsMessengerCreateInfoEXT info{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
        info.pfnUserCallback = validation; info.pUserData = &errors;
        check(create(context.instance, &info, nullptr, &messenger) == VK_SUCCESS, "validation listener");
    }
    dc_gpu_renderer renderer;
    check(renderer.setup(&context, 64, 64), "renderer setup");
    core::render_snapshot_t s{};
    s.fb_w = s.fb_h = 64; s.clip_x1 = s.clip_y1 = 63;
    auto &p = s.lists[0].push(); p = POLY{};
    p.pcw.texture = 1; p.num_vtx = 3;
    p.tcw.normal.pixel_format = 5; // pal4
    p.isp_tsp_word.depth_compare_mode = 7;
    p.tsp_word.fog_ctrl = 2;
    for (auto &v : p.vtx) { v.z = 1; v.a = v.r = v.g = v.b = 1; v.u = v.v = 0.1f; }
    p.vtx[1].x = 128; p.vtx[2].y = 128;
    std::memset(h->RAM, 0, 128); h->mark_vram_written(0, 128);
    h->PAL_RAM_CTRL = 3;
    std::vector<u32> pixels(64 * 64);
    std::vector<u64> handed(core::VRAM_NPAGES, ~0ull);
    auto render_color = [&](u32 expected, const char *what) {
        hand_over(*h, renderer, handed, s);
        renderer.render_display(s, nullptr);
        check(renderer.read_rgba(pixels.data()), "GPU readback");
        if (pixels[16 * 64 + 16] != expected)
            std::fprintf(stderr, "pixel %08x expected %08x (%s)\n", pixels[16 * 64 + 16], expected, what);
        check(pixels[16 * 64 + 16] == expected, what);
    };
    h->PALETTE_RAM[0] = 0xffff0000; render_color(0xff0000ff, "initial palette red");
    h->PALETTE_RAM[0] = 0xff00ff00; render_color(0xff00ff00, "palette-only update green");
    h->PALETTE_RAM[0] = 0x001f; h->PAL_RAM_CTRL = 1;
    render_color(0xffff0000, "palette format update blue");
    h->PALETTE_RAM[1] = 0xf800;
    std::memset(h->RAM, 0x11, 32); h->mark_vram_written(0, 32);
    render_color(0xff0000ff, "same-frame index update red");
    p.tcw = TCW{}; p.tcw.normal.pixel_format = 1; p.tcw.normal.scan_order = 1;
    p.tcw.normal.tex_addr = 0x7ffff8 / 8;
    fill16(*h, 0x7ffff8, 128, 0x07e0);
    render_color(0xff00ff00, "GPU wraps texture footprint");
    fill16(*h, 0x7ffff8, 128, 0x001f);
    render_color(0xffff0000, "GPU redecodes same-frame wrap write");
    // RTT must publish before the next pass and must preserve the visible target.
    core::render_snapshot_t rtt{};
    rtt.fb_w = rtt.fb_h = 8; rtt.fb_stride = 16;
    rtt.fb_addr = 0x01004000; rtt.fb_packmode = 1;
    rtt.bg_r = 1; rtt.clip_x1 = rtt.clip_y1 = 7;
    hand_over(*h, renderer, handed, rtt);
    std::vector<u32> drawn(8 * 8);
    renderer.render_rtt(rtt, drawn.data(), 0, 1);
    h->store_framebuffer_rgba(drawn.data(), 8, 8, rtt.fb_addr, rtt.fb_stride, rtt.fb_packmode, rtt.regs.fb_kval);
    check(renderer.read_rgba(pixels.data()) && pixels[16 * 64 + 16] == 0xffff0000, "RTT preserves scanout image");
    p.tcw.normal.tex_addr = 0x4000 / 8;
    render_color(0xff0000ff, "later draw samples committed RTT");
    // A texture sampling a render to a texture from its copy (rtt_view) sees what it sees once the
    // render is stored and decoded from VRAM: every texel, each format read over each 16-bit packing.
    {
        core::render_snapshot_t target{};
        target.fb_w = target.fb_h = 64; target.fb_stride = 128;
        target.fb_addr = 0x01010000; target.clip_x1 = target.clip_y1 = 63;
        auto &shaded = target.lists[0].push(); shaded = POLY{};
        shaded.pcw.gouraud = 1; shaded.num_vtx = 3;
        shaded.isp_tsp_word.depth_compare_mode = 7;
        shaded.tsp_word.fog_ctrl = 2; shaded.tsp_word.use_alpha = 1;
        shaded.vtx[1].x = 128; shaded.vtx[2].y = 128;
        core::render_snapshot_t sample = s;
        sample.lists[0].clear();
        auto &textured = sample.lists[0].push(); textured = POLY{};
        textured.pcw.texture = 1; textured.num_vtx = 3;
        textured.isp_tsp_word.depth_compare_mode = 7;
        textured.tsp_word.fog_ctrl = 2; textured.tsp_word.use_alpha = 1;
        textured.tsp_word.tex_u_size = textured.tsp_word.tex_v_size = 3;  // 64x64
        textured.tcw.normal.scan_order = 1;
        textured.tcw.normal.tex_addr = 0x10000 / 8;
        for (auto &v : textured.vtx) { v.z = 1; v.a = v.r = v.g = v.b = 1; }
        textured.vtx[1].x = 128; textured.vtx[1].u = 2;
        textured.vtx[2].y = 128; textured.vtx[2].v = 2;
        std::vector<u32> viewed(64 * 64), stored(64 * 64), result(64 * 64);
        u64 drawing = 1;
        for (u32 format = 0; format < 3; ++format)
            for (u32 packmode = 0; packmode < 4; ++packmode)
                for (u32 kval : {0x00u, 0x80u}) {
                    if (packmode && kval) continue;
                    ++drawing;
                    const float shade = float(drawing) / 32.0f;
                    shaded.vtx[0].r = 1; shaded.vtx[0].g = shade; shaded.vtx[0].b = 0.3f; shaded.vtx[0].a = 0.2f;
                    shaded.vtx[1].r = 0; shaded.vtx[1].g = 1; shaded.vtx[1].b = 1 - shade; shaded.vtx[1].a = 0.9f;
                    shaded.vtx[2].r = shade; shaded.vtx[2].g = 0.25f; shaded.vtx[2].b = 1; shaded.vtx[2].a = 0.55f;
                    for (auto &v : shaded.vtx) v.z = 1;
                    target.fb_packmode = packmode;
                    textured.tcw.normal.pixel_format = format;
                    // VRAM holds one value there until the render is stored: a texture decoding it is flat.
                    fill16(*h, 0x10000, 64 * 64 * 2, 0x5555);
                    hand_over(*h, renderer, handed, target);
                    renderer.render_rtt(target, result.data(), 1, drawing);
                    renderer.views = {{(u64(textured.tcw.normal.u) << 6) | (textured.tsp_word.u & 0x3F), 1, drawing, 0, 64,
                                       64, 64, u8(format), u8(packmode), u8(kval)}};
                    hand_over(*h, renderer, handed, sample);
                    renderer.render_display(sample, nullptr);
                    check(renderer.read_rgba(viewed.data()), "GPU readback");
                    h->store_framebuffer_rgba(result.data(), 64, 64, target.fb_addr, target.fb_stride, packmode, kval);
                    renderer.views.clear();
                    hand_over(*h, renderer, handed, sample);
                    renderer.render_display(sample, nullptr);
                    check(renderer.read_rgba(stored.data()), "GPU readback");
                    check(std::adjacent_find(stored.begin(), stored.end(), std::not_equal_to<>()) != stored.end(),
                          "the render shades its texels");
                    if (viewed != stored)
                        std::fprintf(stderr, "format %u packmode %u kval %02x: view %08x stored %08x\n", format, packmode, kval,
                                     viewed[0], stored[0]);
                    check(viewed == stored, "a view of a render's copy samples as its stored texels");
                }
        // A render for the scanout copies its output for VRAM with the render: read_guest_rgba's pixels.
        hand_over(*h, renderer, handed, sample);
        std::vector<u32> copied(640 * 480), guest(640 * 480);
        renderer.render_display(sample, nullptr, copied.data(), 2, ++drawing);
        check(renderer.read_guest_rgba(guest.data()) && copied == guest,
              "a render's copy for VRAM is its output at the guest's size");
    }
    // The interlock and atomic A-buffer variants share shading/layout, but retain
    // their own fragment storage strategy. Exercise both on supported devices.
    const bool interlock = context.frag_shader_interlock;
    const POLY translucent = p;
    s.lists[0].clear();
    auto &tp = s.lists[2].push(); tp = translucent;
    tp.tsp_word.SRC_alpha_instr = 1; tp.tsp_word.DST_alpha_instr = 0;
    renderer.oit_mode = dc_gpu_renderer::oit_t::abuffer;
    render_color(0xff0000ff, "A-buffer shading");
    context.frag_shader_interlock = false;
    dc_gpu_renderer atomic_renderer;
    check(atomic_renderer.setup(&context, 64, 64), "atomic A-buffer setup");
    atomic_renderer.oit_mode = dc_gpu_renderer::oit_t::abuffer;
    std::vector<u64> atomic_handed(core::VRAM_NPAGES, ~0ull);
    hand_over(*h, atomic_renderer, atomic_handed, s);
    atomic_renderer.render_display(s, nullptr);
    check(atomic_renderer.read_rgba(pixels.data()) && pixels[16 * 64 + 16] == 0xff0000ff,
          "atomic A-buffer shading");
    atomic_renderer.teardown();
    context.frag_shader_interlock = interlock;
    s.lists[2].clear(); s.lists[0].push() = translucent;
    renderer.oit_mode = dc_gpu_renderer::oit_t::sorted;
    // 24-bit writeback used to return before dirty tracking, and interleaved
    // scanout used to mark the CPU address instead of the texture address.
    const u32 one = 0xff123456;
    before = h->vram_range_epoch(pvr_map32(0x100000), 4);
    h->write_framebuffer_rgba(&one, 1, 1, 0x100000, 3, 4);
    check(h->vram_range_epoch(pvr_map32(0x100000), 4) > before, "24-bit interleaved writeback invalidates textures");
    renderer.teardown();
    check(errors == 0, "Vulkan validation errors");
    if (messenger) destroy(context.instance, messenger, nullptr);
    context.destroy();
    std::puts("Dreamcast render/cache contracts passed (native GPU, no guest CPU).");
}
