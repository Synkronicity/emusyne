#pragma once
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>
#include <vulkan/vulkan.h>

// The memory allocator's next block, taken from the driver before it is asked for. VMA takes its blocks inside the allocation that no
// longer fits the ones it has: on the render thread, in the middle of a picture. On a GPU that shares the system's memory the kernel
// finds and clears a block's pages there and then: 13 to 16 ms for 256 MB with memory free, 100 to 280 ms (once 1.1 s) with little of
// it left, each a freeze (Far Cry 3 on a Steam Deck). So for each memory type blocks were taken of, the next one is made here by a
// thread of its own as soon as the last is handed out, and handed over when VMA asks for one of that size.
//
// The allocator's blocks, and a large buffer's own memory where the driver does not insist that it be its own (the Xenos renderer's
// arenas, 64 MB each: one took 3.1 s in the middle of a picture with memory short): none larger than the allocator's largest. One a
// type is held; one of another size than asked for is given back; all are when the driver has no memory left, and the request is
// tried again.
struct memory_ahead {
    // `largest`: VMA's preferredLargeHeapBlockSize; its first blocks are an eighth, a quarter and a half of it.
    memory_ahead(VkDevice device, VkDeviceSize largest);
    ~memory_ahead();
    memory_ahead(const memory_ahead &) = delete;
    memory_ahead &operator=(const memory_ahead &) = delete;

    // vkAllocateMemory as VMA calls it (VmaVulkanFunctions): the device's own object, where it has one.
    static VKAPI_ATTR VkResult VKAPI_CALL allocate_memory(VkDevice device, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *callbacks,
                                                          VkDeviceMemory *memory);
    struct account {
        unsigned ready{}, waited{}, late{}, given_back{}; // blocks handed over as they lay, once made, made on the spot; not wanted
        unsigned own{};                                   // resources' own memory of 4 MB and more, asked for past this
        double ready_ms{}, waited_ms{}, late_ms{}, own_ms{}, own_longest_ms{}; // what the asking thread waited
        double ahead_ms{};                                                    // what the thread here took
    };
    account counted();

private:
    enum class at { none, wanted, making, ready };
    struct block {
        u32 type{};
        VkDeviceSize size{}, last{};
        VkDeviceMemory memory{};
        at state{at::none};
    };
    VkResult take(const VkMemoryAllocateInfo &info, const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory);
    void give_back_all();
    void work();

    VkDevice device{};
    VkDeviceSize largest{};
    std::mutex lock;
    std::condition_variable changed;
    std::vector<block> blocks; // one a memory type
    account counts;
    bool ending{};
    std::thread thread;
};
