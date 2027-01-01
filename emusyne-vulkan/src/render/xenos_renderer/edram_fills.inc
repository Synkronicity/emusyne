void xenos_renderer::phase(phase_note next) {
    if (!phase_pool || 2 + phase_notes.size() >= PHASE_QUERIES) return;
    vkCmdWriteTimestamp(phase_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, phase_pool, static_cast<u32>(2 + phase_notes.size()));
    phase_notes.push_back(phase_now);
    phase_now = next;
}

bool xenos_renderer::whole_tiles(const target &t, const pixel_rect &area) {
    const i32 tw = static_cast<i32>(tile_width(t.msaa, wide_target(t.depth, t.format))), th = static_cast<i32>(tile_height(t.msaa));
    if (area.x0 < 0 || area.y0 < 0 || area.x1 <= area.x0 || area.y1 <= area.y0) return false;
    return !(area.x0 % tw) && !(area.y0 % th) && (!(area.x1 % tw) || area.x1 >= static_cast<i32>(t.width)) && (!(area.y1 % th) || area.y1 >= static_cast<i32>(t.height));
}

void xenos_renderer::fill_tiles(const target &t, const pixel_rect &area, const edram_fill &f) {
    const u32 tw = tile_width(t.msaa, wide_target(t.depth, t.format)), th = tile_height(t.msaa), per_row = (t.pitch + tw - 1) / tw;
    const u32 x1 = std::min(static_cast<u32>(area.x1), t.width), y1 = std::min(static_cast<u32>(area.y1), t.height);
    u64 marked = 0;
    target *loser = nullptr;
    for (u32 ty = static_cast<u32>(area.y0) / th; ty * th < y1; ++ty)
        for (u32 tx = static_cast<u32>(area.x0) / tw; tx * tw < x1 && tx < per_row; ++tx) {
            const u32 k = (t.base + ty * per_row + tx) % EDRAM_TILES;
            const u64 from = edram_owner[k];
            if (from && from != FILLED && from != marked) {
                if (const auto lost = targets.find(from); lost != targets.end()) lost->second.synced_at = 0, loser = &lost->second;
                else loser = nullptr;
                marked = from;
            }
            if (loser && from == marked && loser->words_tiles) loser->word_tile(k, false);
            edram_owner[k] = FILLED;
            edram_fills[k] = f;
            forget_owed(k);
        }
}

template <typename F>
bool xenos_renderer::fill_half(VkCommandBuffer cb, const target &t, const pixel_rect &area, VkImageAspectFlags aspect, const edram_fill &half, F &&end_pass) {
    const bool depth = aspect == VK_IMAGE_ASPECT_DEPTH_BIT;
    const u32 kept_bits = depth ? 0xffu : ~0xffu;
    if (!whole_tiles(t, area)) return false;
    const u32 tw = tile_width(t.msaa, false), th = tile_height(t.msaa), per_row = (t.pitch + tw - 1) / tw;
    const u32 x1 = std::min(static_cast<u32>(area.x1), t.width), y1 = std::min(static_cast<u32>(area.y1), t.height);
    const auto each = [&](const auto &f) {
        for (u32 ty = static_cast<u32>(area.y0) / th; ty * th < y1; ++ty)
            for (u32 tx = static_cast<u32>(area.x0) / tw; tx * tw < x1 && tx < per_row; ++tx)
                if (!f((t.base + ty * per_row + tx) % EDRAM_TILES)) return false;
        return true;
    };
    u64 known = 0;
    if (!each([&](u32 k) {
            const u64 from = edram_owner[k];
            if (from == FILLED) return edram_fills[k].depth;
            if (from == known) return from != 0;
            const auto it = targets.find(from);
            if (it == targets.end() || !it->second.depth) return false;
            known = from;
            return true;
        }))
        return false;
    std::map<u64, std::vector<VkRect2D>> rects;
    each([&](u32 k) {
        const u64 from = edram_owner[k];
        if (from == FILLED) {
            edram_fill &f = edram_fills[k];
            if (depth) f.z = half.z;
            else f.stencil = half.stencil;
            f.raw[0] = f.raw[1] = (f.raw[0] & kept_bits) | (half.raw[0] & ~kept_bits);
            return true;
        }
        target &u = targets.find(from)->second;
        if (depth && u.words_tiles) u.word_tile(k, false);
        const u32 utw = tile_width(u.msaa, false), uth = tile_height(u.msaa), u_row = (u.pitch + utw - 1) / utw, at = (k + EDRAM_TILES - u.base % EDRAM_TILES) % EDRAM_TILES;
        const u32 ux = at % u_row * utw, uy = at / u_row * uth;
        if (ux >= u.width || uy >= u.height) return true;
        const VkRect2D r{{static_cast<i32>(ux), static_cast<i32>(uy)}, {std::min(utw, u.width - ux), std::min(uth, u.height - uy)}};
        auto &list = rects[from];
        if (!list.empty() && list.back().offset.y == r.offset.y && list.back().offset.x + static_cast<i32>(list.back().extent.width) == r.offset.x)
            list.back().extent.width += r.extent.width;
        else list.push_back(r);
        return true;
    });
    for (auto &[key, list] : rects) {
        target &u = targets.find(key)->second;
        std::vector<VkClearRect> at; // (rows of one span joined)
        for (const VkRect2D &r : list) {
            const auto above = std::find_if(at.begin(), at.end(), [&](const VkClearRect &p) {
                return p.rect.offset.x == r.offset.x && p.rect.extent.width == r.extent.width && p.rect.offset.y + static_cast<i32>(p.rect.extent.height) == r.offset.y;
            });
            if (above != at.end()) above->rect.extent.height += r.extent.height;
            else at.push_back({r, 0, 1});
        }
        VkExtent2D extent{u.width, u.height};
        const VkFramebuffer fb = own_framebuffer(u, extent);
        if (!fb) {
            report_unmodelled("xenos renderer", "a depth target's own framebuffer could not be made: its depth or stencil not cleared");
            continue;
        }
        end_pass();
        phase(phase_note{PHASE_CLEAR, static_cast<u8>(u.samples), static_cast<u16>(u.width), static_cast<u16>(u.height), static_cast<u32>(at.size()), u.img.format});
        VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rbi.renderPass = pass_for(formats{}, u.msaa);
        rbi.framebuffer = fb;
        rbi.renderArea = {{0, 0}, extent};
        vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        VkClearAttachment a{aspect, 0, {}};
        fill_value(u, half, a.clearValue);
        if (depth && u.depth_format != t.depth_format) { // (the same word, read in this one's format)
            const u32 d = half.raw[0] >> 8;
            a.clearValue.depthStencil.depth = u.depth_format ? std::min(1.0f, from_20e4(d)) : static_cast<float>(d) / 16777215.0f;
        }
        vkCmdClearAttachments(cb, 1, &a, static_cast<u32>(at.size()), at.data());
        vkCmdEndRenderPass(cb);
        phase(PHASE_OTHER);
    }
    ++(depth ? depth_fills : stencil_fills);
    return true;
}

bool xenos_renderer::colour_fill(u32 format, const std::array<float, 4> &v, edram_fill &f) const {
    f = {};
    f.format = format;
    const auto clamped = [](float x, float lo, float hi) { return std::isnan(x) ? 0.0f : std::clamp(x, lo, hi); };
    const auto unorm = [&](float x, float most) { return static_cast<u32>(std::nearbyint(clamped(x, 0.0f, 1.0f) * most)); };
    const auto each = [&](auto &&of) { for (u32 i = 0; i < 4; ++i) f.v[i] = of(v[i]); };
    switch (format) {
        case 0:
            each([&](float x) { return clamped(x, 0.0f, 1.0f); });
            for (u32 i = 0; i < 4; ++i) f.raw[0] |= unorm(v[i], 255.0f) << (8 * i);
            break;
        case 1: // gamma: its curve's two ends alone
            for (u32 i = 0; i < 3; ++i)
                if (v[i] != 0.0f && v[i] != 1.0f) return false;
            each([&](float x) { return clamped(x, 0.0f, 1.0f); });
            for (u32 i = 0; i < 4; ++i) f.raw[0] |= unorm(v[i], 255.0f) << (8 * i);
            break;
        case 2:
            each([&](float x) { return clamped(x, 0.0f, 1.0f); });
            f.raw[0] = unorm(v[0], 1023.0f) | unorm(v[1], 1023.0f) << 10 | unorm(v[2], 1023.0f) << 20 | unorm(v[3], 3.0f) << 30;
            break;
        case 3: case 0xc:
            each([&](float x) { return clamped(x, 0.0f, 31.875f); });
            for (u32 i = 0; i < 3; ++i) {
                u32 bits = 0;
                while (bits < 1023 && from_7e3(bits) < f.v[i]) ++bits;
                if (from_7e3(bits) != f.v[i]) return false; // (a value of its steps only)
                f.raw[0] |= bits << (10 * i);
            }
            f.raw[0] |= unorm(v[3], 3.0f) << 30;
            break;
        case 4: case 5: {
            each([&](float x) { return clamped(x, -32.0f, 32.0f); });
            u16 h[4];
            for (u32 i = 0; i < 4; ++i) h[i] = static_cast<u16>(static_cast<i16>(std::nearbyint(f.v[i] / 32.0f * 32767.0f)));
            f.raw = {h[0] | u32{h[1]} << 16, h[2] | u32{h[3]} << 16};
        } break;
        case 6: case 7: {
            f.v = v;
            u32 h[4];
            for (u32 i = 0; i < 4; ++i) h[i] = float_to_half(v[i]);
            f.raw = {h[0] | h[1] << 16, h[2] | h[3] << 16};
        } break;
        case 0xe: f.v = v, f.raw[0] = std::bit_cast<u32>(v[0]); break;
        case 0xf: f.v = v, f.raw = {std::bit_cast<u32>(v[0]), std::bit_cast<u32>(v[1])}; break;
        default: return false;
    }
    if (!wide_target(false, format)) f.raw[1] = f.raw[0];
    return true;
}

bool xenos_renderer::fill_value(const target &t, const edram_fill &f, VkClearValue &value) const {
    value = {};
    if (t.depth && f.depth) {
        value.depthStencil = {f.z, f.stencil};
        return true;
    }
    if (!t.depth && !f.depth && t.format == f.format) {
        std::copy(f.v.begin(), f.v.end(), value.color.float32);
        return true;
    }
    if (!(wide_target(t.depth, t.format)) && f.raw[0] != f.raw[1]) return false; // (its two words by turns)
    const u32 lo = f.raw[0], hi = f.raw[1];
    if (t.depth) {
        value.depthStencil = {t.depth_format ? std::min(1.0f, from_20e4(lo >> 8)) : static_cast<float>(lo >> 8) / 16777215.0f, lo & 0xff};
        return true;
    }
    float *const v = value.color.float32;
    switch (t.format) {
        case 0:
            for (u32 i = 0; i < 4; ++i) v[i] = static_cast<float>((lo >> (8 * i)) & 0xff) / 255.0f;
            return true;
        case 1:
            for (u32 i = 0; i < 4; ++i) {
                const float g = static_cast<float>((lo >> (8 * i)) & 0xff);
                // (xenos_gamma_to_linear's curve, for a target that holds linear values.)
                v[i] = i == 3 || !gamma_as_linear ? g / 255.0f : g < 64.0f ? g / 1024.0f : g < 96.0f ? (g - 32.0f) / 512.0f : g < 192.0f ? (g - 64.0f) / 256.0f : (g - 128.0f) / 128.0f;
            }
            return true;
        case 2: case 3: case 0xc:
            for (u32 i = 0; i < 3; ++i) v[i] = t.format == 2 ? static_cast<float>((lo >> (10 * i)) & 0x3ff) / 1023.0f : from_7e3((lo >> (10 * i)) & 0x3ff);
            v[3] = static_cast<float>(lo >> 30) / 3.0f;
            return true;
        case 4: case 5:
            for (u32 i = 0; i < 4; ++i) v[i] = std::max(-1.0f, static_cast<i16>((i < 2 ? lo : hi) >> (16 * (i & 1))) / 32767.0f) * 32.0f;
            return true;
        case 6: case 7:
            for (u32 i = 0; i < 4; ++i) v[i] = half_to_float(static_cast<u16>((i < 2 ? lo : hi) >> (16 * (i & 1))));
            return true;
        case 0xe: v[0] = std::bit_cast<float>(lo); return true;
        case 0xf: v[0] = std::bit_cast<float>(lo), v[1] = std::bit_cast<float>(hi); return true;
        default: return false;
    }
}

VkRenderPass xenos_renderer::clearing_pass(const target &t) {
    const std::pair key{t.depth ? VK_FORMAT_UNDEFINED : t.img.format, t.msaa};
    if (const auto found = clearing_passes.find(key); found != clearing_passes.end()) return found->second;
    const VkImageLayout layout = t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentDescription a{};
    a.format = t.depth ? depth_format : t.img.format;
    a.samples = t.samples;
    a.loadOp = a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    a.storeOp = a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.initialLayout = a.finalLayout = layout;
    const VkAttachmentReference ref{0, layout};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (t.depth) subpass.pDepthStencilAttachment = &ref;
    else subpass.colorAttachmentCount = 1, subpass.pColorAttachments = &ref;
    constexpr VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    constexpr VkAccessFlags access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    const VkSubpassDependency dependencies[2] = {
        {VK_SUBPASS_EXTERNAL, 0, stages | VK_PIPELINE_STAGE_TRANSFER_BIT, stages, access | VK_ACCESS_TRANSFER_WRITE_BIT, access, 0},
        {0, VK_SUBPASS_EXTERNAL, stages, stages | VK_PIPELINE_STAGE_TRANSFER_BIT, access, access | VK_ACCESS_TRANSFER_READ_BIT, 0}};
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &a;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &subpass;
    rpi.dependencyCount = 2;
    rpi.pDependencies = dependencies;
    VkRenderPass pass{};
    if (vkCreateRenderPass(device, &rpi, nullptr, &pass) != VK_SUCCESS) return VK_NULL_HANDLE;
    return clearing_passes[key] = pass;
}

bool xenos_renderer::clear_filled(VkCommandBuffer cb, const target &t, const std::vector<std::pair<edram_fill, std::vector<VkRect2D>>> &fills) {
    const VkImageLayout kept = t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAccessFlags kept_access = t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                              : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    const VkPipelineStageFlags kept_stage = t.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                    : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkImageAspectFlags aspect = t.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkClearValue value{};
    // The whole image: a clear of it (a GPU with compressed targets marks it so and writes no pixel), or the pass below
    // (fill_in_pass).
    bool whole = false;
    if (fills.size() == 1 && fills[0].second.size() == 1) {
        const VkRect2D &r = fills[0].second[0];
        whole = !r.offset.x && !r.offset.y && r.extent.width >= t.width && r.extent.height >= t.height;
        if (whole && !fill_in_pass) {
            if (!fill_value(t, fills[0].first, value)) return false;
            target_barrier(cb, t, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_WRITE_BIT, kept_stage,
                    VK_PIPELINE_STAGE_TRANSFER_BIT);
            const VkImageSubresourceRange all{aspect, 0, 1, 0, 1};
            if (t.depth) vkCmdClearDepthStencilImage(cb, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value.depthStencil, 1, &all);
            else vkCmdClearColorImage(cb, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value.color, 1, &all);
            target_barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept, VK_ACCESS_TRANSFER_WRITE_BIT, kept_access, VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
            ++fill_clears_whole;
            return true;
        }
    }
    VkExtent2D extent{t.width, t.height};
    const VkFramebuffer fb = own_framebuffer(t, extent);
    if (!fb) return false;
    i32 x0 = static_cast<i32>(t.width), y0 = static_cast<i32>(t.height), x1 = 0, y1 = 0;
    for (const auto &[f, rects] : fills)
        for (const VkRect2D &r : rects) {
            x0 = std::min(x0, r.offset.x), y0 = std::min(y0, r.offset.y);
            x1 = std::max(x1, r.offset.x + static_cast<i32>(r.extent.width)), y1 = std::max(y1, r.offset.y + static_cast<i32>(r.extent.height));
        }
    // (A whole fill's rectangle may reach past the target.)
    if (whole) x0 = y0 = 0, x1 = static_cast<i32>(t.width), y1 = static_cast<i32>(t.height);
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = t.depth ? pass_for(formats{}, t.msaa) : colour_pass(t.img.format, t.msaa);
    rbi.framebuffer = fb;
    rbi.renderArea = {{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
    // XBOX360_LOAD_CLEAR=0 (a test's): a whole one by a rectangle within the pass too.
    static const bool by_load = !(test_env("XBOX360_LOAD_CLEAR") && test_env("XBOX360_LOAD_CLEAR")[0] == '0');
    if (const VkRenderPass clearing = whole && by_load ? clearing_pass(t) : VK_NULL_HANDLE; clearing && extent.width == t.width && extent.height == t.height) {
        if (!fill_value(t, fills[0].first, value)) return false;
        rbi.renderPass = clearing;
        rbi.clearValueCount = 1;
        rbi.pClearValues = &value;
        vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdEndRenderPass(cb);
        ++fill_clears_whole;
        return true;
    }
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    bool all_held = true;
    for (const auto &[f, rects] : fills) {
        VkClearAttachment a{aspect, 0, {}};
        if (!fill_value(t, f, a.clearValue)) {
            all_held = false;
            continue;
        }
        std::vector<VkClearRect> at;
        for (const VkRect2D &r : rects) at.push_back({r, 0, 1});
        if (whole) at = {{{{0, 0}, {t.width, t.height}}, 0, 1}};
        vkCmdClearAttachments(cb, 1, &a, static_cast<u32>(at.size()), at.data());
    }
    vkCmdEndRenderPass(cb);
    ++(whole ? fill_clears_whole : fill_clears);
    return all_held;
}

VkFramebuffer xenos_renderer::own_framebuffer(const target &t, VkExtent2D &extent) {
    if (t.depth) {
        std::string error;
        return framebuffer_for(colors{}, t, extent, error);
    }
    // The colour target alone (no depth target of its size is at hand).
    std::array<VkImage, 5> key{};
    key[0] = t.img.handle;
    if (const auto found = framebuffers.find(key); found != framebuffers.end()) return found->second;
    const VkRenderPass pass = colour_pass(t.img.format, t.msaa);
    if (!pass) return VK_NULL_HANDLE;
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = pass;
    fi.attachmentCount = 1;
    fi.pAttachments = &t.img.view;
    fi.width = t.width;
    fi.height = t.height;
    fi.layers = 1;
    VkFramebuffer fb{};
    if (vkCreateFramebuffer(device, &fi, nullptr, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    return framebuffers[key] = fb;
}
