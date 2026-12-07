#include "render/vk_bridge_present.h"
#include "helpers/waiting_in.h"
#if defined(VK_NO_PROTOTYPES) && defined(__ANDROID__)
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
constexpr uint32_t slots_count = 3;

// The next blocking step under a jsm::waiting already in scope, which restores what was there before it.
void waiting_in_now(const char *what) { jsm::waiting_in = what; }

// The platform driver's commands, for the device that shows the frames.
#define SYSTEM_COMMANDS(X) X(vkCreateInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkCreateDevice) X(vkGetDeviceQueue) X(vkCreateAndroidSurfaceKHR) X(vkDestroySurfaceKHR) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) X(vkQueueSubmit) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkCreateSemaphore) X(vkImportSemaphoreFdKHR) \
    X(vkGetAndroidHardwareBufferPropertiesANDROID) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkAllocateMemory) X(vkFreeMemory) \
    X(vkBindBufferMemory) X(vkDeviceWaitIdle)

struct system_driver {
#define DECLARE(name) PFN_##name name{};
    SYSTEM_COMMANDS(DECLARE)
#undef DECLARE
    PFN_vkGetInstanceProcAddr get{};
    VkInstance instance{};
    VkPhysicalDevice phys{};
    VkDevice device{};
    VkQueue queue{};
    uint32_t family{};
    VkCommandPool pool{};
    VkSurfaceKHR surface{};
    VkSwapchainKHR swapchain{};
    std::vector<VkImage> images;
    VkSurfaceFormatKHR format{VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    bool opened{}, failed{};
} sys;

// libnativewindow: native_handle_t (version, numFds, numInts, data[]); the buffer's dma-buf is data[0].
const int *(*buffer_handle)(const AHardwareBuffer *);

struct slot {
    AHardwareBuffer *buffer{};
    VkBuffer shared{};              // the system driver's view: a buffer
    VkDeviceMemory shared_memory{};
    VkImage linear{};               // the chosen driver's view: a linear image of the frame's rows
    VkDeviceMemory linear_memory{};
    VkCommandBuffer commands{};     // the system driver's copy into its swapchain
    VkFence done{};
    VkSemaphore drawn{}, acquired{}, shown{};
    bool busy{};
};

struct swapchain {
    VkFormat format{};
    VkExtent2D extent{};
    uint32_t stride{};
    std::vector<VkImage> images;
    std::vector<VkDeviceMemory> memory;
    std::vector<VkFence> copied;
    std::vector<VkCommandBuffer> commands;
    uint32_t next{}, slot_next{};
    slot slots[slots_count];
    VkResult status{VK_SUCCESS};
    bool retired{};   // an old swapchain a new one replaced: its images are gone, the app destroys it
};

struct chosen_driver {
    VkPhysicalDevice phys{};
    VkDevice device{};
    VkQueue queue{};
    uint32_t family{};
    VkCommandPool pool{};
    VkSemaphore exported{};
    PFN_vkGetSemaphoreFdKHR semaphore_fd{};
    PFN_vkGetMemoryFdPropertiesKHR memory_fd_properties{};
} drv;

int surface_tag;   // the one window's surface: its address is the handle

bool open_system_driver() {
    if (sys.opened || sys.failed) return sys.opened;
    sys.failed = true;
    sys.get = vk_dispatch_system_loader();
    if (void *window_library = dlopen("libnativewindow.so", RTLD_NOW | RTLD_LOCAL))
        buffer_handle = reinterpret_cast<const int *(*)(const AHardwareBuffer *)>(dlsym(window_library, "AHardwareBuffer_getNativeHandle"));
    if (!sys.get || !buffer_handle) {
        std::fprintf(stderr, "[vk-bridge] no system libvulkan.so or AHardwareBuffer_getNativeHandle\n");
        return false;
    }
    sys.vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(sys.get(VK_NULL_HANDLE, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "emusyne-present";
    app.apiVersion = VK_API_VERSION_1_1;
    const char *instance_extensions[]{VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instance_extensions;
    if (!sys.vkCreateInstance || sys.vkCreateInstance(&ici, nullptr, &sys.instance) != VK_SUCCESS) {
        std::fprintf(stderr, "[vk-bridge] the system driver's instance failed\n");
        return false;
    }
#define LOAD(name) sys.name = reinterpret_cast<PFN_##name>(sys.get(sys.instance, #name));
    SYSTEM_COMMANDS(LOAD)
#undef LOAD
    uint32_t count = 1;
    if (sys.vkEnumeratePhysicalDevices(sys.instance, &count, &sys.phys) < 0 || !count) return false;
    uint32_t families = 0;
    sys.vkGetPhysicalDeviceQueueFamilyProperties(sys.phys, &families, nullptr);
    std::vector<VkQueueFamilyProperties> family_properties(families);
    sys.vkGetPhysicalDeviceQueueFamilyProperties(sys.phys, &families, family_properties.data());
    for (sys.family = 0; sys.family < families && !(family_properties[sys.family].queueFlags & VK_QUEUE_GRAPHICS_BIT); ++sys.family) {}
    if (sys.family == families) return false;
    const char *device_extensions[]{VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
                                    VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = sys.family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 4;
    dci.ppEnabledExtensionNames = device_extensions;
    if (sys.vkCreateDevice(sys.phys, &dci, nullptr, &sys.device) != VK_SUCCESS) {
        std::fprintf(stderr, "[vk-bridge] the system driver's device failed\n");
        return false;
    }
    sys.vkGetDeviceQueue(sys.device, sys.family, 0, &sys.queue);
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = sys.family;
    if (sys.vkCreateCommandPool(sys.device, &pci, nullptr, &sys.pool) != VK_SUCCESS) return false;
    sys.failed = false;
    sys.opened = true;
    std::fprintf(stderr, "[vk-bridge] frames drawn on %s, shown by the system driver\n", vk_dispatch_driver_name());
    return true;
}

uint32_t memory_type(VkPhysicalDevice phys, uint32_t bits, VkMemoryPropertyFlags wanted) {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(phys, &properties);
    for (uint32_t i = 0; i < properties.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    for (uint32_t i = 0; i < properties.memoryTypeCount; ++i)
        if (bits & (1u << i)) return i;
    return 0;
}

void drop_slot(slot &s) {
    jsm::waiting waiting("the bridge: a shown frame's end, before its slot goes (system vkWaitForFences)");
    if (s.busy) sys.vkWaitForFences(sys.device, 1, &s.done, VK_TRUE, UINT64_MAX);
    if (s.linear) vkDestroyImage(drv.device, s.linear, nullptr);
    if (s.linear_memory) vkFreeMemory(drv.device, s.linear_memory, nullptr);
    if (s.shared) sys.vkDestroyBuffer(sys.device, s.shared, nullptr);
    if (s.shared_memory) sys.vkFreeMemory(sys.device, s.shared_memory, nullptr);
    if (s.buffer) AHardwareBuffer_release(s.buffer);
    if (s.done) sys.vkDestroyFence(sys.device, s.done, nullptr);
    s = slot{};
}

// A shared buffer of stride x (height + 4) pixels: the chosen driver's linear image can want a little past its rows.
bool make_slot(slot &s, uint32_t width, uint32_t height, uint32_t stride) {
    const VkDeviceSize bytes = VkDeviceSize(stride) * (height + 4) * 4;
    AHardwareBuffer_Desc desc{};
    desc.width = static_cast<uint32_t>(bytes);
    desc.height = 1;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
    desc.usage = AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER;
    if (AHardwareBuffer_allocate(&desc, &s.buffer) != 0) return false;
    VkAndroidHardwareBufferPropertiesANDROID properties{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    if (sys.vkGetAndroidHardwareBufferPropertiesANDROID(sys.device, s.buffer, &properties) != VK_SUCCESS) return false;
    VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &external};
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (sys.vkCreateBuffer(sys.device, &bci, nullptr, &s.shared) != VK_SUCCESS) return false;
    uint32_t type = 0;
    while (type < 31 && !(properties.memoryTypeBits & (1u << type))) ++type;
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.buffer = s.shared;
    VkImportAndroidHardwareBufferInfoANDROID import{VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, &dedicated};
    import.buffer = s.buffer;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import};
    mai.allocationSize = properties.allocationSize;
    mai.memoryTypeIndex = type;
    if (sys.vkAllocateMemory(sys.device, &mai, nullptr, &s.shared_memory) != VK_SUCCESS ||
        sys.vkBindBufferMemory(sys.device, s.shared, s.shared_memory, 0) != VK_SUCCESS) return false;

    // The chosen driver reads the buffer's dma-buf as a linear image of rows of the stride.
    const int dma_buf = dup(buffer_handle(s.buffer)[3]);
    if (dma_buf < 0) return false;
    const off_t dma_bytes = lseek(dma_buf, 0, SEEK_END);
    lseek(dma_buf, 0, SEEK_SET);
    VkSubresourceLayout plane{0, 0, VkDeviceSize(stride) * 4, 0, 0};
    VkImageDrmFormatModifierExplicitCreateInfoEXT modifier{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
    modifier.drmFormatModifier = 0;   // DRM_FORMAT_MOD_LINEAR
    modifier.drmFormatModifierPlaneCount = 1;
    modifier.pPlaneLayouts = &plane;
    VkExternalMemoryImageCreateInfo external_image{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &modifier};
    external_image.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external_image};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = sys.format.format;
    ici.extent = {width, height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (vkCreateImage(drv.device, &ici, nullptr, &s.linear) != VK_SUCCESS) {
        close(dma_buf);
        return false;
    }
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(drv.device, s.linear, &requirements);
    VkMemoryFdPropertiesKHR fd_properties{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    if (drv.memory_fd_properties)
        drv.memory_fd_properties(drv.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, dma_buf, &fd_properties);
    if (requirements.size > VkDeviceSize(dma_bytes))
        std::fprintf(stderr, "[vk-bridge] the linear image wants %llu bytes, the buffer has %lld\n",
                     static_cast<unsigned long long>(requirements.size), static_cast<long long>(dma_bytes));
    VkMemoryDedicatedAllocateInfo image_dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    image_dedicated.image = s.linear;
    VkImportMemoryFdInfoKHR fd_import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, &image_dedicated};
    fd_import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    fd_import.fd = dma_buf;
    VkMemoryAllocateInfo image_mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fd_import};
    image_mai.allocationSize = requirements.size;
    image_mai.memoryTypeIndex = memory_type(drv.phys, requirements.memoryTypeBits &
                                            (fd_properties.memoryTypeBits ? fd_properties.memoryTypeBits : ~0u), 0);
    if (vkAllocateMemory(drv.device, &image_mai, nullptr, &s.linear_memory) != VK_SUCCESS) {
        close(dma_buf);
        return false;
    }
    if (vkBindImageMemory(drv.device, s.linear, s.linear_memory, 0) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = sys.pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    if (!s.commands && sys.vkAllocateCommandBuffers(sys.device, &cbai, &s.commands) != VK_SUCCESS) return false;
    if (sys.vkCreateFence(sys.device, &fci, nullptr, &s.done) != VK_SUCCESS) return false;
    if (!s.drawn && sys.vkCreateSemaphore(sys.device, &sci, nullptr, &s.drawn) != VK_SUCCESS) return false;
    if (!s.acquired && sys.vkCreateSemaphore(sys.device, &sci, nullptr, &s.acquired) != VK_SUCCESS) return false;
    if (!s.shown && sys.vkCreateSemaphore(sys.device, &sci, nullptr, &s.shown) != VK_SUCCESS) return false;
    return true;
}

// A swapchain's images and slots go (a new one takes the slots' place); the app still holds, and destroys, the
// swapchain itself, as Vulkan's oldSwapchain is.
void retire_swapchain(swapchain *chain) {
    if (!chain || chain->retired) return;
    jsm::waiting waiting("the bridge: an old swapchain's work done (vkDeviceWaitIdle)");
    vkDeviceWaitIdle(drv.device);
    sys.vkDeviceWaitIdle(sys.device);
    for (slot &s : chain->slots) {
        const VkCommandBuffer commands = s.commands;
        const VkSemaphore drawn = s.drawn, acquired = s.acquired, shown = s.shown;
        drop_slot(s);
        s.commands = commands;   // the pool keeps them; reused by the next swapchain's slots
        s.drawn = drawn;
        s.acquired = acquired;
        s.shown = shown;
    }
    for (size_t i = 0; i < chain->images.size(); ++i) {
        vkDestroyImage(drv.device, chain->images[i], nullptr);
        vkFreeMemory(drv.device, chain->memory[i], nullptr);
        vkDestroyFence(drv.device, chain->copied[i], nullptr);
    }
    chain->images.clear();
    chain->memory.clear();
    chain->copied.clear();
    chain->retired = true;
    chain->status = VK_ERROR_OUT_OF_DATE_KHR;
}

void drop_swapchain(swapchain *chain) {
    retire_swapchain(chain);
    delete chain;
}

// ── The window commands ─────────────────────────────────────────────────────────────────────────────────────────

VKAPI_ATTR VkResult VKAPI_CALL create_surface(VkInstance, const VkAndroidSurfaceCreateInfoKHR *info,
                                              const VkAllocationCallbacks *, VkSurfaceKHR *surface) {
    if (!open_system_driver()) return VK_ERROR_INITIALIZATION_FAILED;
    if (sys.surface) {
        if (sys.swapchain) sys.vkDestroySwapchainKHR(sys.device, sys.swapchain, nullptr);
        sys.swapchain = VK_NULL_HANDLE;
        sys.vkDestroySurfaceKHR(sys.instance, sys.surface, nullptr);
        sys.surface = VK_NULL_HANDLE;
    }
    const VkResult made = sys.vkCreateAndroidSurfaceKHR(sys.instance, info, nullptr, &sys.surface);
    if (made != VK_SUCCESS) return made;
    uint32_t count = 0;
    sys.vkGetPhysicalDeviceSurfaceFormatsKHR(sys.phys, sys.surface, &count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(count);
    sys.vkGetPhysicalDeviceSurfaceFormatsKHR(sys.phys, sys.surface, &count, formats.data());
    sys.format = formats.empty() ? VkSurfaceFormatKHR{VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR} : formats[0];
    for (const VkSurfaceFormatKHR &f : formats)
        if (f.format == VK_FORMAT_R8G8B8A8_UNORM) { sys.format = f; break; }
    *surface = reinterpret_cast<VkSurfaceKHR>(&surface_tag);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL destroy_surface(VkInstance, VkSurfaceKHR, const VkAllocationCallbacks *) {
    if (!sys.opened) return;
    sys.vkDeviceWaitIdle(sys.device);
    if (sys.swapchain) sys.vkDestroySwapchainKHR(sys.device, sys.swapchain, nullptr);
    sys.swapchain = VK_NULL_HANDLE;
    sys.images.clear();
    if (sys.surface) sys.vkDestroySurfaceKHR(sys.instance, sys.surface, nullptr);
    sys.surface = VK_NULL_HANDLE;
}

VKAPI_ATTR VkResult VKAPI_CALL surface_support(VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32 *supported) {
    *supported = VK_TRUE;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL surface_capabilities(VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR *caps) {
    if (!sys.surface) return VK_ERROR_SURFACE_LOST_KHR;
    const VkResult result = sys.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(sys.phys, sys.surface, caps);
    caps->supportedUsageFlags |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL surface_formats(VkPhysicalDevice, VkSurfaceKHR, uint32_t *count, VkSurfaceFormatKHR *formats) {
    if (!formats) { *count = 1; return VK_SUCCESS; }
    if (*count < 1) return VK_INCOMPLETE;
    *count = 1;
    formats[0] = sys.format;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL surface_present_modes(VkPhysicalDevice, VkSurfaceKHR, uint32_t *count, VkPresentModeKHR *modes) {
    if (!sys.surface) return VK_ERROR_SURFACE_LOST_KHR;
    return sys.vkGetPhysicalDeviceSurfacePresentModesKHR(sys.phys, sys.surface, count, modes);
}

VKAPI_ATTR VkResult VKAPI_CALL create_swapchain(VkDevice, const VkSwapchainCreateInfoKHR *info, const VkAllocationCallbacks *,
                                                VkSwapchainKHR *made) {
    if (!sys.surface) return VK_ERROR_SURFACE_LOST_KHR;
    retire_swapchain(reinterpret_cast<swapchain *>(info->oldSwapchain));
    VkSurfaceCapabilitiesKHR caps{};
    sys.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(sys.phys, sys.surface, &caps);
    const VkExtent2D extent = info->imageExtent;
    VkSwapchainCreateInfoKHR real{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    real.surface = sys.surface;
    real.minImageCount = std::max(caps.minImageCount, 3u);
    if (caps.maxImageCount) real.minImageCount = std::min(real.minImageCount, caps.maxImageCount);
    real.imageFormat = sys.format.format;
    real.imageColorSpace = sys.format.colorSpace;
    real.imageExtent = extent;
    real.imageArrayLayers = 1;
    real.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    real.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    real.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    real.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                                                                            : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    real.presentMode = info->presentMode;
    real.clipped = VK_TRUE;
    real.oldSwapchain = sys.swapchain;
    VkSwapchainKHR replacement{};
    const VkResult real_made = sys.vkCreateSwapchainKHR(sys.device, &real, nullptr, &replacement);
    if (sys.swapchain) sys.vkDestroySwapchainKHR(sys.device, sys.swapchain, nullptr);
    sys.swapchain = VK_NULL_HANDLE;
    if (real_made != VK_SUCCESS) return real_made;
    sys.swapchain = replacement;
    uint32_t count = 0;
    sys.vkGetSwapchainImagesKHR(sys.device, sys.swapchain, &count, nullptr);
    sys.images.resize(count);
    sys.vkGetSwapchainImagesKHR(sys.device, sys.swapchain, &count, sys.images.data());

    auto *chain = new swapchain();
    chain->format = info->imageFormat;
    chain->extent = extent;
    chain->stride = (extent.width + 63u) & ~63u;
    const uint32_t images = std::max(info->minImageCount, 2u);
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = drv.pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = images;
    chain->commands.resize(images);
    bool ok = vkAllocateCommandBuffers(drv.device, &cbai, chain->commands.data()) == VK_SUCCESS;
    for (uint32_t i = 0; ok && i < images; ++i) {
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = info->imageFormat;
        ici.extent = {extent.width, extent.height, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = info->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkImage image{};
        VkDeviceMemory memory{};
        VkFence fence{};
        ok = vkCreateImage(drv.device, &ici, nullptr, &image) == VK_SUCCESS;
        if (ok) {
            VkMemoryRequirements requirements{};
            vkGetImageMemoryRequirements(drv.device, image, &requirements);
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = requirements.size;
            mai.memoryTypeIndex = memory_type(drv.phys, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            ok = vkAllocateMemory(drv.device, &mai, nullptr, &memory) == VK_SUCCESS &&
                 vkBindImageMemory(drv.device, image, memory, 0) == VK_SUCCESS;
        }
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        ok = ok && vkCreateFence(drv.device, &fci, nullptr, &fence) == VK_SUCCESS;
        chain->images.push_back(image);
        chain->memory.push_back(memory);
        chain->copied.push_back(fence);
    }
    static slot kept[slots_count];   // command buffers and semaphores outlive a swapchain
    for (uint32_t i = 0; ok && i < slots_count; ++i) {
        chain->slots[i].commands = kept[i].commands;
        chain->slots[i].drawn = kept[i].drawn;
        chain->slots[i].acquired = kept[i].acquired;
        chain->slots[i].shown = kept[i].shown;
        ok = make_slot(chain->slots[i], extent.width, extent.height, chain->stride);
        kept[i].commands = chain->slots[i].commands;
        kept[i].drawn = chain->slots[i].drawn;
        kept[i].acquired = chain->slots[i].acquired;
        kept[i].shown = chain->slots[i].shown;
    }
    if (ok && !drv.exported) {
        VkExportSemaphoreCreateInfo export_info{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
        export_info.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &export_info};
        ok = vkCreateSemaphore(drv.device, &sci, nullptr, &drv.exported) == VK_SUCCESS;
    }
    if (!ok) {
        std::fprintf(stderr, "[vk-bridge] a %ux%u swapchain could not be made\n", extent.width, extent.height);
        drop_swapchain(chain);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::fprintf(stderr, "[vk-bridge] swapchain %ux%u: %u images drawn, %u shared buffers (stride %u), %zu shown\n",
                 extent.width, extent.height, images, slots_count, chain->stride, sys.images.size());
    *made = reinterpret_cast<VkSwapchainKHR>(chain);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL destroy_swapchain(VkDevice, VkSwapchainKHR chain, const VkAllocationCallbacks *) {
    drop_swapchain(reinterpret_cast<swapchain *>(chain));
}

VKAPI_ATTR VkResult VKAPI_CALL swapchain_images(VkDevice, VkSwapchainKHR handle, uint32_t *count, VkImage *images) {
    const swapchain *chain = reinterpret_cast<const swapchain *>(handle);
    const uint32_t total = static_cast<uint32_t>(chain->images.size());
    if (!images) { *count = total; return VK_SUCCESS; }
    const uint32_t given = std::min(*count, total);
    std::copy_n(chain->images.begin(), given, images);
    *count = given;
    return given < total ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL acquire_image(VkDevice, VkSwapchainKHR handle, uint64_t timeout, VkSemaphore semaphore,
                                             VkFence fence, uint32_t *index) {
    swapchain *chain = reinterpret_cast<swapchain *>(handle);
    if (chain->status < 0) return chain->status;
    const uint32_t i = chain->next;
    jsm::waiting waiting("the bridge: an image's last copy out (vkWaitForFences)");
    const VkResult waited = vkWaitForFences(drv.device, 1, &chain->copied[i], VK_TRUE, timeout);
    if (waited != VK_SUCCESS) return waited == VK_TIMEOUT ? VK_NOT_READY : waited;
    chain->next = (i + 1) % static_cast<uint32_t>(chain->images.size());
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.signalSemaphoreCount = semaphore ? 1u : 0u;
    si.pSignalSemaphores = &semaphore;
    if (semaphore || fence) {
        waiting_in_now("the bridge: the acquired image's signal (vkQueueSubmit)");
        const VkResult signalled = vkQueueSubmit(drv.queue, 1, &si, fence);
        if (signalled != VK_SUCCESS) return signalled;
    }
    *index = i;
    return VK_SUCCESS;
}

VkImageMemoryBarrier image_barrier(VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
                                   uint32_t src_family = VK_QUEUE_FAMILY_IGNORED, uint32_t dst_family = VK_QUEUE_FAMILY_IGNORED) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = src_family;
    b.dstQueueFamilyIndex = dst_family;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return b;
}

VKAPI_ATTR VkResult VKAPI_CALL present(VkQueue, const VkPresentInfoKHR *info) {
    VkResult result = VK_SUCCESS;
    for (uint32_t n = 0; n < info->swapchainCount; ++n) {
        swapchain *chain = reinterpret_cast<swapchain *>(info->pSwapchains[n]);
        const uint32_t i = info->pImageIndices[n];
        if (chain->retired || i >= chain->images.size()) {
            if (info->pResults) info->pResults[n] = VK_ERROR_OUT_OF_DATE_KHR;
            result = VK_ERROR_OUT_OF_DATE_KHR;
            continue;
        }
        slot &s = chain->slots[chain->slot_next];
        chain->slot_next = (chain->slot_next + 1) % slots_count;
        jsm::waiting waiting("the bridge: a slot's last show (system vkWaitForFences)");
        if (s.busy) {
            sys.vkWaitForFences(sys.device, 1, &s.done, VK_TRUE, UINT64_MAX);
            sys.vkResetFences(sys.device, 1, &s.done);
            s.busy = false;
        }

        // The chosen driver: the frame into the shared buffer, then a sync fd for the system driver.
        const VkCommandBuffer copy = chain->commands[i];
        vkResetCommandBuffer(copy, 0);
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(copy, &begin);
        const VkImageMemoryBarrier in[2]{
            image_barrier(chain->images[i], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
            image_barrier(s.linear, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT)};
        vkCmdPipelineBarrier(copy, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, in);
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {chain->extent.width, chain->extent.height, 1};
        vkCmdCopyImage(copy, chain->images[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.linear, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &region);
        const VkImageMemoryBarrier out[2]{
            image_barrier(chain->images[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                          VK_ACCESS_TRANSFER_READ_BIT, 0),
            image_barrier(s.linear, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                          drv.family, VK_QUEUE_FAMILY_FOREIGN_EXT)};
        vkCmdPipelineBarrier(copy, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 2, out);
        vkEndCommandBuffer(copy);
        std::vector<VkPipelineStageFlags> stages(info->waitSemaphoreCount, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = n == 0 ? info->waitSemaphoreCount : 0;
        si.pWaitSemaphores = info->pWaitSemaphores;
        si.pWaitDstStageMask = stages.data();
        si.commandBufferCount = 1;
        si.pCommandBuffers = &copy;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &drv.exported;
        waiting_in_now("the bridge: the copy out (vkQueueSubmit)");
        vkResetFences(drv.device, 1, &chain->copied[i]);
        VkResult step = vkQueueSubmit(drv.queue, 1, &si, chain->copied[i]);
        int fd = -1;
        VkSemaphoreGetFdInfoKHR get{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
        get.semaphore = drv.exported;
        get.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        waiting_in_now("the bridge: the copy's sync fd (vkGetSemaphoreFdKHR)");
        if (step == VK_SUCCESS) step = drv.semaphore_fd(drv.device, &get, &fd);
        if (step != VK_SUCCESS) {
            result = step;
            continue;
        }

        // The system driver: wait for that copy, the buffer into its swapchain, shown.
        uint32_t shown_index = 0;
        waiting_in_now("the bridge: the system swapchain's next image (system vkAcquireNextImageKHR)");
        step = sys.vkAcquireNextImageKHR(sys.device, sys.swapchain, UINT64_MAX, s.acquired, VK_NULL_HANDLE, &shown_index);
        if (step < 0) {
            if (fd >= 0) close(fd);
            chain->status = step == VK_ERROR_SURFACE_LOST_KHR ? step : VK_ERROR_OUT_OF_DATE_KHR;
            result = chain->status;
            continue;
        }
        VkImportSemaphoreFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
        import.semaphore = s.drawn;
        import.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
        import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        import.fd = fd;
        const bool waits_on_fd = sys.vkImportSemaphoreFdKHR(sys.device, &import) == VK_SUCCESS;
        if (!waits_on_fd) {   // the copy is waited for here instead
            close(fd);
            waiting_in_now("the bridge: the copy out, without a sync fd (vkWaitForFences)");
            vkWaitForFences(drv.device, 1, &chain->copied[i], VK_TRUE, UINT64_MAX);
        }
        const VkCommandBuffer show = s.commands;
        sys.vkResetCommandBuffer(show, 0);
        sys.vkBeginCommandBuffer(show, &begin);
        VkBufferMemoryBarrier buffer_in{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        buffer_in.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        buffer_in.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
        buffer_in.dstQueueFamilyIndex = sys.family;
        buffer_in.buffer = s.shared;
        buffer_in.size = VK_WHOLE_SIZE;
        const VkImageMemoryBarrier target_in = image_barrier(sys.images[shown_index], VK_IMAGE_LAYOUT_UNDEFINED,
                                                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        sys.vkCmdPipelineBarrier(show, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &buffer_in,
                                 1, &target_in);
        VkBufferImageCopy rows{};
        rows.bufferRowLength = chain->stride;
        rows.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        rows.imageExtent = {chain->extent.width, chain->extent.height, 1};
        sys.vkCmdCopyBufferToImage(show, s.shared, sys.images[shown_index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rows);
        const VkImageMemoryBarrier target_out = image_barrier(sys.images[shown_index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                              VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0);
        sys.vkCmdPipelineBarrier(show, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr,
                                 1, &target_out);
        sys.vkEndCommandBuffer(show);
        const VkSemaphore waits[2]{s.acquired, s.drawn};
        const VkPipelineStageFlags wait_stages[2]{VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT};
        VkSubmitInfo shown{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        shown.waitSemaphoreCount = waits_on_fd ? 2u : 1u;
        shown.pWaitSemaphores = waits;
        shown.pWaitDstStageMask = wait_stages;
        shown.commandBufferCount = 1;
        shown.pCommandBuffers = &show;
        shown.signalSemaphoreCount = 1;
        shown.pSignalSemaphores = &s.shown;
        waiting_in_now("the bridge: the show (system vkQueueSubmit)");
        step = sys.vkQueueSubmit(sys.queue, 1, &shown, s.done);
        if (step != VK_SUCCESS) {
            result = step;
            continue;
        }
        s.busy = true;
        VkPresentInfoKHR real{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        real.waitSemaphoreCount = 1;
        real.pWaitSemaphores = &s.shown;
        real.swapchainCount = 1;
        real.pSwapchains = &sys.swapchain;
        real.pImageIndices = &shown_index;
        waiting_in_now("the bridge: the system driver's present (system vkQueuePresentKHR)");
        step = sys.vkQueuePresentKHR(sys.queue, &real);
        if (step == VK_ERROR_OUT_OF_DATE_KHR || step == VK_ERROR_SURFACE_LOST_KHR) chain->status = step;
        if (info->pResults) info->pResults[n] = step;
        if (step != VK_SUCCESS) result = step;
    }
    return result;
}
}

namespace vk_bridge {
bool needed() { return std::strcmp(vk_dispatch_driver_name(), "the system's") != 0; }

void install() {
    if (!needed()) return;
    vkCreateAndroidSurfaceKHR = create_surface;
    vkDestroySurfaceKHR = destroy_surface;
    vkGetPhysicalDeviceSurfaceSupportKHR = surface_support;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR = surface_capabilities;
    vkGetPhysicalDeviceSurfaceFormatsKHR = surface_formats;
    vkGetPhysicalDeviceSurfacePresentModesKHR = surface_present_modes;
    vkCreateSwapchainKHR = create_swapchain;
    vkDestroySwapchainKHR = destroy_swapchain;
    vkGetSwapchainImagesKHR = swapchain_images;
    vkAcquireNextImageKHR = acquire_image;
    vkQueuePresentKHR = present;
}

void device_extensions(VkPhysicalDevice phys, std::vector<const char *> &extensions) {
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(phys, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> available(count);
    vkEnumerateDeviceExtensionProperties(phys, nullptr, &count, available.data());
    for (const char *wanted : {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                               VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
                               VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME})
        for (const VkExtensionProperties &e : available)
            if (!std::strcmp(e.extensionName, wanted)) {
                if (std::find_if(extensions.begin(), extensions.end(), [&](const char *x) { return !std::strcmp(x, wanted); }) ==
                    extensions.end())
                    extensions.push_back(wanted);
                break;
            }
}

void attach(VkPhysicalDevice phys, VkDevice device, VkQueue queue, uint32_t family) {
    drv.phys = phys;
    drv.device = device;
    drv.queue = queue;
    drv.family = family;
    drv.semaphore_fd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(vkGetDeviceProcAddr(device, "vkGetSemaphoreFdKHR"));
    drv.memory_fd_properties =
        reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryFdPropertiesKHR"));
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = family;
    if (vkCreateCommandPool(device, &pci, nullptr, &drv.pool) != VK_SUCCESS)
        std::fprintf(stderr, "[vk-bridge] no command pool on the drawing device\n");
}
}
#endif
