#pragma once
// A file descriptor on Linux; on Windows an NT handle, VK_KHR_external_memory_win32, held in an int
// as well, since Windows keeps its handles to 32 bits.
#include <cstdint>
#include <vulkan/vulkan.h>
#include "helpers/int.h"

namespace vk_external_memory {
[[nodiscard]] const char *extension();
[[nodiscard]] VkExternalMemoryHandleTypeFlagBits handle_type();
[[nodiscard]] bool get(VkDevice device, VkDeviceMemory memory, i32 &handle);
void close(i32 handle);
[[nodiscard]] VkResult import(VkDevice device, i32 handle, VkImage image, VkDeviceSize size, uint32_t type,
                              VkDeviceMemory &memory);
}
