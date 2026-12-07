#pragma once
#include "render/vk_dispatch.h"
#if defined(VK_NO_PROTOTYPES) && defined(__ANDROID__)
#include <cstdint>
#include <vector>
// A driver the app opens itself (Turnip) has no window system: its surface and swapchain commands are these. Each
// frame drawn on it is copied into a buffer the platform's driver shares, and that driver shows it in the window's
// own swapchain.
namespace vk_bridge {
bool needed();
// The window commands over the chosen driver's, after each instance's commands load.
void install();
// What the copy needs of the driver's device, added to its extensions.
void device_extensions(VkPhysicalDevice phys, std::vector<const char *> &extensions);
// The device whose swapchains these are, and its queue.
void attach(VkPhysicalDevice phys, VkDevice device, VkQueue queue, uint32_t family);
}
#endif
