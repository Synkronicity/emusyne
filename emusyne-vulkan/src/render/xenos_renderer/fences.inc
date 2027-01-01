bool xenos_renderer::fence_lost(VkFence fence) {
    if (vk->lost(vkGetFenceStatus(device, fence), "vkGetFenceStatus")) return true;
    const std::lock_guard queue_held(queue_lock);
    return vk->lost(vkQueueSubmit(vk->queue, 0, nullptr, VK_NULL_HANDLE), "vkQueueSubmit");
}

void xenos_renderer::end_oneshot(VkCommandBuffer cb) {
    const std::lock_guard queue_held(queue_lock);
    vk->end_oneshot(cb);
}

bool xenos_renderer::wait_fence(VkFence fence) {
    for (;;) {
        const VkResult r = vkWaitForFences(device, 1, &fence, VK_TRUE, 250'000'000);
        if (r == VK_SUCCESS) return true;
        if (vk->lost(r, "vkWaitForFences") || r != VK_TIMEOUT) return false;
        if (fence_lost(fence)) return false;
    }
}

void xenos_renderer::helpers_finish() {
    const auto from = std::chrono::steady_clock::now();
    helpers->finish();
    job_now.helpers_ns += ns_since(from);
}

void xenos_renderer::queue_idle() {
    const auto from = std::chrono::steady_clock::now();
    submit_drain();
    {
        const std::lock_guard queue_held(queue_lock);
        if (const VkResult r = vkQueueSubmit(vk->queue, 0, nullptr, idle_fence); r != VK_SUCCESS) {
            vk->lost(r, "vkQueueSubmit");
            return;
        }
    }
    if (wait_fence(idle_fence)) vkResetFences(device, 1, &idle_fence);
    job_now.parts_ns += ns_since(from);
}

void xenos_renderer::part_done(u32 which) {
    if (!std::exchange(part_fence_used[which], false)) return;
    const auto from = std::chrono::steady_clock::now();
    await_submitted(part_handed[which], UINT64_MAX);
    if (wait_fence(part_fences[which])) vkResetFences(device, 1, &part_fences[which]);
    job_now.parts_ns += ns_since(from);
}
