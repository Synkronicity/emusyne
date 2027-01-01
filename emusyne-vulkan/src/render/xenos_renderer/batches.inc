// Every batch handed over submitted: before anything else is submitted to the queue.
void xenos_renderer::submit_drain() {
    if (!submits) return;
    std::unique_lock held(submits->lock);
    submits->idle.wait(held, [this] { return submits->queue.empty() && !submits->busy; });
}

// What was handed over up to that number submitted, waited for up to that long; false: not yet. Before it is, a submission's fence
// is vkQueueSubmit's alone, on the submissions' thread (Vulkan has the fence given to a submission synchronised by the caller): neither asked nor waited on.
bool xenos_renderer::await_submitted(u64 number, u64 timeout_ns) {
    const auto there = [&] { return submitted.load() >= number; };
    if (!submits || there()) return true;
    if (!timeout_ns) return false;
    std::unique_lock held(submits->lock);
    if (timeout_ns != UINT64_MAX) return submits->idle.wait_for(held, std::chrono::nanoseconds(timeout_ns), there);
    submits->idle.wait(held, there);
    return true;
}

VkCommandBuffer xenos_renderer::begin_batch(in_flight &slot, u32 part) {
    const auto begin = [](VkCommandBuffer to) {
        vkResetCommandBuffer(to, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(to, &bi);
    };
    const VkCommandBuffer cb = part ? slot.more[part - 1] : slot.cb;
    if (!part) drop_batch(); // (one left by a failure)
    if (recorder) recorder->begin(cb), recorder->put(begin);
    else begin(cb);
    return cb;
}
xenos_renderer::side_thread::~side_thread() {
    {
        const std::lock_guard held(lock);
        stopping = true;
    }
    wake.notify_one();
    if (thread.joinable()) thread.join();
}
void xenos_renderer::side_thread::run(std::function<void()> &&what) {
    if (!thread.joinable())
        thread = std::thread([this] {
#if defined(__APPLE__)
            pthread_setname_np("xenos-beside");
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif !defined(_WIN32)
            pthread_setname_np(pthread_self(), "xenos-beside");
#endif
            std::unique_lock held(lock);
            for (;;) {
                wake.wait(held, [this] { return stopping || job; });
                if (!job) return;
                const std::function<void()> mine = std::exchange(job, nullptr);
                busy = true;
                held.unlock();
                mine();
                held.lock();
                busy = false;
                done.notify_one();
            }
        });
    {
        const std::lock_guard held(lock);
        job = std::move(what);
    }
    wake.notify_one();
}
// (Not begun yet: done here.)
void xenos_renderer::side_thread::wait() {
    std::unique_lock held(lock);
    if (const std::function<void()> mine = std::exchange(job, nullptr)) {
        held.unlock();
        mine();
        return;
    }
    done.wait(held, [this] { return !busy; });
}

void xenos_renderer::drop_batch() {
    if (!recorder || !recorder->recording()) return;
    auto chunks = recorder->end();
    submit_drain();
    recorder->give_back(std::move(chunks));
    kept_for_batch.clear();
}

bool xenos_renderer::submit(VkCommandBuffer cb, VkFence fence, std::string &error) {
    if (!submits) {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        VkResult r;
        {
            const std::lock_guard queue_held(queue_lock);
            r = vkQueueSubmit(vk->queue, 1, &si, fence);
        }
        if (r == VK_SUCCESS) return true;
        error = vk->lost(r, "vkQueueSubmit") ? "xenos renderer: " + vk->lost_message() : "xenos renderer: a batch's submission failed";
        return false;
    }
    command_recorder::chunk_list chunks;
    if (recorder && recorder->records(cb)) chunks = recorder->end();
    {
        std::unique_lock held(submits->lock);
        if (!submits->error.empty()) {
            error = submits->error;
            submits->idle.wait(held, [this] { return submits->queue.empty() && !submits->busy; });
            kept_for_batch.clear();
            return false;
        }
        submits->queue.push_back({cb, fence, nullptr, std::move(chunks), std::exchange(kept_for_batch, {})});
    }
    ++handed;
    submits->wake.notify_one();
    return true;
}
