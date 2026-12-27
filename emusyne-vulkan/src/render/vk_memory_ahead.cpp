#ifdef JSM_VULKAN
#include "helpers/int.h"
#include "helpers/test_env.h"
#include "vk_memory_ahead.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#if defined(__linux__)
#include <pthread.h>
#endif

namespace {
std::mutex by_device_lock;
std::map<VkDevice, memory_ahead *> by_device;

double ms_since(std::chrono::steady_clock::time_point from) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count(); }
constexpr VkDeviceSize SMALLEST = VkDeviceSize{4} << 20; // (a smaller one takes the driver no time)

// Whether a request's pNext does no more than tie the memory to one buffer, which the driver does not insist on: a block of that size
// does as well. (VMA asks so for every buffer larger than half its blocks.)
bool tied_to_a_buffer_by_choice(VkDevice device, const VkMemoryAllocateInfo &info) {
    const auto *next = static_cast<const VkBaseInStructure *>(info.pNext);
    if (!next || next->sType != VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO || next->pNext) return false;
    const auto *tie = static_cast<const VkMemoryDedicatedAllocateInfo *>(info.pNext);
    if (!tie->buffer) return false;
    VkBufferMemoryRequirementsInfo2 of{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2};
    of.buffer = tie->buffer;
    VkMemoryDedicatedRequirements dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 needs{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated};
    vkGetBufferMemoryRequirements2(device, &of, &needs);
    return !dedicated.requiresDedicatedAllocation;
}
} // namespace

memory_ahead::memory_ahead(VkDevice device, VkDeviceSize largest) : device(device), largest(largest) {
    {
        const std::lock_guard held(by_device_lock);
        by_device[device] = this;
    }
    thread = std::thread([this] { work(); });
}

memory_ahead::~memory_ahead() {
    {
        const std::lock_guard held(by_device_lock);
        by_device.erase(device);
    }
    {
        const std::lock_guard held(lock);
        ending = true;
    }
    changed.notify_all();
    if (thread.joinable()) thread.join();
    give_back_all();
}

memory_ahead::account memory_ahead::counted() {
    const std::lock_guard held(lock);
    return counts;
}

VkResult memory_ahead::allocate_memory(VkDevice device, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory) {
    if (info->allocationSize < SMALLEST) return vkAllocateMemory(device, info, callbacks, memory);
    memory_ahead *self = nullptr;
    {
        const std::lock_guard held(by_device_lock);
        if (const auto found = by_device.find(device); found != by_device.end()) self = found->second;
    }
    if (self && info->allocationSize <= self->largest && (!info->pNext || tied_to_a_buffer_by_choice(device, *info))) {
        VkMemoryAllocateInfo plain = *info;
        plain.pNext = nullptr;
        return self->take(plain, callbacks, memory);
    }
    // One resource's own memory, and no block does for it.
    const auto from = std::chrono::steady_clock::now();
    const VkResult result = vkAllocateMemory(device, info, callbacks, memory);
    const double ms = ms_since(from);
    static const bool log = test_env("EMUSYNE_GPU_ALLOC_LOG") != nullptr;
    if (log && ms >= 5.0) {
        const auto *next = static_cast<const VkBaseInStructure *>(info->pNext);
        const auto *for_one = next && next->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO ? static_cast<const VkMemoryDedicatedAllocateInfo *>(info->pNext) : nullptr;
        std::fprintf(stderr, "[gpu alloc] %s own memory, %.1f MB of type %u, took %.1f ms\n", !for_one ? "a resource's" : for_one->image ? "an image's" : "a buffer's",
                     static_cast<double>(info->allocationSize) / 1048576.0, info->memoryTypeIndex, ms);
    }
    if (self) {
        const std::lock_guard held(self->lock);
        ++self->counts.own, self->counts.own_ms += ms, self->counts.own_longest_ms = std::max(self->counts.own_longest_ms, ms);
    }
    return result;
}

VkResult memory_ahead::take(const VkMemoryAllocateInfo &info, const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory) {
    const auto from = std::chrono::steady_clock::now();
    VkDeviceMemory unwanted = VK_NULL_HANDLE;
    std::unique_lock held(lock);
    auto b = std::find_if(blocks.begin(), blocks.end(), [&](const block &x) { return x.type == info.memoryTypeIndex; });
    if (b == blocks.end()) b = blocks.insert(blocks.end(), block{.type = info.memoryTypeIndex});
    const size_t index = static_cast<size_t>(b - blocks.begin());
    VkResult result = VK_NOT_READY;
    bool waited = false;
    // One on its way: waited for, as this thread would take as long over its own.
    if (blocks[index].state == at::making && blocks[index].size == info.allocationSize) {
        waited = true;
        changed.wait(held, [&] { return blocks[index].state != at::making; });
    }
    if (block &mine = blocks[index]; mine.state == at::ready) {
        if (mine.size == info.allocationSize) *memory = mine.memory, result = VK_SUCCESS;
        else unwanted = mine.memory, ++counts.given_back;
        mine.memory = VK_NULL_HANDLE;
        mine.state = at::none;
    }
    if (result == VK_SUCCESS) {
        ++(waited ? counts.waited : counts.ready);
        (waited ? counts.waited_ms : counts.ready_ms) += ms_since(from);
    } else {
        held.unlock();
        if (unwanted) vkFreeMemory(device, unwanted, nullptr);
        result = vkAllocateMemory(device, &info, callbacks, memory);
        if (result != VK_SUCCESS) {
            give_back_all();
            result = vkAllocateMemory(device, &info, callbacks, memory);
        }
        held.lock();
        ++counts.late;
        counts.late_ms += ms_since(from);
    }
    // The next: VMA doubles its blocks' size until the largest; a pool of blocks of one size asks for that size again.
    if (block &mine = blocks[index]; result == VK_SUCCESS && mine.state == at::none) {
        mine.size = mine.last == info.allocationSize ? info.allocationSize : std::min(info.allocationSize * 2, largest);
        mine.last = info.allocationSize;
        mine.state = at::wanted;
        changed.notify_all();
    }
    return result;
}

void memory_ahead::give_back_all() {
    std::vector<VkDeviceMemory> all;
    {
        const std::lock_guard held(lock);
        for (block &b : blocks) {
            if (b.state == at::ready) all.push_back(b.memory), ++counts.given_back;
            if (b.state == at::ready || b.state == at::wanted) b.memory = VK_NULL_HANDLE, b.state = at::none;
        }
    }
    for (const VkDeviceMemory m : all) vkFreeMemory(device, m, nullptr);
}

void memory_ahead::work() {
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "gpu-memory");
#endif
    std::unique_lock held(lock);
    for (;;) {
        const auto next = [&] { return std::find_if(blocks.begin(), blocks.end(), [](const block &b) { return b.state == at::wanted; }); };
        changed.wait(held, [&] { return ending || next() != blocks.end(); });
        if (ending) return;
        const size_t index = static_cast<size_t>(next() - blocks.begin());
        blocks[index].state = at::making;
        VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        info.memoryTypeIndex = blocks[index].type;
        info.allocationSize = blocks[index].size;
        held.unlock();
        const auto from = std::chrono::steady_clock::now();
        VkDeviceMemory memory = VK_NULL_HANDLE;
        const VkResult result = vkAllocateMemory(device, &info, nullptr, &memory);
        held.lock();
        counts.ahead_ms += ms_since(from);
        blocks[index].memory = memory;
        blocks[index].state = result == VK_SUCCESS ? at::ready : at::none;
        changed.notify_all();
    }
}
#endif
