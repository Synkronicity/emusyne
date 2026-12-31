// The SDK exposes portability-subset feature declarations behind this guard.
#ifndef VK_ENABLE_BETA_EXTENSIONS
#define VK_ENABLE_BETA_EXTENSIONS
#endif
#include <cmath>
#include <type_traits>
#include "render/vk_context.h"
#if defined(VK_NO_PROTOTYPES) && defined(__ANDROID__)
#include "render/vk_bridge_present.h"
#define EMUSYNE_VK_BRIDGE 1
#endif
#include "helpers/console_diagnostics.h"
#include "helpers/test_env.h"
#include "helpers/waiting_in.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#if defined(__APPLE__)
#include <unistd.h>
#endif
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include "vk_external_memory.h"
#include "vma/vk_mem_alloc.h"

namespace {
const char *VALIDATION_LAYER = "VK_LAYER_KHRONOS_validation";
const vk_context *announcing{};

VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev,
                                        VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT *data, void *) {
    if (sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
        printf("[vk] %s\n", data->pMessage);
    return VK_FALSE;
}

bool layer_available(const char *name) {
    u32 n = 0; vkEnumerateInstanceLayerProperties(&n, nullptr);
    std::vector<VkLayerProperties> ls(n); vkEnumerateInstanceLayerProperties(&n, ls.data());
    for (auto &l : ls) if (!strcmp(l.layerName, name)) return true;
    return false;
}

bool instance_ext_available(const char *name) {
    u32 n = 0; vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> es(n); vkEnumerateInstanceExtensionProperties(nullptr, &n, es.data());
    for (auto &e : es) if (!strcmp(e.extensionName, name)) return true;
    return false;
}

bool device_ext_available(VkPhysicalDevice p, const char *name) {
    u32 n = 0; vkEnumerateDeviceExtensionProperties(p, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> es(n); vkEnumerateDeviceExtensionProperties(p, nullptr, &n, es.data());
    for (auto &e : es) if (!strcmp(e.extensionName, name)) return true;
    return false;
}
} // namespace

std::vector<const char *> vk_context::instance_extensions(bool validation) const {
    std::vector<const char *> exts;
#if defined(EMUSYNE_VK_BRIDGE)
    if (window && !vk_bridge::needed()) {
#else
    if (window) {
#endif
        u32 n = 0;
        const char *const *sdl = SDL_Vulkan_GetInstanceExtensions(&n);
        for (u32 i = 0; i < n; i++) exts.push_back(sdl[i]);
    }
    if (instance_ext_available(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME))
        exts.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    exts.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
    if (validation) exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
#if defined(__APPLE__)
    if (instance_ext_available(VK_EXT_LAYER_SETTINGS_EXTENSION_NAME)) exts.push_back(VK_EXT_LAYER_SETTINGS_EXTENSION_NAME);
#endif
    return exts;
}

#if defined(__APPLE__)
// The Vulkan loader searches several system and package-manager paths on macOS, and a machine with an
// older /usr/local MoltenVK beside Homebrew's would load both into one process: two copies of the same
// Objective-C classes, which Apple's runtime warns can cast wrongly and crash. The app's own MoltenVK
// comes first, then the build's: ours reads colour input attachments through framebuffer fetch, which the
// NVxx renderer's shader blending needs (NVxx_renderer::local_read_ordered) and Homebrew's MoltenVK does
// not do yet. An app bundle carries its own (tools/package-macos-app.zsh) in Contents/Resources/vulkan/
// icd.d. The loader looks there first too, but it also loads every other MoltenVK it finds, so the
// bundle's is chosen here like the others.
void vk_select_moltenvk() {
    if (std::getenv("VK_DRIVER_FILES") || std::getenv("VK_ICD_FILENAMES")) return;
    const auto select = [](const char *candidate) {
        if (access(candidate, R_OK) != 0) return false;
        setenv("VK_DRIVER_FILES", candidate, 0);
        std::fprintf(stderr, "[vulkan] selected MoltenVK ICD: %s\n", candidate);
        return true;
    };
    // SDL's base path is an app bundle's Resources directory, or the executable's own outside one.
    if (const char *base = SDL_GetBasePath())
        if (select((std::string(base) + "vulkan/icd.d/MoltenVK_icd.json").c_str())) return;
    static constexpr const char *candidates[]{
#ifdef EMUSYNE_MOLTENVK_ICD
        EMUSYNE_MOLTENVK_ICD,
#endif
#if defined(__aarch64__)
        "/opt/homebrew/opt/molten-vk/etc/vulkan/icd.d/MoltenVK_icd.json",
        "/opt/homebrew/etc/vulkan/icd.d/MoltenVK_icd.json",
        "/usr/local/share/vulkan/icd.d/MoltenVK_icd.json",
#else
        "/usr/local/share/vulkan/icd.d/MoltenVK_icd.json",
        "/opt/homebrew/opt/molten-vk/etc/vulkan/icd.d/MoltenVK_icd.json",
        "/opt/homebrew/etc/vulkan/icd.d/MoltenVK_icd.json",
#endif
    };
    for (const char *candidate : candidates)
        if (select(candidate)) return;
}
#endif

// The window's surface: SDL's, or on a driver without surfaces (vk_bridge) the bridge's over Android's window.
static bool make_window_surface(SDL_Window *window, VkInstance instance, VkSurfaceKHR &surface) {
#if defined(EMUSYNE_VK_BRIDGE)
    if (vk_bridge::needed()) {
        VkAndroidSurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
        info.window = static_cast<ANativeWindow *>(SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr));
        if (info.window && vkCreateAndroidSurfaceKHR(instance, &info, nullptr, &surface) == VK_SUCCESS) return true;
        printf("vk: the bridge's surface failed\n");
        return false;
    }
#endif
    if (SDL_Vulkan_CreateSurface(window, instance, nullptr, &surface)) return true;
    printf("vk: SDL_Vulkan_CreateSurface failed: %s\n", SDL_GetError());
    return false;
}

bool vk_context::init(SDL_Window *in_window, bool enable_validation) {
#if defined(__APPLE__)
    vk_select_moltenvk();
#endif
    window = in_window;
#if defined(VK_NO_PROTOTYPES)
    if (!vkCreateInstance) {
        if (!vk_dispatch_set_loader(vk_dispatch_chosen_loader())) {
            printf("vk: no Vulkan driver (%s)\n", vk_dispatch_driver_name());
            return false;
        }
        printf("vk: driver %s\n", vk_dispatch_driver_name());
    }
#endif
    const bool validation = enable_validation && layer_available(VALIDATION_LAYER);
    if (enable_validation && !validation) printf("vk: %s is not installed; running without validation\n", VALIDATION_LAYER);

    VkApplicationInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "emusyne"; ai.apiVersion = VK_API_VERSION_1_2;
    auto exts = instance_extensions(validation);
    VkInstanceCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = static_cast<u32>(exts.size());
    ici.ppEnabledExtensionNames = exts.data();
    if (instance_ext_available(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME))
        ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    if (validation) { ici.enabledLayerCount = 1; ici.ppEnabledLayerNames = &VALIDATION_LAYER; }
#if defined(__APPLE__)
    // A Metal compile takes a few seconds at the most, but one whose compiler service died may never answer,
    // and MoltenVK waits for it without end: then whoever wants its pipeline, or to close, waits too.
    const u64 compile_limit_ns = 30ull * 1000 * 1000 * 1000;
    // Resources bound directly, not through Metal argument buffers (MoltenVK's default): a compute shader's read of
    // a multisampled texture through one returned zeros (no error), so every one-sample resolve of a multisampled
    // target (xenos_colour_sample.comp, xenos_depth_sample.comp) came out blank: Rise of the Tomb Raider's
    // exposure measured a black scene every other frame and washed its climb out. Fragment shaders read them
    // either way. Draws also took ~8% less GPU time without them (Far Cry 3's cage, replayed).
    const u32 argument_buffers = 0;
    const VkLayerSettingEXT moltenvk[2] = {
        {"MoltenVK", "MVK_CONFIG_METAL_COMPILE_TIMEOUT", VK_LAYER_SETTING_TYPE_UINT64_EXT, 1, &compile_limit_ns},
        {"MoltenVK", "MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS", VK_LAYER_SETTING_TYPE_UINT32_EXT, 1, &argument_buffers}};
    VkLayerSettingsCreateInfoEXT settings{VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT};
    settings.settingCount = 2;
    settings.pSettings = moltenvk;
    if (instance_ext_available(VK_EXT_LAYER_SETTINGS_EXTENSION_NAME)) ici.pNext = &settings;
#endif
    const VkResult instance_made = made_by ? made_by->create_instance(made_by->user, ici, instance)
                                           : vkCreateInstance(&ici, nullptr, &instance);
    if (instance_made != VK_SUCCESS) { printf("vk: instance create failed\n"); return false; }
#if defined(VK_NO_PROTOTYPES)
    vk_dispatch_load_instance(instance);
#endif
#if defined(EMUSYNE_VK_BRIDGE)
    vk_bridge::install();
#endif

    if (validation) {
        auto fn = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
        if (fn) {
            VkDebugUtilsMessengerCreateInfoEXT di = {};
            di.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
            di.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            di.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            di.pfnUserCallback = debug_cb;
            fn(instance, &di, nullptr, &debug_messenger);
        }
    }

    if (window && !make_window_surface(window, instance, surface)) return false;

    if (!pick_physical_device()) return false;
    if (!create_logical_device()) return false;

    VmaAllocatorCreateInfo aci = {};
    aci.instance = instance; aci.physicalDevice = phys; aci.device = device;
    aci.vulkanApiVersion = VK_API_VERSION_1_2;
    // A GPU that shares the system's memory: the kernel finds and clears a block's pages as it is asked for, on the thread that asks.
    // Smaller blocks than VMA's 256 MB, and the next one made before it is wanted (memory_ahead).
    VmaVulkanFunctions functions{};
    VkDeviceSize block_size = 0;
#if defined(__linux__) && !defined(__ANDROID__)
    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) block_size = VkDeviceSize{64} << 20;
#endif
    // (EMUSYNE_GPU_BLOCK_MB=n, a test: 0 VMA's own.)
    if (const char *mb = test_env("EMUSYNE_GPU_BLOCK_MB")) block_size = VkDeviceSize{std::strtoull(mb, nullptr, 10)} << 20;
    if (block_size) {
        aci.preferredLargeHeapBlockSize = block_size;
        functions.vkAllocateMemory = memory_ahead::allocate_memory;
        aci.pVulkanFunctions = &functions;
    }
    if (vmaCreateAllocator(&aci, &allocator) != VK_SUCCESS) { printf("vk: VMA create failed\n"); return false; }
    if (block_size) ahead = std::make_unique<memory_ahead>(device, block_size);

    VkCommandPoolCreateInfo pci = {};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = queue_family;
    if (vkCreateCommandPool(device, &pci, nullptr, &cmd_pool) != VK_SUCCESS) { printf("vk: cmd pool failed\n"); return false; }

    VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1024},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 256},
    };
    VkDescriptorPoolCreateInfo dpi = {};
    dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpi.maxSets = 2048;
    dpi.poolSizeCount = static_cast<u32>(sizeof(sizes) / sizeof(sizes[0]));
    dpi.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(device, &dpi, nullptr, &descriptor_pool) != VK_SUCCESS) { printf("vk: descriptor pool failed\n"); return false; }

    {
        VkSamplerCreateInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.minLod = 0.0f; si.maxLod = VK_LOD_CLAMP_NONE;
        si.minFilter = si.magFilter = VK_FILTER_NEAREST; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        vkCreateSampler(device, &si, nullptr, &sampler_nearest);
        si.minFilter = si.magFilter = VK_FILTER_LINEAR; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        vkCreateSampler(device, &si, nullptr, &sampler_linear);
    }

    if (window && !recreate_swapchain()) { printf("vk: initial swapchain failed\n"); return false; }

    if (console_diagnostics && announcing == this)
        printf("vk: %s (frag_stores_atomics=%d dynamic_rendering=%d)\n", props.deviceName, frag_stores_atomics, dynamic_rendering);
    return true;
}

bool vk_context::pick_physical_device() {
    u32 n = 0; vkEnumeratePhysicalDevices(instance, &n, nullptr);
    if (!n) { printf("vk: no physical devices\n"); return false; }
    std::vector<VkPhysicalDevice> devs(n); vkEnumeratePhysicalDevices(instance, &n, devs.data());
    // An OpenXR runtime's device: the one its compositor draws with.
    if (made_by) {
        const VkPhysicalDevice chosen = made_by->physical_device(made_by->user, instance);
        if (!chosen) { printf("vk: the XR runtime named no device\n"); return false; }
        devs.assign(1, chosen);
    }

    auto find_qf = [&](VkPhysicalDevice d) -> i32 {
        u32 qn = 0; vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn); vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, qs.data());
        for (u32 i = 0; i < qn; i++) {
            const bool gc = (qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT);
            if (!gc) continue;
            if (surface) {
                VkBool32 present = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(d, i, surface, &present);
                if (!present) continue;
            }
            return static_cast<i32>(i);
        }
        return -1;
    };
    auto type_score = [](VkPhysicalDeviceType t) -> i32 {
        switch (t) {
            case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 5;
            case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 4;
            case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 3;
            case VK_PHYSICAL_DEVICE_TYPE_OTHER: return 2;
            case VK_PHYSICAL_DEVICE_TYPE_CPU: return 1;
            default: return 0;
        }
    };
    VkPhysicalDevice best = VK_NULL_HANDLE; i32 best_qf = -1, best_score = -1;
    VkPhysicalDeviceProperties best_props{};
    devices.clear();
    for (auto d : devs) {
        i32 qf = find_qf(d);
        if (qf < 0) continue;
        VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(d, &p);
        devices.emplace_back(p.deviceName);
        // The named device outranks every other.
        i32 s = !preferred_device.empty() && preferred_device == p.deviceName ? 100 : type_score(p.deviceType);
        if (s > best_score) { best_score = s; best = d; best_qf = qf; best_props = p; }
    }
    if (best == VK_NULL_HANDLE) { printf("vk: no suitable queue family\n"); return false; }
    phys = best; queue_family = static_cast<u32>(best_qf); props = best_props;
    VkPhysicalDeviceFeatures f{}; vkGetPhysicalDeviceFeatures(best, &f);
    frag_stores_atomics = f.fragmentStoresAndAtomics;
    storage_write_any_format = f.shaderStorageImageWriteWithoutFormat;
    occlusion_precise = f.occlusionQueryPrecise;
    depth_clamp = f.depthClamp;
    dual_source_blend = f.dualSrcBlend;
    clip_distance = f.shaderClipDistance;
    sampler_anisotropy = f.samplerAnisotropy;
    texture_compression_bc = f.textureCompressionBC;
    sample_rate_shading = f.sampleRateShading;
    static const char *type_name[] = {"other", "integrated GPU", "discrete GPU", "virtual GPU", "CPU (software)"};
    software_render = (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU);
    static std::string named;
    if (named == props.deviceName) return true;
    named = props.deviceName;
    announcing = this;
    printf("vk: using '%s' (%s)\n", props.deviceName,
           props.deviceType <= VK_PHYSICAL_DEVICE_TYPE_CPU ? type_name[props.deviceType] : "?");
    if (software_render)
        printf("vk: *** WARNING: software Vulkan -- rendering will be very slow. Install/update your GPU's Vulkan driver. ***\n");
    fflush(stdout);
    return true;
}

bool vk_context::create_logical_device() {
    const f32 prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = queue_family; qci.queueCount = 1; qci.pQueuePriorities = &prio;

    std::vector<const char *> exts;
#if defined(EMUSYNE_VK_BRIDGE)
    if (surface && vk_bridge::needed()) vk_bridge::device_extensions(phys, exts);
    else if (surface) exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
#else
    if (surface) exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
#endif
    const bool portability_subset = device_ext_available(phys, "VK_KHR_portability_subset");
    if (portability_subset) exts.push_back("VK_KHR_portability_subset");
    if (device_ext_available(phys, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) { exts.push_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME); dynamic_rendering = true; }
    if (surface && device_ext_available(phys, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) { exts.push_back(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME); display_timing = true; }
    // XBOX360_SHADER_ISA (a debugging aid of the Xbox 360 renderer's): the driver's own code for a shader.
    if (std::getenv("XBOX360_SHADER_ISA") && device_ext_available(phys, VK_AMD_SHADER_INFO_EXTENSION_NAME)) exts.push_back(VK_AMD_SHADER_INFO_EXTENSION_NAME);
    if (device_ext_available(phys, "VK_EXT_metal_objects")) { exts.push_back("VK_EXT_metal_objects"); metal_objects = true; }
    // Programmable sample positions: a 2x pixel's two where the guest's chip has them (0.25 and 0.75
    // within its range, its one-pixel grid).
    if (device_ext_available(phys, VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME)) {
        VkPhysicalDeviceSampleLocationsPropertiesEXT sl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties.pNext = &sl;
        vkGetPhysicalDeviceProperties2(phys, &properties);
        const float step = sl.sampleLocationSubPixelBits ? 1.0f / static_cast<float>(1u << sl.sampleLocationSubPixelBits) : 1.0f;
        const auto exact = [&](float v) { return std::fmod(v, step) == 0.0f; };
        if ((sl.sampleLocationSampleCounts & VK_SAMPLE_COUNT_2_BIT) && sl.maxSampleLocationGridSize.width >= 1 &&
            sl.maxSampleLocationGridSize.height >= 1 && sl.sampleLocationCoordinateRange[0] <= 0.25f &&
            sl.sampleLocationCoordinateRange[1] >= 0.75f && exact(0.25f) && exact(0.75f)) {
            exts.push_back(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME);
            sample_locations_2x = true;
        }
    }
    if (device_ext_available(phys, VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME)) {
        exts.push_back(VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME);
        stencil_export = true;
    }
    // Through its memory's handle, a file descriptor, on Windows an NT handle: the two devices being
    // of one GPU.
    if (const char *shared = vk_external_memory::extension(); shared && device_ext_available(phys, shared)) {
        exts.push_back(shared);
        if (device_ext_available(phys, VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME)) exts.push_back(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
        external_memory_fd = true;
        VkPhysicalDeviceIDProperties ids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties.pNext = &ids;
        vkGetPhysicalDeviceProperties2(phys, &properties);
        std::memcpy(device_uuid.data(), ids.deviceUUID, 16);
        std::memcpy(device_uuid.data() + 16, ids.driverUUID, 16);
    }

    if (device_ext_available(phys, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) {
        exts.push_back(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
        if (!external_memory_fd && device_ext_available(phys, VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME))
            exts.push_back(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties.pNext = &hp;
        vkGetPhysicalDeviceProperties2(phys, &properties);
        host_pointer_alignment = hp.minImportedHostPointerAlignment;
        external_memory_host = host_pointer_alignment != 0;
    }

    if (device_ext_available(phys, VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME)) {
        VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT fsi = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; f2.pNext = &fsi;
        vkGetPhysicalDeviceFeatures2(phys, &f2);
        if (fsi.fragmentShaderPixelInterlock) { exts.push_back(VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME); frag_shader_interlock = true; }
    }
    if (console_diagnostics && announcing == this) printf("vk: fragment_shader_interlock (pixel) = %s\n", frag_shader_interlock ? "yes" : "no");
    // MoltenVK has it, but SPIRV-Cross takes no per-vertex inputs ("PerVertexKHR decoration is not supported
    // in MSL"), so a pipeline reading them does not build.
#if !defined(__APPLE__)
    if (device_ext_available(phys, "VK_KHR_fragment_shader_barycentric")) {
        VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR barycentric = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR};
        VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; f2.pNext = &barycentric;
        vkGetPhysicalDeviceFeatures2(phys, &f2);
        if (barycentric.fragmentShaderBarycentric) {
            exts.push_back("VK_KHR_fragment_shader_barycentric");
            fragment_barycentric = true;
        }
    }
#endif

    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    // NVXX_DYNAMIC_STATE3=0 (a test switch): as on a driver without the third.
    const char *without_third = test_env("NVXX_DYNAMIC_STATE3");
    const bool third = device_ext_available(phys, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME) &&
                       !(without_third && !std::atoi(without_third));
    if (device_ext_available(phys, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) &&
        device_ext_available(phys, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME) && (third || props.vendorID != 0x5143)) { // Qualcomm: all or none
        eds.pNext = &eds2;
        if (third) eds2.pNext = &eds3;
        VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; f2.pNext = &eds;
        vkGetPhysicalDeviceFeatures2(phys, &f2);
        dynamic_raster = eds.extendedDynamicState && eds2.extendedDynamicState2;
        dynamic_polygon = dynamic_raster && eds3.extendedDynamicState3PolygonMode &&
                          (!depth_clamp || eds3.extendedDynamicState3DepthClampEnable);
        if (props.vendorID == 0x5143) dynamic_raster = dynamic_polygon;
        const char *keep_baked = test_env("NVXX_DYNAMIC_BLEND");
        dynamic_blend = dynamic_polygon && !(keep_baked && !std::atoi(keep_baked)) &&
                        eds3.extendedDynamicState3ColorBlendEnable && eds3.extendedDynamicState3ColorBlendEquation &&
                        eds3.extendedDynamicState3ColorWriteMask;
        const char *keep_samples = test_env("VK_DYNAMIC_SAMPLES"); // 0 (a test switch): as on a driver without
        dynamic_samples = dynamic_blend && !(keep_samples && !std::atoi(keep_samples)) && eds3.extendedDynamicState3RasterizationSamples &&
                          eds3.extendedDynamicState3AlphaToCoverageEnable && (!sample_locations_2x || eds3.extendedDynamicState3SampleLocationsEnable);
    }
    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR local{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR};
    if (dynamic_rendering && device_ext_available(phys, VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; f2.pNext = &local;
        vkGetPhysicalDeviceFeatures2(phys, &f2);
        local_read = local.dynamicRenderingLocalRead;
    }
    if (local_read) exts.push_back(VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME);
    if (dynamic_raster) {
        exts.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
        exts.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME);
        if (dynamic_polygon) exts.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
    }
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds_en{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2_en{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_en{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    eds_en.extendedDynamicState = VK_TRUE;
    eds2_en.extendedDynamicState2 = VK_TRUE;
    eds3_en.extendedDynamicState3PolygonMode = VK_TRUE;
    eds3_en.extendedDynamicState3DepthClampEnable = depth_clamp ? VK_TRUE : VK_FALSE;
    eds3_en.extendedDynamicState3ColorBlendEnable = eds3_en.extendedDynamicState3ColorBlendEquation =
        eds3_en.extendedDynamicState3ColorWriteMask = dynamic_blend ? VK_TRUE : VK_FALSE;
    eds3_en.extendedDynamicState3RasterizationSamples = eds3_en.extendedDynamicState3AlphaToCoverageEnable = dynamic_samples ? VK_TRUE : VK_FALSE;
    eds3_en.extendedDynamicState3SampleLocationsEnable = dynamic_samples && sample_locations_2x ? VK_TRUE : VK_FALSE;
    eds_en.pNext = &eds2_en;
    if (dynamic_polygon) eds2_en.pNext = &eds3_en;

    VkPhysicalDeviceFeatures feats = {};
    feats.fragmentStoresAndAtomics = frag_stores_atomics ? VK_TRUE : VK_FALSE;
    feats.shaderStorageImageWriteWithoutFormat = storage_write_any_format ? VK_TRUE : VK_FALSE;
    feats.occlusionQueryPrecise = occlusion_precise ? VK_TRUE : VK_FALSE;
    feats.dualSrcBlend = dual_source_blend ? VK_TRUE : VK_FALSE;
    feats.shaderClipDistance = clip_distance ? VK_TRUE : VK_FALSE;
    feats.textureCompressionBC = texture_compression_bc ? VK_TRUE : VK_FALSE;
    feats.depthClamp = depth_clamp ? VK_TRUE : VK_FALSE;
    feats.samplerAnisotropy = sampler_anisotropy ? VK_TRUE : VK_FALSE;
    feats.sampleRateShading = sample_rate_shading ? VK_TRUE : VK_FALSE;
    feats.independentBlend = VK_TRUE;
    feats.fillModeNonSolid = VK_TRUE;

    VkPhysicalDeviceDynamicRenderingFeaturesKHR dr = {};
    dr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR;
    dr.dynamicRendering = dynamic_rendering ? VK_TRUE : VK_FALSE;
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT fsi_en = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT};
    fsi_en.fragmentShaderPixelInterlock = VK_TRUE;
    if (frag_shader_interlock) dr.pNext = &fsi_en;
    VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR barycentric_en = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR};
    barycentric_en.fragmentShaderBarycentric = VK_TRUE;
    if (fragment_barycentric) {
        barycentric_en.pNext = dr.pNext;
        dr.pNext = &barycentric_en;
    }

#ifdef VK_KHR_portability_subset // MoltenVK's; Khronos' headers have it no longer (1.4.370)
    VkPhysicalDevicePortabilitySubsetFeaturesKHR portability{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR};
    if (portability_subset) {
        VkPhysicalDevicePortabilitySubsetFeaturesKHR supported{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR};
        VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        query.pNext = &supported;
        vkGetPhysicalDeviceFeatures2(phys, &query);
        // Portability devices require explicitly enabling swizzles.
        if (!supported.imageViewFormatSwizzle) {
            printf("vk: renderer requires image-view format swizzle support\n");
            return false;
        }
        portability.imageViewFormatSwizzle = VK_TRUE;
        sampler_lod_bias = portability.samplerMipLodBias = supported.samplerMipLodBias;
        portability.pNext = dr.pNext;
        dr.pNext = &portability;
    }
#elif defined(__APPLE__)
#error "these Vulkan headers lack VK_KHR_portability_subset, which MoltenVK needs"
#endif

    if (dynamic_raster) {
        (dynamic_polygon ? eds3_en.pNext : eds2_en.pNext) = dr.pNext;
        dr.pNext = &eds_en;
    }
    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR local_en{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR};
    local_en.dynamicRenderingLocalRead = VK_TRUE;
    if (local_read) {
        local_en.pNext = dr.pNext;
        dr.pNext = &local_en;
    }

    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT library_en{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    if (device_ext_available(phys, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) && device_ext_available(phys, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME)) {
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT links{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &links};
        vkGetPhysicalDeviceProperties2(phys, &p2);
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &library_en};
        vkGetPhysicalDeviceFeatures2(phys, &f2);
        fast_link = library_en.graphicsPipelineLibrary && links.graphicsPipelineLibraryFastLinking;
        if (fast_link) {
            exts.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
            exts.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
            library_en.pNext = dr.pNext;
            dr.pNext = &library_en;
        }
    }

    VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT cache_control_en{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT};
    if (device_ext_available(phys, VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &cache_control_en};
        vkGetPhysicalDeviceFeatures2(phys, &f2);
        pipeline_cache_control = cache_control_en.pipelineCreationCacheControl;
        if (pipeline_cache_control) {
            exts.push_back(VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME);
            cache_control_en.pNext = dr.pNext;
            dr.pNext = &cache_control_en;
        }
    }

    VkPhysicalDeviceMultiviewFeatures multiview_en{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES};
    multiview_en.multiview = VK_TRUE;
    if (want_multiview) {
        VkPhysicalDeviceMultiviewFeatures supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES};
        VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; f2.pNext = &supported;
        vkGetPhysicalDeviceFeatures2(phys, &f2);
        multiview = supported.multiview;
        if (multiview) {
            multiview_en.pNext = dr.pNext;
            dr.pNext = &multiview_en;
        }
        if (console_diagnostics && announcing == this) printf("vk: multiview = %s\n", multiview ? "yes" : "no");
    }

    VkDeviceCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<u32>(exts.size()); dci.ppEnabledExtensionNames = exts.data();
    dci.pEnabledFeatures = &feats;
    dci.pNext = &dr;
    const VkResult device_made = made_by ? made_by->create_device(made_by->user, phys, dci, device)
                                         : vkCreateDevice(phys, &dci, nullptr, &device);
    if (device_made != VK_SUCCESS) { printf("vk: device create failed\n"); return false; }
    vkGetDeviceQueue(device, queue_family, 0, &queue);
#if defined(EMUSYNE_VK_BRIDGE)
    if (surface && vk_bridge::needed()) vk_bridge::attach(phys, device, queue, queue_family);
#endif
    CmdBeginRendering = reinterpret_cast<PFN_vkCmdBeginRenderingKHR>(vkGetDeviceProcAddr(device, "vkCmdBeginRenderingKHR"));
    CmdEndRendering = reinterpret_cast<PFN_vkCmdEndRenderingKHR>(vkGetDeviceProcAddr(device, "vkCmdEndRenderingKHR"));
    if (display_timing) {
        GetRefreshCycleDuration = reinterpret_cast<PFN_vkGetRefreshCycleDurationGOOGLE>(vkGetDeviceProcAddr(device, "vkGetRefreshCycleDurationGOOGLE"));
        GetPastPresentationTiming = reinterpret_cast<PFN_vkGetPastPresentationTimingGOOGLE>(vkGetDeviceProcAddr(device, "vkGetPastPresentationTimingGOOGLE"));
        display_timing = GetRefreshCycleDuration && GetPastPresentationTiming;
    }
    if (console_diagnostics && announcing == this) printf("vk: display timing = %s\n", display_timing ? "yes" : "no");
    if (dynamic_raster) {
        const auto load = [&](auto &fn, const char *name) { fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(vkGetDeviceProcAddr(device, name)); return fn != nullptr; };
        dynamic_raster = load(CmdSetCullMode, "vkCmdSetCullModeEXT") && load(CmdSetFrontFace, "vkCmdSetFrontFaceEXT") &&
                         load(CmdSetDepthTestEnable, "vkCmdSetDepthTestEnableEXT") &&
                         load(CmdSetDepthWriteEnable, "vkCmdSetDepthWriteEnableEXT") &&
                         load(CmdSetDepthCompareOp, "vkCmdSetDepthCompareOpEXT") &&
                         load(CmdSetStencilTestEnable, "vkCmdSetStencilTestEnableEXT") &&
                         load(CmdSetStencilOp, "vkCmdSetStencilOpEXT") &&
                         load(CmdSetDepthBiasEnable, "vkCmdSetDepthBiasEnableEXT");
        dynamic_polygon = dynamic_raster && dynamic_polygon && load(CmdSetPolygonMode, "vkCmdSetPolygonModeEXT") &&
                          (!depth_clamp || load(CmdSetDepthClampEnable, "vkCmdSetDepthClampEnableEXT"));
        dynamic_blend = dynamic_polygon && dynamic_blend &&
                        load(CmdSetColorBlendEnable, "vkCmdSetColorBlendEnableEXT") &&
                        load(CmdSetColorBlendEquation, "vkCmdSetColorBlendEquationEXT") &&
                        load(CmdSetColorWriteMask, "vkCmdSetColorWriteMaskEXT");
        dynamic_topology = dynamic_blend && load(CmdSetPrimitiveTopology, "vkCmdSetPrimitiveTopologyEXT") &&
                           load(CmdSetPrimitiveRestartEnable, "vkCmdSetPrimitiveRestartEnableEXT");
        dynamic_samples = dynamic_topology && dynamic_samples && load(CmdSetRasterizationSamples, "vkCmdSetRasterizationSamplesEXT") &&
                          load(CmdSetAlphaToCoverageEnable, "vkCmdSetAlphaToCoverageEnableEXT") &&
                          (!sample_locations_2x || (load(CmdSetSampleLocationsEnable, "vkCmdSetSampleLocationsEnableEXT") &&
                                                    load(CmdSetSampleLocations, "vkCmdSetSampleLocationsEXT")));
    } else dynamic_polygon = dynamic_blend = dynamic_samples = false;
    if (console_diagnostics && announcing == this) {
        printf("vk: dynamic rasteriser state = %s, dynamic blend = %s, dynamic samples = %s\n",
               !dynamic_raster ? "no" : dynamic_polygon ? "yes" : "yes but the polygon mode", dynamic_blend ? "yes" : "no", dynamic_samples ? "yes" : "no");
        printf("vk: dynamic rendering local read = %s\n", local_read ? "yes" : "no");
        printf("vk: depth clamp = %s\n", depth_clamp ? "yes" : "no");
        printf("vk: Xenos 2x sample positions = %s\n", sample_locations_2x ? "yes" : "no");
    }
    return true;
}

u64 vk_context::display_cycle_ns() const {
    if (!swapchain) return 0;
    if (!display_timing) {
        // Without the extension: the refresh as SDL reports its mode, 0 unknown. A compositor's own
        // frame limit does not show here.
        const SDL_DisplayMode *mode = window ? SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window)) : nullptr;
        if (!mode) return 0;
        if (mode->refresh_rate_numerator > 0 && mode->refresh_rate_denominator > 0)
            return static_cast<u64>(1e9 * static_cast<f64>(mode->refresh_rate_denominator) / static_cast<f64>(mode->refresh_rate_numerator) + 0.5);
        return mode->refresh_rate > 0.0f ? static_cast<u64>(1e9 / static_cast<f64>(mode->refresh_rate) + 0.5) : 0;
    }
    VkRefreshCycleDurationGOOGLE cycle{};
    return GetRefreshCycleDuration(device, swapchain, &cycle) == VK_SUCCESS ? cycle.refreshDuration : 0;
}

VkPresentModeKHR vk_context::desired_present_mode() const {
    bool want_imm = (vsync_mode == 2) || (vsync_mode == 0 && dyn_immediate);
    return (want_imm && has_immediate) ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
}

void vk_context::set_present(i32 mode, bool dyn_imm) {
    if (mode == vsync_mode && dyn_imm == dyn_immediate) return;
    vsync_mode = mode; dyn_immediate = dyn_imm;
    present_changed = window && desired_present_mode() != present_mode;
}

bool vk_context::apply_present() {
    return present_changed && recreate_swapchain();
}

bool vk_context::recreate_swapchain() {
    jsm::waiting waiting("making the window's swapchain");
    i32 w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (w <= 0 || h <= 0) return false;
    // A size that fails is not tried again until the window's size changes.
    window_pixels_w = w;
    window_pixels_h = h;

    if (!device_lost.load(std::memory_order_relaxed)) vkDeviceWaitIdle(device);

    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps);

    u32 fn = 0; vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fn, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(fn); vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fn, fmts.data());
    // A surface whose window is gone, its compositor ended under the app, has no formats.
    if (!fn) return false;
    VkSurfaceFormatKHR fmt = fmts[0];
    for (auto &f : fmts) if (f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { fmt = f; break; }
    swapchain_format = fmt.format; swapchain_colorspace = fmt.colorSpace;

    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFFu) { ext.width = static_cast<u32>(w); ext.height = static_cast<u32>(h); }
    swapchain_extent = ext;

    {
        u32 pmn = 0; vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pmn, nullptr);
        std::vector<VkPresentModeKHR> pms(pmn); vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pmn, pms.data());
        has_immediate = false;
        for (auto p : pms) if (p == VK_PRESENT_MODE_IMMEDIATE_KHR) has_immediate = true;
    }
    present_mode = desired_present_mode();
    present_changed = false;

    u32 want = std::max(caps.minImageCount, 2u);
    if (present_mode == VK_PRESENT_MODE_MAILBOX_KHR && want < 3) want = 3;
    if (caps.maxImageCount && want > caps.maxImageCount) want = caps.maxImageCount;
    swapchain_min_images = caps.minImageCount;

    VkSwapchainCreateInfoKHR sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = surface;
    sci.minImageCount = want;
    sci.imageFormat = fmt.format; sci.imageColorSpace = fmt.colorSpace;
    sci.imageExtent = ext; sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    swapchain_readable = swapchain_readable && (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (swapchain_readable) sci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // The frames are drawn as the window stands: a turned display (Android's) is the compositor's to turn.
    sci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                           ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = present_mode;
    sci.clipped = VK_TRUE;
    VkSwapchainKHR old = swapchain;
    sci.oldSwapchain = old;
    VkSwapchainKHR ns{};
    if (vkCreateSwapchainKHR(device, &sci, nullptr, &ns) != VK_SUCCESS) { printf("vk: swapchain create failed\n"); return false; }

    destroy_swapchain();
    if (old) vkDestroySwapchainKHR(device, old, nullptr);
    swapchain = ns;

    u32 in = 0; vkGetSwapchainImagesKHR(device, swapchain, &in, nullptr);
    swapchain_images.resize(in); vkGetSwapchainImagesKHR(device, swapchain, &in, swapchain_images.data());
    swapchain_views.resize(in);
    swapchain_generation++;
    for (u32 i = 0; i < in; i++) {
        VkImageViewCreateInfo vi = {};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = swapchain_images[i]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = swapchain_format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCreateImageView(device, &vi, nullptr, &swapchain_views[i]);
    }
    printf("vk: the window's swapchain: %ux%u, %u images\n", ext.width, ext.height, in);
    return true;
}

bool vk_context::follow_window_size() {
    i32 w = 0, h = 0;
    if (!window || !SDL_GetWindowSizeInPixels(window, &w, &h)) return false;
    return w > 0 && h > 0 && (w != window_pixels_w || h != window_pixels_h) && recreate_swapchain();
}

bool vk_context::recreate_surface() {
    if (!window) return false;
    jsm::waiting waiting("making the window's surface");
    if (!device_lost.load(std::memory_order_relaxed)) vkDeviceWaitIdle(device);
    destroy_swapchain();
    if (swapchain) { vkDestroySwapchainKHR(device, swapchain, nullptr); swapchain = VK_NULL_HANDLE; }
    if (surface) { vkDestroySurfaceKHR(instance, surface, nullptr); surface = VK_NULL_HANDLE; }
    if (!make_window_surface(window, instance, surface)) return false;
    printf("vk: a new surface for the window\n");
    return recreate_swapchain();
}

void vk_context::destroy_swapchain() {
    for (auto v : swapchain_views) if (v) vkDestroyImageView(device, v, nullptr);
    swapchain_views.clear();
    swapchain_images.clear();
}

VkCommandBuffer vk_context::begin_oneshot() {
    VkCommandBufferAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = cmd_pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
    VkCommandBuffer cb{}; vkAllocateCommandBuffers(device, &ai, &cb);
    VkCommandBufferBeginInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);
    return cb;
}

void vk_context::end_oneshot(VkCommandBuffer cb) {
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1; si.pCommandBuffers = &cb;
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence{}; vkCreateFence(device, &fi, nullptr, &fence);
    // (A fence given to a submission that failed never signals: not waited for.)
    const VkResult submitted = vkQueueSubmit(queue, 1, &si, fence);
    if (submitted != VK_SUCCESS) lost(submitted, "vkQueueSubmit");
    else {
        // (Not one wait without limit: where the device is lost during it, the fence need never signal, and on AMD's
        // driver for Windows neither the wait nor the fence's status says so, only a submission. Each quarter of a second
        // the fence and the queue are asked.)
        VkResult waited;
        while ((waited = vkWaitForFences(device, 1, &fence, VK_TRUE, 250'000'000)) == VK_TIMEOUT)
            if (lost(vkGetFenceStatus(device, fence), "vkGetFenceStatus") || lost(vkQueueSubmit(queue, 0, nullptr, VK_NULL_HANDLE), "vkQueueSubmit")) break;
        if (waited != VK_SUCCESS) lost(waited, "vkWaitForFences");
    }
    vkDestroyFence(device, fence, nullptr);
    vkFreeCommandBuffers(device, cmd_pool, 1, &cb);
}

bool vk_context::lost(VkResult result, const char *call) {
    if (result != VK_ERROR_DEVICE_LOST) return device_lost.load(std::memory_order_relaxed);
    const char *none = nullptr;
    if (lost_call.compare_exchange_strong(none, call)) {
        std::fprintf(stderr, "[vulkan] the GPU was lost: %s answered VK_ERROR_DEVICE_LOST (VkResult -4)\n", call);
        device_lost.store(true, std::memory_order_release);
    }
    return true;
}

std::string vk_context::lost_message() const {
    return std::string("the GPU was lost (") + lost_by() +
           " answered VK_ERROR_DEVICE_LOST, VkResult -4): the driver or the system reset it, as they do when it is not through with its work in time";
}

void vk_context::destroy() {
    if (device && !device_lost.load(std::memory_order_relaxed)) vkDeviceWaitIdle(device); // (lost: it need not return)
    destroy_swapchain();
    if (swapchain) { vkDestroySwapchainKHR(device, swapchain, nullptr); swapchain = VK_NULL_HANDLE; }
    if (sampler_nearest) { vkDestroySampler(device, sampler_nearest, nullptr); sampler_nearest = VK_NULL_HANDLE; }
    if (sampler_linear) { vkDestroySampler(device, sampler_linear, nullptr); sampler_linear = VK_NULL_HANDLE; }
    if (descriptor_pool) { vkDestroyDescriptorPool(device, descriptor_pool, nullptr); descriptor_pool = VK_NULL_HANDLE; }
    if (cmd_pool) { vkDestroyCommandPool(device, cmd_pool, nullptr); cmd_pool = VK_NULL_HANDLE; }
    if (allocator) { vmaDestroyAllocator(allocator); allocator = nullptr; }
    if (ahead) {
        if (const memory_ahead::account c = ahead->counted(); test_env("EMUSYNE_GPU_ALLOC_LOG"))
            std::fprintf(stderr, "[gpu alloc] blocks: %u handed over as they lay (%.1f ms), %u once made (%.1f ms), %u made on the spot (%.1f ms), %u not wanted; %.1f ms making them ahead; %u resources' own memory (%.1f ms, the longest %.1f)\n",
                         c.ready, c.ready_ms, c.waited, c.waited_ms, c.late, c.late_ms, c.given_back, c.ahead_ms, c.own, c.own_ms, c.own_longest_ms);
        ahead.reset();
    }
    if (device) { vkDestroyDevice(device, nullptr); device = VK_NULL_HANDLE; }
    if (surface) { vkDestroySurfaceKHR(instance, surface, nullptr); surface = VK_NULL_HANDLE; }
    if (debug_messenger) {
        auto fn = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (fn) fn(instance, debug_messenger, nullptr);
        debug_messenger = VK_NULL_HANDLE;
    }
    if (instance) { vkDestroyInstance(instance, nullptr); instance = VK_NULL_HANDLE; }
}
#endif
