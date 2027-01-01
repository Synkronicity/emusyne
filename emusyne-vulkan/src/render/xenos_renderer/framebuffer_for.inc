VkFramebuffer xenos_renderer::framebuffer_for(const colors &color, const target &depth, VkExtent2D &extent, std::string &error) {
    extent = {depth.width, depth.height};
    std::array<VkImage, 5> key{};
    std::array<VkImageView, 5> views{};
    u32 count = 0, msaa = depth.msaa;
    for (u32 i = 0; i < 4; ++i) {
        if (!color[i]) continue;
        extent = {std::min(extent.width, color[i]->width), std::min(extent.height, color[i]->height)};
        key[i] = color[i]->img.handle;
        views[count++] = color[i]->img.view;
        msaa = color[i]->msaa;
    }
    key[4] = depth.img.handle;
    views[count++] = depth.img.view;
    if (const auto found = framebuffers.find(key); found != framebuffers.end()) return found->second;
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = pass_for(formats_of(color), msaa);
    if (!fi.renderPass) {
        error = "xenos renderer: a render pass could not be made";
        return VK_NULL_HANDLE;
    }
    fi.attachmentCount = count;
    fi.pAttachments = views.data();
    fi.width = extent.width;
    fi.height = extent.height;
    fi.layers = 1;
    VkFramebuffer f{};
    if (vkCreateFramebuffer(device, &fi, nullptr, &f) != VK_SUCCESS) {
        error = "xenos renderer: a render target's framebuffer could not be made";
        return VK_NULL_HANDLE;
    }
    return framebuffers[key] = f;
}
