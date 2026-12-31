#pragma once

#include "helpers/int.h"

#ifdef JSM_VULKAN
#include <array>
#include <atomic>
#include <memory>
#include <vulkan/vulkan.h>
#include <string>
#include <vector>

#include "vk_memory_ahead.h"

struct SDL_Window;
struct VmaAllocator_T;
using VmaAllocator = VmaAllocator_T *;

struct vk_context {
    bool init(SDL_Window *window, bool enable_validation);
    void destroy();
    [[nodiscard]] bool ready() const { return device != VK_NULL_HANDLE; }

    VkInstance instance{};
    VkDebugUtilsMessengerEXT debug_messenger{};
    VkPhysicalDevice phys{};
    VkDevice device{};
    u32 queue_family{~0u};
    VkQueue queue{};
    VmaAllocator allocator{};
    std::unique_ptr<memory_ahead> ahead; // the allocator's next blocks, where its memory is the system's
    VkCommandPool cmd_pool{};
    VkDescriptorPool descriptor_pool{};
    VkSampler sampler_nearest{};
    VkSampler sampler_linear{};
    VkPhysicalDeviceProperties props{};
    // The GPU to use, by its name (the app's "GPU to use" setting); empty, or no device by that name, picks the
    // best: a discrete GPU before an integrated one. devices lists every usable GPU's name, as the pick found them.
    std::string preferred_device;
    std::vector<std::string> devices;
    bool frag_stores_atomics{};
    bool storage_write_any_format{}; // storage images written without their format named in the shader
    // Occlusion queries count exactly the samples that pass (VK_QUERY_CONTROL_PRECISE_BIT).
    bool occlusion_precise{};
    // Depth clamping instead of clipping (VkPipelineRasterizationStateCreateInfo::depthClampEnable).
    bool depth_clamp{};
    // VK_EXT_sample_locations, able to place a 2x pixel's samples at (0.25, 0.75) and (0.75, 0.25)
    // (Xenos's 2x pattern; the host's standard one is the other diagonal).
    bool sample_locations_2x{};
    bool clip_distance{}; // shaderClipDistance
    bool dual_source_blend{};
    // Anisotropic filtering (VkSamplerCreateInfo::anisotropyEnable), up to props.limits.maxSamplerAnisotropy.
    bool sampler_anisotropy{};
    bool texture_compression_bc{};
    // A fragment shader run for each sample (gl_SampleID), and one that writes its stencil
    // (VK_EXT_shader_stencil_export): the Xenos renderer's MSAA EDRAM copies.
    bool sample_rate_shading{};
    bool stencil_export{};
    bool frag_shader_interlock{};
    // VK_KHR_fragment_shader_barycentric: a fragment reads each of its primitive's vertices' values.
    bool fragment_barycentric{};
    bool dynamic_rendering{};
    // VK_KHR_dynamic_rendering_local_read: a fragment reads the colour attachment's pixel it draws;
    // framebuffer fetch on Metal.
    bool local_read{};
    // VK_EXT_pipeline_creation_cache_control: a pipeline may be asked for on the condition that the driver has it compiled.
    bool pipeline_cache_control = false;
    // VK_EXT_graphics_pipeline_library where the driver links fast (graphicsPipelineLibraryFastLinking): the parts of a pipeline built
    // apart and joined in microseconds (xenos_renderer's halves).
    bool fast_link{};
    // VK_EXT_metal_objects: images shared with another device through their Metal textures.
    bool metal_objects{};
    // VK_KHR_multiview, core in 1.1: a pass draws two views into an image's two layers at once.
    bool want_multiview{};
    bool multiview{};
    // An OpenXR runtime's own making of the instance and device, XR_KHR_vulkan_enable2: it adds
    // the extensions its compositor needs and names the physical device it shares.
    struct creator {
        void *user{};
        VkResult (*create_instance)(void *user, const VkInstanceCreateInfo &info, VkInstance &instance){};
        VkPhysicalDevice (*physical_device)(void *user, VkInstance instance){};
        VkResult (*create_device)(void *user, VkPhysicalDevice phys, const VkDeviceCreateInfo &info,
                                  VkDevice &device){};
    };
    const creator *made_by{};
    // VK_KHR_external_memory_fd, Windows: VK_KHR_external_memory_win32: images shared with another
    // device of the same GPU and driver, its device and driver UUIDs, through a handle for their
    // memory: a file descriptor, an NT handle.
    bool external_memory_fd{};
    // VK_EXT_external_memory_host: a host allocation (a guest's RAM) imported as device memory, its
    // pointer and size multiples of host_pointer_alignment.
    bool external_memory_host{};
    VkDeviceSize host_pointer_alignment{};
    std::array<u8, 32> device_uuid{};
    PFN_vkCmdBeginRenderingKHR CmdBeginRendering{};
    PFN_vkCmdEndRenderingKHR CmdEndRendering{};
    // VkSamplerCreateInfo::mipLodBias has an effect (VK_KHR_portability_subset's samplerMipLodBias).
    bool sampler_lod_bias{true};
    // VK_EXT_extended_dynamic_state and _2: the rasteriser and depth/stencil state set while drawing rather than baked into
    // each pipeline, but for the polygon mode and depth clamp, which are _3's (dynamic_polygon). Intel's driver for its older
    // GPUs has the first two alone.
    bool dynamic_raster{}, dynamic_polygon{};
    PFN_vkCmdSetCullModeEXT CmdSetCullMode{};
    PFN_vkCmdSetFrontFaceEXT CmdSetFrontFace{};
    PFN_vkCmdSetDepthTestEnableEXT CmdSetDepthTestEnable{};
    PFN_vkCmdSetDepthWriteEnableEXT CmdSetDepthWriteEnable{};
    PFN_vkCmdSetDepthCompareOpEXT CmdSetDepthCompareOp{};
    PFN_vkCmdSetStencilTestEnableEXT CmdSetStencilTestEnable{};
    PFN_vkCmdSetStencilOpEXT CmdSetStencilOp{};
    PFN_vkCmdSetDepthBiasEnableEXT CmdSetDepthBiasEnable{};
    PFN_vkCmdSetPolygonModeEXT CmdSetPolygonMode{};
    PFN_vkCmdSetDepthClampEnableEXT CmdSetDepthClampEnable{};
    // Extended dynamic state 3's colour blend enable, equation and write mask: the blend set
    // while drawing too (dynamic_polygon with it).
    bool dynamic_blend{};
    PFN_vkCmdSetColorBlendEnableEXT CmdSetColorBlendEnable{};
    PFN_vkCmdSetColorBlendEquationEXT CmdSetColorBlendEquation{};
    PFN_vkCmdSetColorWriteMaskEXT CmdSetColorWriteMask{};
    // With both, the topology within its class and primitive restart (extended dynamic state 1 and 2).
    bool dynamic_topology{};
    PFN_vkCmdSetPrimitiveTopologyEXT CmdSetPrimitiveTopology{};
    PFN_vkCmdSetPrimitiveRestartEnableEXT CmdSetPrimitiveRestartEnable{};
    // And how many samples a pixel has, where Xenos's 2x ones lie (sample_locations_2x) and whether alpha goes to the coverage.
    bool dynamic_samples{};
    PFN_vkCmdSetRasterizationSamplesEXT CmdSetRasterizationSamples{};
    PFN_vkCmdSetAlphaToCoverageEnableEXT CmdSetAlphaToCoverageEnable{};
    PFN_vkCmdSetSampleLocationsEnableEXT CmdSetSampleLocationsEnable{};
    PFN_vkCmdSetSampleLocationsEXT CmdSetSampleLocations{};

    // VK_GOOGLE_display_timing, Gamescope's layer offers it: how often the display takes a frame
    // from the window's swapchain, and when each present reached the screen.
    bool display_timing{};
    PFN_vkGetRefreshCycleDurationGOOGLE GetRefreshCycleDuration{};
    PFN_vkGetPastPresentationTimingGOOGLE GetPastPresentationTiming{};
    u64 display_cycle_ns() const;

    SDL_Window *window{};
    VkSurfaceKHR surface{};
    VkSwapchainKHR swapchain{};
    VkFormat swapchain_format{VK_FORMAT_UNDEFINED};
    VkColorSpaceKHR swapchain_colorspace{};
    VkExtent2D swapchain_extent{};
    i32 window_pixels_w{}, window_pixels_h{};
    VkPresentModeKHR present_mode{VK_PRESENT_MODE_FIFO_KHR};
    // IMMEDIATE may be unavailable.
    i32 vsync_mode{0};
    bool dyn_immediate{false};
    bool has_immediate{false};
    VkPresentModeKHR desired_present_mode() const;
    void set_present(i32 mode, bool dyn_imm);
    bool apply_present();
    bool present_changed{};
    bool swapchain_readable{};
    std::vector<VkImage> swapchain_images;
    std::vector<VkImageView> swapchain_views;
    u32 swapchain_generation{}; // counts the swapchains made: views of an older one are gone
    u32 swapchain_min_images{};
    bool software_render{false};
    bool recreate_swapchain();
    // Android destroys a window's surface while its activity is in the background; a new one comes with it back.
    bool recreate_surface();
    // Wayland never reports the swapchain out of date when the window's size or scale changes: it follows the
    // window's pixel size itself.
    bool follow_window_size();

    VkCommandBuffer begin_oneshot();
    void end_oneshot(VkCommandBuffer cb);

    // The device lost: a submission or a wait answered VK_ERROR_DEVICE_LOST (the driver or the system reset the GPU: Windows
    // where it is not through with one submission in 2 s, Linux's amdgpu after 10). Nothing submitted after it runs, and a
    // fence given to a submission that failed never signals.
    std::atomic<bool> device_lost{false};
    // A driver call's result looked at, the loss noted with the call that said so. True where the device is lost.
    bool lost(VkResult result, const char *call);
    // For the user: that the GPU was lost, and the call that said so (lost_by: the call alone).
    [[nodiscard]] std::string lost_message() const;
    [[nodiscard]] const char *lost_by() const {
        const char *call = lost_call.load(std::memory_order_acquire);
        return call ? call : "a driver call";
    }

private:
    std::atomic<const char *> lost_call{nullptr};
    bool pick_physical_device();
    bool create_logical_device();
    void destroy_swapchain();
    std::vector<const char *> instance_extensions(bool validation) const;
};

#if defined(__APPLE__)
// Points the Vulkan loader at one MoltenVK, VK_DRIVER_FILES, before the loader's first enumeration.
void vk_select_moltenvk();
#endif
#endif
