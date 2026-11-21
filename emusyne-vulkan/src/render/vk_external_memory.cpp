#include "vk_external_memory.h"
#include "helpers/int.h"
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#include <unistd.h>
#endif

namespace vk_external_memory {
namespace {
VkResult allocate(VkDevice device, const void *from, VkImage image, VkDeviceSize size, uint32_t type,
                  VkDeviceMemory &memory) {
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.pNext = from;
    dedicated.image = image;
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.pNext = &dedicated;
    allocate.allocationSize = size;
    allocate.memoryTypeIndex = type;
    return vkAllocateMemory(device, &allocate, nullptr, &memory);
}
}

#if defined(_WIN32)
namespace {
HANDLE as_handle(i32 handle) { return reinterpret_cast<HANDLE>(static_cast<intptr_t>(handle)); }
}

const char *extension() { return VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME; }
VkExternalMemoryHandleTypeFlagBits handle_type() { return VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT; }

bool get(VkDevice device, VkDeviceMemory memory, i32 &handle) {
    const auto get_handle =
        reinterpret_cast<PFN_vkGetMemoryWin32HandleKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryWin32HandleKHR"));
    VkMemoryGetWin32HandleInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
    info.memory = memory;
    info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    HANDLE made{};
    if (!get_handle || get_handle(device, &info, &made) != VK_SUCCESS || !made) return false;
    const intptr_t value = reinterpret_cast<intptr_t>(made);
    if (value < 0 || value != static_cast<i32>(value)) { // a handle never is
        CloseHandle(made);
        return false;
    }
    handle = static_cast<i32>(value);
    return true;
}

void close(i32 handle) {
    if (handle >= 0) CloseHandle(as_handle(handle));
}

VkResult import(VkDevice device, i32 handle, VkImage image, VkDeviceSize size, uint32_t type, VkDeviceMemory &memory) {
    // An NT handle's import leaves the handle the exporter's.
    VkImportMemoryWin32HandleInfoKHR from{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
    from.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    from.handle = as_handle(handle);
    return allocate(device, &from, image, size, type, memory);
}
#elif defined(__linux__) && !defined(__ANDROID__)
const char *extension() { return VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME; }
VkExternalMemoryHandleTypeFlagBits handle_type() { return VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT; }

bool get(VkDevice device, VkDeviceMemory memory, i32 &handle) {
    const auto get_fd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR"));
    VkMemoryGetFdInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    info.memory = memory;
    info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    i32 fd = -1;
    if (!get_fd || get_fd(device, &info, &fd) != VK_SUCCESS || fd < 0) return false;
    handle = fd;
    return true;
}

void close(i32 handle) {
    if (handle >= 0) ::close(handle);
}

VkResult import(VkDevice device, i32 handle, VkImage image, VkDeviceSize size, uint32_t type, VkDeviceMemory &memory) {
    // A file descriptor's import takes the descriptor.
    const i32 fd = dup(handle);
    if (fd < 0) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    VkImportMemoryFdInfoKHR from{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    from.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    from.fd = fd;
    const VkResult result = allocate(device, &from, image, size, type, memory);
    if (result != VK_SUCCESS) ::close(fd);
    return result;
}
#else
const char *extension() { return nullptr; }
VkExternalMemoryHandleTypeFlagBits handle_type() { return static_cast<VkExternalMemoryHandleTypeFlagBits>(0); }
bool get(VkDevice, VkDeviceMemory, i32 &) { return false; }
void close(i32) {}

VkResult import(VkDevice, i32, VkImage, VkDeviceSize, uint32_t, VkDeviceMemory &) {
    return VK_ERROR_FEATURE_NOT_PRESENT;
}
#endif
}
