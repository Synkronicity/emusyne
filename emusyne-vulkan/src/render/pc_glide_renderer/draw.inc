void pc_glide_renderer::render(const PC::glide_frame &frame) {
    if (!initialized) return;
    rendering_sequence = frame.sequence;
    struct draw {
        u32 first{};
        u32 count{3};
        u32 triangle_index{};
        gpu_texture *texture{};
        VkDescriptorSet descriptor{};
        bool textured{};
        const PC::glide_render_state *state{};
    };
    std::vector<vertex> vertices;
    std::vector<draw> draws;
    vertices.reserve(frame.triangles.size() * 3);
    draws.reserve(frame.triangles.size());
    const f32 frame_width = static_cast<f32>(frame.width ? frame.width : width);
    const f32 frame_height = static_cast<f32>(frame.height ? frame.height : height);
    size_t build_clear = 0;
    bool clear_boundary = false;
    for (u32 triangle_index = 0; triangle_index < frame.triangles.size();
         triangle_index++) {
        while (build_clear < frame.clears.size() &&
               frame.clears[build_clear].triangle_index <= triangle_index) {
            clear_boundary = true;
            build_clear++;
        }
        const PC::glide_triangle &triangle = frame.triangles[triangle_index];
        const auto reject = [&](const char *reason) {
            static u32 rejects = 0;
            if (rejects++ < 200)
                fprintf(stderr, "[glide-reject] seq=%llu tri=%u reason=%s tex=%llx\n",
                        static_cast<unsigned long long>(frame.sequence), triangle_index,
                        reason,
                        triangle.state.texture
                            ? static_cast<unsigned long long>(
                                  triangle.state.texture->content_hash)
                            : 0ull);
        };
        // Guest vertex structs carry dirty memory, often NaN, in unused fields; real Glide
        // ignores them. Under W-buffering, depth modes 2/4, ooz is meaningless, and an
        // untextured draw's texture coordinates are equally dirty.
        const bool textured_draw = triangle.state.texture != nullptr;
        const bool w_depth = triangle.state.depth_mode == 2 ||
                             triangle.state.depth_mode == 4;
        const bool z_depth = triangle.state.depth_mode != 0 && !w_depth;
        bool valid = true;
        for (const PC::glide_vertex &source : triangle.vertex) {
            valid &= std::isfinite(source.x) && std::isfinite(source.y);
            if (textured_draw)
                valid &= std::isfinite(source.tmu[0].sow) &&
                         std::isfinite(source.tmu[0].tow) &&
                         std::isfinite(source.tmu[0].oow);
            if (w_depth) valid &= std::isfinite(source.oow);
            if (z_depth) valid &= std::isfinite(source.ooz);
        }
        if (!valid) { reject("nonfinite-vertex"); continue; }
        gpu_texture *texture = get_texture(triangle.state.texture);
        if (!texture) { reject("no-gpu-texture"); continue; }
        const auto &sampling =
            triangle.state.texture ? *triangle.state.texture : *white_texture;
        const VkDescriptorSet descriptor =
            get_descriptor(*texture, sampling, triangle.state);
        if (!descriptor) { reject("no-descriptor"); continue; }
        if (!draws.empty() && draws.back().texture == texture &&
            draws.back().descriptor == descriptor &&
            !clear_boundary &&
            same_render_state(*draws.back().state, triangle.state))
            draws.back().count += 3;
        else
            draws.push_back({static_cast<u32>(vertices.size()), 3, triangle_index,
                             texture, descriptor,
                             triangle.state.texture != nullptr, &triangle.state});
        for (const PC::glide_vertex &source : triangle.vertex) {
            // NaN survives std::clamp and renders as undefined, typically black.
            const auto finite = [](f32 value) {
                return std::isfinite(value) ? value : 0.0f;
            };
            const f32 depth = std::clamp(
                finite(source.ooz) / 65535.0f +
                    static_cast<f32>(triangle.state.depth_bias) / 65535.0f,
                0.0f, 1.0f);
            vertices.push_back({
                source.x / frame_width * 2.0f - 1.0f,
                source.y / frame_height * 2.0f - 1.0f,
                depth,
                1.0f,
                std::clamp(finite(source.r) / 255.0f, 0.0f, 1.0f),
                std::clamp(finite(source.g) / 255.0f, 0.0f, 1.0f),
                std::clamp(finite(source.b) / 255.0f, 0.0f, 1.0f),
                std::clamp(finite(source.a) / 255.0f, 0.0f, 1.0f),
                finite(source.tmu[0].sow),
                finite(source.tmu[0].tow),
                finite(source.tmu[0].oow),
                fog_table_factor(triangle.state, source),
                finite(source.oow),
            });
        }
        clear_boundary = false;
    }
    const u32 bytes = static_cast<u32>(vertices.size() * sizeof(vertex));
    ensure_vertex_buffer(bytes ? bytes : sizeof(vertex));
    if (!vertex_buffer) return;
    if (bytes) std::memcpy(vertex_map, vertices.data(), bytes);

    VkCommandBuffer command = begin_command();
    const bool initialize_color = color_layout == VK_IMAGE_LAYOUT_UNDEFINED;
    const bool initialize_depth = depth_layout == VK_IMAGE_LAYOUT_UNDEFINED;
    image_barrier(command, color_image, VK_IMAGE_ASPECT_COLOR_BIT, color_layout,
                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                  initialize_color ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                   : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  initialize_color ? 0 : VK_ACCESS_SHADER_READ_BIT,
                  VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    image_barrier(command, depth_image, VK_IMAGE_ASPECT_DEPTH_BIT, depth_layout,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                  initialize_depth
                      ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                      : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                  initialize_depth
                      ? 0
                      : VK_ACCESS_SHADER_READ_BIT,
                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                      VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

    const u32 color = frame.clear_color;
    VkRenderingAttachmentInfoKHR color_attachment{
        VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
    color_attachment.imageView = color_view;
    color_attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_attachment.loadOp =
        frame.clear || initialize_color ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                        : VK_ATTACHMENT_LOAD_OP_LOAD;
    color_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_attachment.clearValue.color = {{
        component(color, 16), component(color, 8), component(color, 0), component(color, 24)}};
    VkRenderingAttachmentInfoKHR depth_attachment{
        VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
    depth_attachment.imageView = depth_view;
    depth_attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    depth_attachment.loadOp =
        frame.clear || initialize_depth ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                        : VK_ATTACHMENT_LOAD_OP_LOAD;
    depth_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth_attachment.clearValue.depthStencil = {
        static_cast<f32>(frame.clear_depth) / 65535.0f, 0};
    VkRenderingInfoKHR rendering{VK_STRUCTURE_TYPE_RENDERING_INFO_KHR};
    rendering.renderArea.extent = {width, height};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &color_attachment;
    rendering.pDepthAttachment = &depth_attachment;
    ctx->CmdBeginRendering(command, &rendering);
    VkViewport viewport{0, 0, static_cast<f32>(width), static_cast<f32>(height), 0, 1};
    VkRect2D scissor{{0, 0}, {width, height}};
    vkCmdSetViewport(command, 0, 1, &viewport);
    vkCmdSetScissor(command, 0, 1, &scissor);
    const u32 guest_width = frame.width ? frame.width : width;
    const u32 guest_height = frame.height ? frame.height : height;
    const auto emit_clear = [&](const PC::glide_clear &clear) {
        VkClearAttachment attachments[2]{};
        u32 attachment_count = 0;
        if (clear.color_write) {
            auto &attachment = attachments[attachment_count++];
            attachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            attachment.colorAttachment = 0;
            attachment.clearValue.color = {{
                component(clear.color, 16), component(clear.color, 8),
                component(clear.color, 0), component(clear.color, 24)}};
        }
        if (clear.depth_write) {
            auto &attachment = attachments[attachment_count++];
            attachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            attachment.clearValue.depthStencil = {
                clear.depth_mode == 2 || clear.depth_mode == 4
                    ? 1.0f - static_cast<f32>(clear.depth) / 65535.0f
                    : static_cast<f32>(clear.depth) / 65535.0f,
                0};
        }
        const u32 x0 = std::min(clear.clip_x0, guest_width);
        const u32 y0 = std::min(clear.clip_y0, guest_height);
        const u32 x1 = std::clamp(clear.clip_x1, x0, guest_width);
        const u32 y1 = std::clamp(clear.clip_y1, y0, guest_height);
        if (!attachment_count || x0 == x1 || y0 == y1) return;
        VkClearRect rect{};
        rect.rect.offset = {
            static_cast<i32>(x0 * width / guest_width),
            static_cast<i32>(y0 * height / guest_height)};
        rect.rect.extent = {
            std::max(1u, (x1 - x0) * width / guest_width),
            std::max(1u, (y1 - y0) * height / guest_height)};
        rect.layerCount = 1;
        vkCmdClearAttachments(command, attachment_count, attachments, 1, &rect);
    };
    size_t render_clear = 0;
    if (!vertices.empty()) {
        const VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(command, 0, 1, &vertex_buffer, &offset);
        for (const draw &item : draws) {
            while (render_clear < frame.clears.size() &&
                   frame.clears[render_clear].triangle_index <= item.triangle_index)
                emit_clear(frame.clears[render_clear++]);
            const PC::glide_render_state &source = *item.state;
            vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              get_pipeline(source));
            const u32 x0 = std::min(source.clip_x0, frame.width);
            const u32 y0 = std::min(source.clip_y0, frame.height);
            const u32 x1 = std::clamp(source.clip_x1, x0, frame.width);
            const u32 y1 = std::clamp(source.clip_y1, y0, frame.height);
            if (x1 == x0 || y1 == y0) continue;
            VkRect2D draw_scissor{
                {static_cast<i32>(x0 * width / frame.width),
                 static_cast<i32>(y0 * height / frame.height)},
                {std::max(1u, (x1 - x0) * width / frame.width),
                 std::max(1u, (y1 - y0) * height / frame.height)}};
            vkCmdSetScissor(command, 0, 1, &draw_scissor);
            fragment_state push{};
            push.textured = item.textured;
            // Glide's texture-coordinate domain is fixed by aspect ratio, not by the
            // resident LOD's dimensions. The long axis is always 0..256: a 2x2 square
            // therefore has texel centers at 64 and 192, not at 0.5 and 1.5.
            const u32 aspect = source.texture
                ? std::min(source.texture->aspect_ratio, 6u) : 3u;
            const f32 coordinate_width =
                aspect > 3 ? 256.0f / static_cast<f32>(1u << (aspect - 3))
                           : 256.0f;
            const f32 coordinate_height =
                aspect < 3 ? 256.0f / static_cast<f32>(1u << (3 - aspect))
                           : 256.0f;
            push.inverse_width = 1.0f / coordinate_width;
            push.inverse_height = 1.0f / coordinate_height;
            const auto pack_texture_combine = [](u32 function, u32 factor,
                                                 bool invert) {
                return (function & 0x1Fu) | ((factor & 0xFu) << 5) |
                       (static_cast<u32>(invert) << 9);
            };
            push.texture_rgb_combine = pack_texture_combine(
                source.texture_combine.rgb_function,
                source.texture_combine.rgb_factor,
                source.texture_combine.rgb_invert);
            push.texture_alpha_combine = pack_texture_combine(
                source.texture_combine.alpha_function,
                source.texture_combine.alpha_factor,
                source.texture_combine.alpha_invert);
            push.color_function = source.color_combine[0];
            push.color_factor = source.color_combine[1];
            push.color_local = source.color_combine[2];
            push.color_other = source.color_combine[3];
            push.color_invert = source.color_combine[4];
            push.alpha_function = source.alpha_combine[0];
            push.alpha_factor = source.alpha_combine[1];
            push.alpha_local = source.alpha_combine[2];
            push.alpha_other = source.alpha_combine[3];
            push.alpha_invert = source.alpha_combine[4];
            push.alpha_test_function = source.alpha_function;
            push.alpha_reference = static_cast<f32>(source.alpha_reference) / 255.0f;
            push.constant_r = component(source.constant_color, 16);
            push.constant_g = component(source.constant_color, 8);
            push.constant_b = component(source.constant_color, 0);
            push.constant_a = component(source.constant_color, 24);
            push.fog_mode = source.fog_mode;
            push.fog_r = component(source.fog_color, 16);
            push.fog_g = component(source.fog_color, 8);
            push.fog_b = component(source.fog_color, 0);
            push.chromakey_mode = source.chromakey_mode;
            push.chromakey_value = source.chromakey_value;
            push.depth_mode = source.depth_mode;
            push.depth_bias =
                static_cast<f32>(source.depth_bias) / static_cast<f32>(1u << 22);
            vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    pipeline_layout, 0, 1, &item.descriptor, 0, nullptr);
            vkCmdPushConstants(command, pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof push, &push);
            vkCmdDraw(command, item.count, 1, item.first, 0);
        }
    }
    while (render_clear < frame.clears.size())
        emit_clear(frame.clears[render_clear++]);
    ctx->CmdEndRendering(command);
    image_barrier(command, color_image, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    image_barrier(command, depth_image, VK_IMAGE_ASPECT_DEPTH_BIT,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                  VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                  VK_ACCESS_SHADER_READ_BIT);
    depth_layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    record_display_gamma(command, frame.gamma);
    submit_and_wait(command);

    constexpr u64 texture_reuse_window = 60;
    for (auto item = textures.begin(); item != textures.end();) {
        if (rendering_sequence > item->second.last_used_sequence + texture_reuse_window) {
            destroy_texture(item->second);
            item = textures.erase(item);
        } else {
            ++item;
        }
    }
}

