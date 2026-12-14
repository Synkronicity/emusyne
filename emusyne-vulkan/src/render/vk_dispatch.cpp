#include "render/vk_dispatch.h"
#if defined(VK_NO_PROTOTYPES)
#include <dlfcn.h>
#include "render/vk_driver_info.h"

#define EMUSYNE_VK_FN(name) PFN_##name name;
extern "C" {
#include "render/vk_dispatch_list.inc"
}
#undef EMUSYNE_VK_FN

#include <cstdio>
#include <cstdint>
#include <string>

namespace {
PFN_vkGetInstanceProcAddr chosen_loader;
std::string driver_library;
bool driver_chosen;

// Android's Vulkan HAL (hardware/hwvulkan.h): a library built as one exports only its module, "HMI", whose
// device "vk0" carries the driver's entry points.
struct hw_device { uint32_t tag, version; void *module; uint64_t reserved[12]; int (*close)(hw_device *); };
struct hw_module_methods { int (*open)(const void *module, const char *id, hw_device **device); };
struct hw_module { uint32_t tag; uint16_t module_api_version, hal_api_version; const char *id, *name, *author;
                   hw_module_methods *methods; void *dso; };
struct hwvulkan_device { hw_device common; PFN_vkEnumerateInstanceExtensionProperties enumerate;
                         PFN_vkCreateInstance create; PFN_vkGetInstanceProcAddr get_instance_proc_addr; };

PFN_vkGetInstanceProcAddr open_driver(const char *library) {
    void *handle = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        std::fprintf(stderr, "vk: the driver %s cannot open: %s\n", library, dlerror());
        return nullptr;
    }
    using negotiate_fn = VkResult (VKAPI_PTR *)(uint32_t *);
    if (auto negotiate = reinterpret_cast<negotiate_fn>(dlsym(handle, "vk_icdNegotiateLoaderICDInterfaceVersion"))) {
        uint32_t version = 5;
        negotiate(&version);
    }
    if (auto icd = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(handle, "vk_icdGetInstanceProcAddr"))) return icd;
    auto *module = static_cast<hw_module *>(dlsym(handle, "HMI"));
    hw_device *device = nullptr;
    if (module && module->methods && module->methods->open && module->methods->open(module, "vk0", &device) == 0 && device)
        return reinterpret_cast<hwvulkan_device *>(device)->get_instance_proc_addr;
    std::fprintf(stderr, "vk: the driver %s has no Vulkan entry point\n", library);
    return nullptr;
}

template <typename T> void load(T &command, VkInstance instance, const char *name) {
    if (PFN_vkVoidFunction found = chosen_loader(instance, name)) command = reinterpret_cast<T>(found);
}
}

PFN_vkGetInstanceProcAddr vk_dispatch_system_loader() {
    static const PFN_vkGetInstanceProcAddr loader = [] {
        void *library = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        return library ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr")) : nullptr;
    }();
    return loader;
}

void vk_dispatch_choose_driver(const char *library) {
    driver_library = library ? library : "";
    driver_chosen = true;
}

bool vk_dispatch_driver_chosen() { return driver_chosen; }

void vk_dispatch_reset() {
    chosen_loader = nullptr;
    vkCreateInstance = nullptr;
}

unsigned vk_dispatch_system_qualcomm_compiler(bool *qualcomm) {
    if (qualcomm) *qualcomm = false;
    const PFN_vkGetInstanceProcAddr loader = vk_dispatch_system_loader();
    if (!loader) return 0;
    auto create = reinterpret_cast<PFN_vkCreateInstance>(loader(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!create) return 0;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    VkInstance instance{};
    if (create(&info, nullptr, &instance) != VK_SUCCESS) return 0;
    auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(loader(instance, "vkDestroyInstance"));
    auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(loader(instance, "vkEnumeratePhysicalDevices"));
    auto properties2 =
        reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(loader(instance, "vkGetPhysicalDeviceProperties2"));
    unsigned compiler = 0;
    uint32_t count = 1;
    VkPhysicalDevice phys{};
    if (enumerate && properties2 && enumerate(instance, &count, &phys) >= VK_SUCCESS && count) {
        VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
        properties2(phys, &properties);
        if (properties.properties.vendorID == 0x5143) {
            if (qualcomm) *qualcomm = true;
            compiler = qualcomm_compiler_version(driver.driverInfo);
        }
    }
    if (destroy) destroy(instance, nullptr);
    return compiler;
}

const char *vk_dispatch_driver_name() { return driver_library.empty() ? "the system's" : driver_library.c_str(); }

PFN_vkGetInstanceProcAddr vk_dispatch_chosen_loader() {
    return driver_library.empty() ? vk_dispatch_system_loader() : open_driver(driver_library.c_str());
}

bool vk_dispatch_set_loader(PFN_vkGetInstanceProcAddr loader) {
    if (!loader) return false;
    chosen_loader = loader;
    vkGetInstanceProcAddr = loader;
    load(vkCreateInstance, VK_NULL_HANDLE, "vkCreateInstance");
    load(vkEnumerateInstanceExtensionProperties, VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    load(vkEnumerateInstanceLayerProperties, VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties");
    load(vkEnumerateInstanceVersion, VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    return vkCreateInstance != nullptr;
}

void vk_dispatch_load_instance(VkInstance instance) {
    if (!chosen_loader || !instance) return;
#define EMUSYNE_VK_FN(name) load(name, instance, #name);
#include "render/vk_dispatch_list.inc"
#undef EMUSYNE_VK_FN
}
#endif
