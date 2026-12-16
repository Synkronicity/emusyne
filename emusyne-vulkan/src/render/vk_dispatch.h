#pragma once
// Where the app chooses its Vulkan driver (Android: the system's, or Turnip it carries), every command is a
// pointer under the command's own name, loaded from that driver's vkGetInstanceProcAddr, as volk's are.
#if defined(VK_NO_PROTOTYPES) && !defined(VK_ENABLE_BETA_EXTENSIONS)
#define VK_ENABLE_BETA_EXTENSIONS
#endif
#include <vulkan/vulkan.h>
#if defined(VK_NO_PROTOTYPES)
#if defined(__ANDROID__)
#include <vulkan/vulkan_android.h>
#endif
#ifndef VOLK_H_
#define VOLK_H_
#endif
#define EMUSYNE_VK_FN(name) extern PFN_##name name;
extern "C" {
#include "render/vk_dispatch_list.inc"
}
#undef EMUSYNE_VK_FN

// The platform's own loader (libvulkan.so).
PFN_vkGetInstanceProcAddr vk_dispatch_system_loader();
// The process's Vulkan driver, chosen before the first instance: a Vulkan ICD's or an Android Vulkan HAL module's
// library (Mesa's Turnip), or empty for the platform's loader.
void vk_dispatch_choose_driver(const char *library);
// The chosen driver's vkGetInstanceProcAddr, or the platform loader's; null when the chosen one cannot open.
PFN_vkGetInstanceProcAddr vk_dispatch_chosen_loader();
const char *vk_dispatch_driver_name();
bool vk_dispatch_driver_chosen();
// The commands forgotten: the next vk_context loads them again from the chosen driver.
void vk_dispatch_reset();
// The platform driver's Qualcomm shader compiler (render/vk_driver_info.h), from an instance of its own; 0 for none.
// *qualcomm: the GPU is an Adreno.
unsigned vk_dispatch_system_qualcomm_compiler(bool *qualcomm = nullptr);
// The commands without an instance, from this vkGetInstanceProcAddr; false when it has no vkCreateInstance.
bool vk_dispatch_set_loader(PFN_vkGetInstanceProcAddr loader);
// The rest, once the instance exists.
void vk_dispatch_load_instance(VkInstance instance);
#endif
