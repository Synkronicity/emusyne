#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "render/pc_glide_renderer_vk.h"
#include "render/vk_context.h"

namespace {
void check(bool ok, const char *message) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); std::abort(); }
}

u32 reference(u32 pixel, float gamma) {
    gamma = std::clamp(gamma, 0.01f, 100.0f);
    u32 result = pixel & 0xff000000;
    for (u32 shift : {0u, 8u, 16u}) {
        double channel = ((pixel >> shift) & 255) / 255.0;
        result |= static_cast<u32>(std::lround(255 * std::pow(channel, 1.0 / gamma))) << shift;
    }
    return result;
}

VKAPI_ATTR VkBool32 VKAPI_CALL validation(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
    const VkDebugUtilsMessengerCallbackDataEXT *, void *user) {
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
        ++*static_cast<unsigned *>(user);
    return VK_FALSE;
}
}

int main() {
    vk_context context;
    check(context.init(nullptr, true), "Vulkan context");
    unsigned errors = 0;
    VkDebugUtilsMessengerEXT messenger{};
    auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(context.instance, "vkCreateDebugUtilsMessengerEXT"));
    auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(context.instance, "vkDestroyDebugUtilsMessengerEXT"));
    if (context.debug_messenger && create && destroy) {
        VkDebugUtilsMessengerCreateInfoEXT info{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        info.pfnUserCallback = validation;
        info.pUserData = &errors;
        check(create(context.instance, &info, nullptr, &messenger) == VK_SUCCESS,
              "validation listener");
    }
    pc_glide_renderer renderer;
    constexpr u32 width = 256, height = 8;
    check(renderer.setup(&context, width, height), "renderer setup");
    const VkImageView identity_view = renderer.output_view();
    std::vector<u32> source(width * height), raw(source.size()), display(source.size());
    u64 comparisons = 0;
    // Every 8-bit input in each channel, row-dependent order and nonopaque alpha.
    // Exercise ramp changes, repeated gamma, identity transitions and clamp endpoints.
    for (float gamma : {1.0f, 2.2f, 2.2f, 0.5f, 1.0f, 1.7f, 0.001f, 200.0f, 1.0f}) {
        for (u32 y = 0; y < height; y++) for (u32 x = 0; x < width; x++)
            source[y * width + x] = ((x + 17 * y) & 255) |
                (((255 - x + y) & 255) << 8) |
                (((x * 3 + y * 19) & 255) << 16) | (((x + y * 11) & 255) << 24);
        const u64 before = renderer.submissions;
        check(renderer.write_color_rgba(source.data(), gamma), "LFB upload");
        check(renderer.submissions == before + 1, "one submission including display gamma");
        check((renderer.output_view() == identity_view) == (gamma == 1.0f), "identity output bypass");
        check(renderer.read_color_rgba(raw.data()), "raw readback");
        check(renderer.read_rgba(display.data()), "display readback");
        for (size_t i = 0; i < source.size(); i++) {
            check(raw[i] == source[i], "gamma must not modify guest framebuffer");
            check(display[i] == reference(source[i], gamma), "exact display ramp/orientation/alpha");
            ++comparisons;
        }
    }

    // Render overlapping translucent triangles with gamma applied only after blending.
    PC::glide_frame frame;
    frame.width = width; frame.height = height;
    frame.clear = true; frame.clear_color = 0xff204060;
    for (u32 n = 0; n < 2; n++) {
        auto &triangle = frame.triangles.emplace_back();
        triangle.state.color_combine[0] = triangle.state.alpha_combine[0] = 1; // local
        triangle.state.color_combine[2] = triangle.state.alpha_combine[2] = 0; // iterated
        triangle.state.alpha_blend[0] = 1; // SRC_ALPHA
        triangle.state.alpha_blend[1] = 5; // ONE_MINUS_SRC_ALPHA
        triangle.state.color_alpha = true;
        triangle.state.clip_x1 = width; triangle.state.clip_y1 = height;
        triangle.vertex[0].x = 0; triangle.vertex[0].y = 0;
        triangle.vertex[1].x = width; triangle.vertex[1].y = 0;
        triangle.vertex[2].x = 0; triangle.vertex[2].y = height;
        for (auto &v : triangle.vertex) {
            v.r = n ? 40 : 220; v.g = n ? 180 : 30; v.b = n ? 80 : 110;
            v.a = 128;
        }
    }
    frame.gamma = 1.0f;
    renderer.render(frame); // warm texture and state pipeline caches
    check(renderer.read_color_rgba(source.data()), "blended reference");
    check(source[0] != source.back(), "triangles must actually shade the framebuffer");
    for (float gamma : {2.2f, 1.0f, 0.7f}) {
        frame.gamma = gamma;
        ++frame.sequence;
        const u64 before = renderer.submissions;
        renderer.render(frame);
        check(renderer.submissions == before + 1, "display shader adds no submit/wait");
        check(renderer.read_color_rgba(raw.data()), "blended raw readback");
        check(renderer.read_rgba(display.data()), "blended display readback");
        for (size_t i = 0; i < source.size(); i++) {
            check(raw[i] == source[i], "guest blending must be independent of display gamma");
            check(display[i] == reference(raw[i], gamma), "gamma must follow blending");
            ++comparisons;
        }
    }
    renderer.teardown();
    check(errors == 0, "Vulkan validation errors");
    if (messenger) destroy(context.instance, messenger, nullptr);
    context.destroy();
    std::printf("PASS: %llu exact display pixels, raw LFB preservation, blended draws, identity bypass, one submit; validation %s\n",
                static_cast<unsigned long long>(comparisons), messenger ? "enabled" : "unavailable");
}
